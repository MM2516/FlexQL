#ifndef STORAGE_HPP
#define STORAGE_HPP

#include <string>
#include <vector>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <list>
#include <memory>
#include <deque>
#include <thread>
#include <condition_variable>
#include <unordered_set>
#include "../parser/parser.hpp"

// Represents a cached "Page" of data (e.g., 64KB) for predictive reading
struct CachePage {
    std::string tableName;
    long offset;
    std::vector<char> data;
};

struct TableInsertMetadata {
    std::vector<size_t> numericColumnIndices;
    long nextDataOffset = 0;
    bool hasKnownOffset = false;
};

class StorageEngine {
public:
    StorageEngine();
    ~StorageEngine();

    // Creates the .schema and .data files persistently
    bool createTable(const ParsedQuery& query);
    
    // Core insertion with WAL, Thread-Safety, and Index Update
    bool insertRow(const ParsedQuery& query);

    // LEADERBOARD OPTIMIZATION: High-Throughput Batch Insertion
    bool insertBatch(const ParsedQuery& query);

    // Fault Tolerance: Recover pending transactions from WAL 
    void recoverFromWAL();

    // Index Lookup: Returns the file offset of a Primary Key, or -1 if not indexed
    long getOffsetFromIndex(const std::string& tableName, const std::string& primaryKey);

    // Warm-up: Loads existing data offsets into the Index on server startup
    void buildIndex(const std::string& tableName);
    void warmUpIndexes();

    // Cached schema access for SELECT and JOIN paths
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
    
    // --- Internal Helpers ---
    bool writeToWAL(const std::string& tableName, const std::vector<std::string>& values);
    bool writeBatchToWAL(const std::string& tableName, const std::vector<std::vector<std::string>>& batch);
    void walWriterLoop();
    // --- Leaderboard Optimizations: Indexing & Caching ---
    
    // Primary Index: tableName -> { PrimaryKeyValue -> FileOffset }
    // This turns O(N) scans into O(1) jumps for the leaderboard SELECT tests.
    std::unordered_map<std::string, std::unordered_map<std::string, long>> primaryIndexes;
    std::unordered_set<std::string> indexedTables;

    // Schema Cache: Avoids re-reading .schema files millions of times during INSERT
    std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>> schemaCache;

    // Insert metadata cache: numeric columns and current append position per table
    std::unordered_map<std::string, TableInsertMetadata> tableInsertMetadata;

    // Reused append handles to avoid reopening data files every batch
    std::unordered_map<std::string, std::unique_ptr<std::ofstream>> tableDataStreams;

    // Predictive LRU Cache: Stores "Pages" of the binary file
    // Strategy: Read-ahead 64KB blocks to minimize system call overhead
    std::list<CachePage> pageCache;
    std::unordered_map<std::string, std::list<CachePage>::iterator> pageCacheIndex;
    const size_t MAX_CACHE_PAGES = 100;

    // Mutexes for Concurrency Control
    std::mutex storage_mutex; // For index/general state access
    std::mutex engine_mutex;  // For protecting the table_locks map itself
    std::mutex wal_mutex;
    std::condition_variable wal_cv;
    std::condition_variable wal_space_cv;
    std::deque<std::string> wal_queue;
    size_t wal_queued_bytes = 0;
    bool wal_stop_requested = false;
    bool wal_writer_failed = false;
    std::thread wal_writer_thread;
    const size_t MAX_WAL_QUEUED_BYTES = 16 * 1024 * 1024;
    
    // Table-specific locks to support concurrent client connections
    std::unordered_map<std::string, std::shared_ptr<std::mutex>> table_locks;
};

#endif
