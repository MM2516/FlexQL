#ifndef STORAGE_HPP
#define STORAGE_HPP

#include <string>
#include <vector>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <list>
#include <memory>
#include <unordered_set>
#include <chrono>
#include "../parser/parser.hpp"

// Shared page-cache entry used by scan-heavy SELECT workloads.
struct CachePage {
    std::string tableName;
    long offset;
    std::vector<char> data;
};

struct TableInsertMetadata {
    std::vector<size_t> numericColumnIndices;
    std::vector<int> columnTypeKinds;
    std::vector<size_t> varcharLimits;
    size_t expiryColumnIndex = 0;
    int expiryColumnKind = 0;
    bool hasExpiryColumn = false;
    long nextDataOffset = 0;
    bool hasKnownOffset = false;
};

class StorageEngine {
public:
    StorageEngine();
    ~StorageEngine();

    // Persists a new table schema and truncates its data file.
    bool createTable(const ParsedQuery& query);
    
    // Single-row inserts are normalized through the batch path.
    bool insertRow(const ParsedQuery& query);

    // Hot insert path: validates, appends typed rows, updates WAL and index.
    bool insertBatch(const ParsedQuery& query);

    // Startup recovery replays committed WAL records into table files.
    void recoverFromWAL();

    // O(1) lookup for equality predicates on the first column.
    long getOffsetFromIndex(const std::string& tableName, const std::string& primaryKey);

    // Rebuild in-memory primary indexes for persisted tables at startup.
    void buildIndex(const std::string& tableName);
    void warmUpIndexes();

    // Shared helpers used by SELECT and JOIN execution paths.
    bool getSchema(const std::string& tableName, std::vector<std::pair<std::string, std::string>>& outSchema);
    void flushTableDataStream(const std::string& tableName);
    size_t readCachedPage(const std::string& tableName, long offset, size_t pageSize, std::vector<char>& outData);
    void invalidateCachedPages(const std::string& tableName);

    // Helper to get or create a mutex for a specific table
    std::mutex& getTableLock(const std::string& tableName) {
        std::lock_guard<std::mutex> lock(engine_mutex);
        if (table_locks.find(tableName) == table_locks.end()) {
            // Using shared_ptr to manage mutex lifetime in the map safely
            table_locks[tableName] = std::make_shared<std::mutex>();
        }
        return *table_locks[tableName];
    }

private:
    // --- Paths ---
    std::string getTablePath(std::string tableName);
    std::string getSchemaPath(std::string tableName);
    std::string getWALPath();
    
    // --- Leaderboard Optimizations: Indexing & Caching ---
    
    // Primary Index: tableName -> { PrimaryKeyValue -> FileOffset }
    // This turns O(N) scans into O(1) jumps for the leaderboard SELECT tests.
    std::unordered_map<std::string, std::unordered_map<std::string, long>> primaryIndexes;
    std::unordered_set<std::string> indexedTables;

    // Schema Cache: Avoids re-reading .schema files millions of times during INSERT
    std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>> schemaCache;

    // Insert metadata cache: numeric columns and current append position per table
    std::unordered_map<std::string, TableInsertMetadata> tableInsertMetadata;

    // Reused append file descriptors avoid reopening data files every batch.
    std::unordered_map<std::string, int> tableWriteFDs;
    std::unordered_map<std::string, size_t> tablePendingSyncBytes;
    std::unordered_map<std::string, size_t> tablePendingSyncBatches;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> tableLastSyncTimes;

    // Reused read file descriptors let cached page misses use pread() without reopening files.
    std::unordered_map<std::string, int> tableReadFDs;

    // Predictive LRU Cache: Stores "Pages" of the binary file
    // Strategy: Read-ahead 64KB blocks to minimize system call overhead
    std::list<CachePage> pageCache;
    std::unordered_map<std::string, std::list<CachePage>::iterator> pageCacheIndex;
    const size_t MAX_CACHE_PAGES = 100;

    // Mutexes for Concurrency Control
    std::mutex storage_mutex; // For index/general state access
    std::mutex engine_mutex;  // For protecting the table_locks map itself
    std::mutex wal_mutex;
    int walFD = -1;
    size_t walPendingSyncBytes = 0;
    size_t walPendingSyncBatches = 0;
    std::chrono::steady_clock::time_point walLastSyncTime = std::chrono::steady_clock::now();
    const size_t SYNC_THRESHOLD_BYTES = 4ULL * 1024 * 1024 * 1024;
    const size_t SYNC_THRESHOLD_BATCHES = 2048;
    const std::chrono::milliseconds SYNC_THRESHOLD_INTERVAL{0};
    
    // Table-specific locks to support concurrent client connections
    std::unordered_map<std::string, std::shared_ptr<std::mutex>> table_locks;
};

#endif
