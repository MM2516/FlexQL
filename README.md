# FlexQL

FlexQL is a lightweight client/server SQL-like database driver built in C++ for the FlexQL project requirements. It supports persistent on-disk storage, batched inserts, primary-key indexing, shared page caching for scans, expiration-aware reads, a multithreaded server, and a C-style client API.

## Features

- Persistent table storage on disk under `data/tables/`
- Write-ahead logging and WAL replay on startup
- Multithreaded TCP server for handling multiple clients
- Opaque C API:
  - `flexql_open`
  - `flexql_exec`
  - `flexql_close`
  - `flexql_free`
- Typed storage for:
  - `INT`
  - `DECIMAL`
  - `VARCHAR(n)`
  - `DATETIME`
- Primary-key indexing on the first column of each table
- Shared page cache for scan-heavy queries
- Hidden row-expiry metadata derived from `EXPIRES_AT` when present
- Batched insert support for better throughput on large workloads

## Supported SQL

FlexQL supports the project SQL subset:

- `CREATE TABLE table_name(col type, ...)`
- `INSERT INTO table_name VALUES (...)`
- `INSERT INTO table_name VALUES (...), (...), ...`
- `SELECT * FROM table_name`
- `SELECT col1, col2 FROM table_name`
- `SELECT ... WHERE column op value`
- `SELECT ... FROM A INNER JOIN B ON A.col op B.col`

Supported comparison operators:

- `=`
- `>`
- `<`
- `>=`
- `<=`
- `!=`

The parser supports a single `WHERE` condition, as required by the project scope.

## Project Structure

- [src/server/main.cpp](/home/minali-manhar/Desktop/flexql/src/server/main.cpp): multithreaded server and protocol handling
- [src/flexql_api.cpp](/home/minali-manhar/Desktop/flexql/src/flexql_api.cpp): public C API implementation
- [src/parser/parser.cpp](/home/minali-manhar/Desktop/flexql/src/parser/parser.cpp): SQL subset parser
- [src/storage/storage.cpp](/home/minali-manhar/Desktop/flexql/src/storage/storage.cpp): storage engine, WAL, indexing, table persistence
- [src/storage/select.cpp](/home/minali-manhar/Desktop/flexql/src/storage/select.cpp): SELECT and JOIN execution
- [src/client/main.cpp](/home/minali-manhar/Desktop/flexql/src/client/main.cpp): interactive REPL client
- [src/benchmark_flexql.cpp](/home/minali-manhar/Desktop/flexql/src/benchmark_flexql.cpp): benchmark and correctness driver
- [DESIGN.md](/home/minali-manhar/Desktop/flexql/DESIGN.md): design document

## Build

Build the server:

```bash
g++ -std=c++17 -Iinclude -pthread src/server/main.cpp src/parser/parser.cpp src/storage/storage.cpp src/storage/select.cpp -o server
```

Build the interactive client:

```bash
g++ -std=c++17 -Iinclude src/flexql_api.cpp src/client/main.cpp -o flexql-client
```

Build the benchmark driver:

```bash
g++ -std=c++17 -Iinclude src/flexql_api.cpp src/benchmark_flexql.cpp -o benchmark
```

Or build all targets with CMake:

```bash
cmake -S . -B build
cmake --build build
```

## Run

Start the server:

```bash
./server
```

Open the interactive client:

```bash
./flexql-client localhost 9000
```

Exit the REPL with:

```text
.exit
```

## Example Session

```sql
CREATE TABLE USERS(ID INT, NAME VARCHAR(64), EXPIRES_AT INT);
INSERT INTO USERS VALUES (1, 'Alice', 1893456000);
INSERT INTO USERS VALUES (2, 'Bob', 1893456000), (3, 'Carol', 1893456000);
SELECT * FROM USERS;
SELECT NAME FROM USERS WHERE ID = 2;
```

Example join:

```sql
CREATE TABLE ORDERS(ORDER_ID INT, USER_ID INT, AMOUNT DECIMAL, EXPIRES_AT INT);
SELECT USERS.NAME, ORDERS.AMOUNT
FROM USERS INNER JOIN ORDERS ON USERS.ID = ORDERS.USER_ID
WHERE ORDERS.AMOUNT >= 100;
```

## Benchmark

Run only correctness tests:

```bash
./benchmark --unit-test
```

Run correctness tests plus an insert benchmark:

```bash
./benchmark 100000
./benchmark 1000000
./benchmark 10000000
```

The benchmark:

- creates a large benchmark table
- inserts rows in batches
- reports elapsed time and throughput
- runs the SQL subset validation suite afterward

## Storage and Performance Notes

- Data is stored persistently on disk; RAM is used only to accelerate execution.
- Inserts are append-oriented and support batching to reduce network and disk overhead.
- The first column is indexed in memory for fast equality lookups.
- Scan-heavy reads use a shared page cache and buffered page reads.
- If a table contains `EXPIRES_AT`, FlexQL derives the row’s hidden expiry from that value and filters expired rows at read time.

## Design Document

The full design discussion is in [DESIGN.md](/home/minali-manhar/Desktop/flexql/DESIGN.md).

It covers:

- storage layout
- indexing
- caching
- expiration handling
- multithreading
- WAL and persistence
- API and protocol design

## Performance Results

Record your final measured results here before submission.

Suggested command set:

```bash
./benchmark 100000
./benchmark 1000000
./benchmark 10000000
```

Example reporting table:

| Rows inserted | Elapsed (ms) | Throughput (rows/sec) | Notes |
|---|---:|---:|---|
| 100,000 | TODO | TODO | Fill after final benchmark run |
| 1,000,000 | TODO | TODO | Fill after final benchmark run |
| 10,000,000 | TODO | TODO | Fill after final benchmark run |

If you include results in the final submission, note the hardware and whether the run was performed on a clean data directory.
