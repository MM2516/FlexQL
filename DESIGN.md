# FlexQL Design Document

Repository: `flexql`

## 1. Overview

FlexQL is implemented as a small client/server database driver in C++. The system is split into:

- a multithreaded TCP server that accepts SQL-like requests, parses them, executes them, and streams results back
- a thin C-style client API exposing `flexql_open`, `flexql_exec`, `flexql_close`, and `flexql_free`
- a REPL client built on top of that API

Main implementation files:

- Server entry point: [src/server/main.cpp](/home/minali-manhar/Desktop/flexql/src/server/main.cpp)
- Public API: [src/flexql_api.cpp](/home/minali-manhar/Desktop/flexql/src/flexql_api.cpp)
- Parser: [src/parser/parser.cpp](/home/minali-manhar/Desktop/flexql/src/parser/parser.cpp)
- Storage engine: [src/storage/storage.cpp](/home/minali-manhar/Desktop/flexql/src/storage/storage.cpp)
- SELECT and JOIN execution: [src/storage/select.cpp](/home/minali-manhar/Desktop/flexql/src/storage/select.cpp)

## 2. Supported SQL Subset

The implementation supports the subset required for the project:

- `CREATE TABLE table_name(col type, ...)`
- `INSERT INTO table_name VALUES (...)`
- batched `INSERT INTO table_name VALUES (...), (...), ...`
- `SELECT * FROM table_name`
- `SELECT col1, col2 FROM table_name`
- `SELECT ... WHERE column op value`
- `SELECT ... FROM A INNER JOIN B ON A.col op B.col`

Supported types:

- `INT`
- `DECIMAL`
- `VARCHAR(n)`
- `DATETIME`

The parser is hand-written instead of generated. This keeps the dependency set small, gives predictable behavior for the restricted grammar, and avoids regex-heavy parsing on large batched inserts.

## 3. How Data Is Stored

### 3.1 Persistent layout

Each table is stored in two files under `data/tables/`:

- `<TABLE>.schema`
- `<TABLE>.data`

The write-ahead log is stored at:

- `data/wal/redo.log`

### 3.2 Schema storage

The schema file stores one column definition per line:

```text
COLUMN_NAME COLUMN_TYPE
```

Column order is preserved exactly as declared. This matters because rows are decoded in schema order.

### 3.3 Row storage format

Rows are stored in a typed binary format. Every stored row is encoded as:

```text
[hidden_expiry_timestamp][column_1_payload][column_2_payload]...[column_n_payload]
```

The hidden expiry timestamp is used to decide whether the row is visible at query time. The original SQL columns are still stored normally, so a user can also keep an `EXPIRES_AT` column in the schema and retrieve it in query results.

Column payload encoding:

- `INT` is stored as fixed-width `int64_t`
- `DECIMAL` is stored as fixed-width `double`
- `VARCHAR(n)` is stored as `[uint32 length][bytes...]`
- `DATETIME` is stored as `[uint8 length][19-byte padded text slot]`

This design is primarily row-oriented. The motivation is:

- inserts are append-only and therefore simple and fast
- full row reconstruction is straightforward for `SELECT *`
- typed binary storage avoids repeated string parsing for numeric scans

### 3.4 WAL and recovery

Inserts are first appended to a WAL record and then appended to the table data file. On startup, the storage engine scans `redo.log` and replays any rows that were logged but not reflected in the table files.

This choice improves crash recovery without requiring a full database engine or a separate checkpointing subsystem.

## 4. Indexing Method

FlexQL implements a primary in-memory index for each table:

- key: first-column value
- value: byte offset of the row in the table’s `.data` file

Design choice:

- the first declared column is treated as the primary lookup column
- the index is stored in an `unordered_map`
- persisted tables rebuild their indexes on startup using `warmUpIndexes()` and `buildIndex()`

Why this was chosen:

- equality lookups on the first column become O(1) instead of full scans
- the structure is simple to maintain during append-only inserts
- it maps well to the benchmark-style workload where lookups often target an ID column

Tradeoff:

- the index exists only in memory
- startup cost increases because the server must rebuild index state from table files

## 5. Caching Strategy

FlexQL uses a shared page cache for scan-heavy queries.

### 5.1 Shared page cache

The storage layer caches table pages keyed by:

- table name
- file offset

Pages are loaded with `pread()` and stored in an LRU-style list. Frequently reused scan pages are therefore served from memory instead of rereading from disk.

### 5.2 Page-buffered scans

The SELECT executor reads sequentially through a `PageBuffer` layered on top of the shared cache. This lets scans:

- read data in larger blocks
- reduce repeated syscalls
- skip non-projected columns when possible
- evaluate numeric predicates directly from binary data

Why this was chosen:

- it improves repeated scan performance without needing a full DB buffer manager
- it keeps the implementation small enough for the assignment
- it works well with the append-only table format

## 6. Handling of Expiration Timestamps

Each stored row contains a hidden expiry timestamp used for visibility checks.

### 6.1 How expiry is chosen

If the table schema contains a column named `EXPIRES_AT`, FlexQL derives the hidden expiry from that inserted value:

- `INT` and `DECIMAL` expiry values are interpreted as epoch seconds
- `DATETIME` expiry values are parsed from `YYYY-MM-DD` or `YYYY-MM-DD HH:MM:SS`

If the table does not contain `EXPIRES_AT`, the hidden expiry is set to a maximum timestamp so the row does not expire during normal operation.

### 6.2 Read behavior

During `SELECT` and `JOIN`, the executor checks the hidden expiry before emitting a row. Expired rows remain on disk but are filtered out at query time.

### 6.3 Design tradeoff

This avoids expensive in-place deletes and keeps inserts fast. The downside is that expired rows still occupy storage until a future compaction step is added.

## 7. Multithreading Design

The server is multithreaded and supports concurrent client connections.

### 7.1 Connection model

- the main thread listens on TCP port `9000`
- each accepted client is processed in its own detached worker thread

### 7.2 Concurrency control

FlexQL uses several levels of locking:

- per-table mutexes for table-local inserts and schema operations
- engine-wide mutexes for shared metadata such as schema caches, file descriptor maps, and indexes
- a WAL mutex for serialized WAL writes
- a cache mutex for the shared page cache

Why this was chosen:

- it allows different tables to be served concurrently
- it avoids a single global lock around the whole engine
- it is easier to reason about than a more advanced lock manager for this project scope

### 7.3 Query cancellation

When a client callback returns `1`, the API sends an `ABORT` control message to the server. The server checks for that signal while streaming rows and stops delivering more rows for that query. This keeps the callback contract closer to the assignment requirements without introducing a second control connection.

## 8. Query Execution Design

### 8.1 Simple SELECT

For single-table selects, execution proceeds as follows:

1. load schema
2. resolve projection columns
3. resolve the optional WHERE column
4. choose an execution path

Execution paths:

- primary-index seek for equality predicates on the first column
- full cached scan for everything else

### 8.2 WHERE evaluation

Only one WHERE condition is supported. Comparison operators supported by the parser/executor are:

- `=`
- `!=`
- `>`
- `<`
- `>=`
- `<=`

Numeric columns are compared numerically. Other types fall back to string comparison.

### 8.3 INNER JOIN

Two join strategies are implemented:

- hash join for equality joins
- sort-based join processing for non-equality join operators

The join executor also supports an additional WHERE clause after the join.

## 9. API and Network Protocol

The client API exposes:

- `flexql_open`
- `flexql_exec`
- `flexql_close`
- `flexql_free`

The database handle is opaque to callers, satisfying the assignment requirement that the internal structure not be exposed.

Protocol shape:

- request: raw SQL statement over TCP
- result rows: `ROW ...`
- success terminator: `OK` followed by `END`
- failure terminator: `ERROR: ...` followed by `END`

Row packets use length-prefixed column names and values so text payloads can be transmitted safely without relying on delimiter escaping.

The interactive REPL in [src/client/main.cpp](/home/minali-manhar/Desktop/flexql/src/client/main.cpp) is implemented entirely on top of this API.

## 10. Other Design Decisions

### 10.1 Append-oriented writes

The storage engine is optimized for append-heavy workloads. This keeps inserts fast and simplifies WAL recovery and index maintenance.

### 10.2 Reused file descriptors

The engine keeps table read/write file descriptors open and reuses them across operations. This reduces repeated open/close overhead during benchmarks.

### 10.3 Schema and insert metadata caching

Schema files are cached in memory after first use. Insert-related metadata such as parsed type information and `VARCHAR` limits are also cached per table to avoid repeated parsing during large batches.

### 10.4 Durability vs performance

The current implementation is tuned toward strong throughput on large insert workloads. WAL and table data are synced in larger chunks rather than after every individual row, which keeps the common path fast while still providing persistent on-disk storage and WAL-based recovery.

## 11. Future Extensions

The current design already covers the required subset well, and it also leaves clear room for extension. Natural next steps include:

- indexes are only built for the first column
- expired rows are filtered, not compacted
- there is no cost-based optimizer
- the storage format is table-local and simple, not page-structured like a full DBMS

- background compaction for expired rows
- secondary indexes
- configurable server port and data directory
- better durability checkpoints
- more complete SQL parsing and error reporting
