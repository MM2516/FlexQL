#include "../../include/storage/storage.hpp"
#include <iostream>
#include <chrono>
#include <mutex>
#include <regex>
#include <algorithm>
#include <cctype>
#include <utility>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

namespace {

enum class ColumnTypeKind {
    Int,
    Decimal,
    Varchar,
    DateTime,
    Unknown
};

struct ParsedColumnType {
    ColumnTypeKind kind = ColumnTypeKind::Unknown;
    size_t varcharLimit = 0;
};

std::string toUpperCopy(const std::string& value) {
    std::string upper = value;
    std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char ch) {
        return static_cast<char>(std::toupper(ch));
    });
    return upper;
}

ParsedColumnType parseColumnType(const std::string& typeName) {
    ParsedColumnType parsed;
    std::string upper = toUpperCopy(typeName);

    if (upper == "INT") {
        parsed.kind = ColumnTypeKind::Int;
        return parsed;
    }
    if (upper == "DECIMAL") {
        parsed.kind = ColumnTypeKind::Decimal;
        return parsed;
    }
    if (upper == "DATETIME") {
        parsed.kind = ColumnTypeKind::DateTime;
        return parsed;
    }
    if (upper == "VARCHAR") {
        parsed.kind = ColumnTypeKind::Varchar;
        return parsed;
    }

    constexpr const char* varcharPrefix = "VARCHAR(";
    if (upper.rfind(varcharPrefix, 0) == 0 && upper.back() == ')') {
        std::string lengthText = upper.substr(std::char_traits<char>::length(varcharPrefix));
        lengthText.pop_back();
        if (lengthText.empty()) {
            return parsed;
        }

        for (char ch : lengthText) {
            if (!std::isdigit(static_cast<unsigned char>(ch))) {
                return parsed;
            }
        }

        try {
            parsed.varcharLimit = static_cast<size_t>(std::stoul(lengthText));
        } catch (...) {
            return ParsedColumnType{};
        }

        if (parsed.varcharLimit == 0) {
            return ParsedColumnType{};
        }

        parsed.kind = ColumnTypeKind::Varchar;
        return parsed;
    }

    return parsed;
}

bool isValidInt(const std::string& s) {
    if (s.empty()) return false;

    size_t pos = 0;
    if (s[pos] == '+' || s[pos] == '-') {
        ++pos;
    }
    if (pos == s.size()) {
        return false;
    }

    for (; pos < s.size(); ++pos) {
        if (!std::isdigit(static_cast<unsigned char>(s[pos]))) {
            return false;
        }
    }
    return true;
}

} // namespace

StorageEngine::StorageEngine() {
    recoverFromWAL();
}

StorageEngine::~StorageEngine() {
    if (wal_writer_thread.joinable()) {
        wal_writer_thread.join();
    }

    for (auto& entry : tableDataStreams) {
        if (entry.second && entry.second->is_open()) {
            entry.second->close();
        }
    }
}

// Helper to validate decimal/int types
bool isValidDecimal(const std::string& s) {
    if (s.empty()) return false;

    size_t pos = 0;
    if (s[pos] == '+' || s[pos] == '-') {
        ++pos;
    }

    bool sawDigit = false;
    bool sawDot = false;
    for (; pos < s.size(); ++pos) {
        unsigned char ch = static_cast<unsigned char>(s[pos]);
        if (std::isdigit(ch)) {
            sawDigit = true;
            continue;
        }
        if (s[pos] == '.' && !sawDot) {
            sawDot = true;
            continue;
        }
        return false;
    }

    return sawDigit;
}

// Helper to validate datetime format
bool isValidDateTime(const std::string& s) {
    // Matches YYYY-MM-DD HH:MM:SS or YYYY-MM-DD
    std::regex datetime_pattern(R"(\d{4}-\d{2}-\d{2}(\s\d{2}:\d{2}:\d{2})?)");
    return std::regex_match(s, datetime_pattern);
}

bool validateValueForType(const std::string& value, const ParsedColumnType& columnType) {
    switch (columnType.kind) {
        case ColumnTypeKind::Int:
            return isValidInt(value);
        case ColumnTypeKind::Decimal:
            return isValidDecimal(value);
        case ColumnTypeKind::Varchar:
            return columnType.varcharLimit == 0 || value.size() <= columnType.varcharLimit;
        case ColumnTypeKind::DateTime:
            return isValidDateTime(value);
        case ColumnTypeKind::Unknown:
            return false;
    }
    return false;
}

bool validateSchemaDefinition(const std::vector<std::pair<std::string, std::string>>& schema) {
    if (schema.empty()) {
        return false;
    }

    for (const auto& column : schema) {
        if (column.first.empty()) {
            return false;
        }
        if (parseColumnType(column.second).kind == ColumnTypeKind::Unknown) {
            return false;
        }
    }
    return true;
}

bool writeFully(int fd, const char* data, size_t size) {
    size_t written = 0;
    while (written < size) {
        ssize_t rc = ::write(fd, data + written, size - written);
        if (rc <= 0) {
            return false;
        }
        written += static_cast<size_t>(rc);
    }
    return true;
}

bool appendWalBufferSync(const std::string& walPath, const std::string& walBuffer) {
    int fd = ::open(walPath.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        return false;
    }

    bool ok = writeFully(fd, walBuffer.data(), walBuffer.size()) && ::fsync(fd) == 0;
    ::close(fd);
    return ok;
}

bool fsyncPath(const std::string& path) {
    int fd = ::open(path.c_str(), O_WRONLY);
    if (fd < 0) {
        return false;
    }

    bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
}

// Redirects single row inserts to the batch processor for consistent logic
bool StorageEngine::insertRow(const ParsedQuery& query) {
    if (query.batchValues.empty() && !query.values.empty()) {
        ParsedQuery batchQuery = query;
        batchQuery.batchValues.push_back(query.values);
        return insertBatch(batchQuery);
    }
    return insertBatch(query);
}

// LEADERBOARD OPTIMIZATION: High-Throughput Buffered Batch Insertion
bool StorageEngine::insertBatch(const ParsedQuery& query) {
    // 1. Get Table-Level Lock for concurrency
    std::lock_guard<std::mutex> lock(getTableLock(query.tableName));

    // 2. Ensure Schema is cached in RAM
    if (schemaCache.find(query.tableName) == schemaCache.end()) {
        std::ifstream schemaFile(getSchemaPath(query.tableName));
        if (!schemaFile.is_open()) return false;
        std::string sName, sType;
        while (schemaFile >> sName >> sType) {
            schemaCache[query.tableName].push_back({sName, sType});
        }
    }
    auto& schema = schemaCache[query.tableName];
    TableInsertMetadata metadataCopy;
    std::vector<ParsedColumnType> parsedSchemaTypes;
    {
        std::lock_guard<std::mutex> engineLock(engine_mutex);
        auto& metadata = tableInsertMetadata[query.tableName];
        if (metadata.numericColumnIndices.empty()) {
            metadata.numericColumnIndices.reserve(schema.size());
            for (size_t i = 0; i < schema.size(); ++i) {
                ParsedColumnType columnType = parseColumnType(schema[i].second);
                if (columnType.kind == ColumnTypeKind::Unknown) {
                    return false;
                }
                if (columnType.kind == ColumnTypeKind::Decimal || columnType.kind == ColumnTypeKind::Int) {
                    metadata.numericColumnIndices.push_back(i);
                }
            }
        }

        if (!metadata.hasKnownOffset) {
            struct stat stat_buf;
            if (stat(getTablePath(query.tableName).c_str(), &stat_buf) == 0) {
                metadata.nextDataOffset = static_cast<long>(stat_buf.st_size);
            } else {
                metadata.nextDataOffset = 0;
            }
            metadata.hasKnownOffset = true;
        }

        metadataCopy = metadata;
    }
    parsedSchemaTypes.reserve(schema.size());
    for (const auto& column : schema) {
        ParsedColumnType columnType = parseColumnType(column.second);
        if (columnType.kind == ColumnTypeKind::Unknown) {
            return false;
        }
        parsedSchemaTypes.push_back(columnType);
    }

    // 3. Reuse a persistent append stream for this table across batches.
    std::ofstream* dataFile = nullptr;
    {
        std::lock_guard<std::mutex> engineLock(engine_mutex);
        auto& streamPtr = tableDataStreams[query.tableName];
        if (!streamPtr) {
            streamPtr = std::make_unique<std::ofstream>(getTablePath(query.tableName), std::ios::app | std::ios::binary);
        }
        if (!streamPtr || !streamPtr->is_open()) {
            return false;
        }
        dataFile = streamPtr.get();
    }
    // 4. Reuse per-thread buffers across benchmark batches to reduce allocator churn.
    thread_local std::string batchBuffer;
    thread_local std::string walBuffer;
    thread_local std::vector<std::pair<std::string, long>> indexEntries;
    batchBuffer.clear();
    walBuffer.clear();
    indexEntries.clear();
    batchBuffer.reserve(query.batchValues.size() * (sizeof(std::time_t) + schema.size() * (sizeof(uint32_t) + 64)));
    walBuffer.reserve(query.batchValues.size() * (sizeof(uint32_t) * 2 + query.tableName.size() + schema.size() * (sizeof(uint32_t) + 64)));

    auto now = std::chrono::system_clock::now();
    auto expiry = std::chrono::system_clock::to_time_t(now + std::chrono::hours(24));
    uint32_t tableNameLength = static_cast<uint32_t>(query.tableName.length());
    
    // 5. Build valid WAL records, table rows, and index updates in one pass.
    long startOffset = metadataCopy.nextDataOffset;
    indexEntries.reserve(query.batchValues.size());

    for (const auto& rowValues : query.batchValues) {
        if (rowValues.size() != schema.size()) {
            return false;
        }

        for (size_t i = 0; i < rowValues.size(); ++i) {
            if (!validateValueForType(rowValues[i], parsedSchemaTypes[i])) {
                return false;
            }
        }

        // Record the exact offset for the Primary Index
        long currentOffset = startOffset + batchBuffer.size();

        walBuffer.append(reinterpret_cast<const char*>(&tableNameLength), sizeof(tableNameLength));
        walBuffer.append(query.tableName);
        walBuffer.append(reinterpret_cast<const char*>(&expiry), sizeof(expiry));
        uint32_t valueCount = static_cast<uint32_t>(rowValues.size());
        walBuffer.append(reinterpret_cast<const char*>(&valueCount), sizeof(valueCount));
        for (const auto& val : rowValues) {
            uint32_t length = static_cast<uint32_t>(val.length());
            walBuffer.append(reinterpret_cast<const char*>(&length), sizeof(length));
            walBuffer.append(val);
        }

        // Serialize row into the batchBuffer
        batchBuffer.append(reinterpret_cast<const char*>(&expiry), sizeof(expiry));
        for (const auto& val : rowValues) {
            uint32_t length = static_cast<uint32_t>(val.length());
            batchBuffer.append(reinterpret_cast<const char*>(&length), sizeof(length));
            batchBuffer.append(val);
        }

        if (!rowValues.empty()) {
            indexEntries.push_back({rowValues[0], currentOffset});
        }
    }

    // 6. Persist WAL first, then write table data, then fsync data.
    if (!walBuffer.empty()) {
        std::lock_guard<std::mutex> walLock(wal_mutex);
        if (!appendWalBufferSync(getWALPath(), walBuffer)) {
            return false;
        }
    }
    if (!batchBuffer.empty()) {
        dataFile->write(batchBuffer.data(), batchBuffer.size());
        dataFile->flush();
        if (!dataFile->good() || !fsyncPath(getTablePath(query.tableName))) {
            return false;
        }
    }

    // 7. Publish new primary-key offsets with one lock acquisition.
    if (!indexEntries.empty()) {
        std::lock_guard<std::mutex> indexLock(engine_mutex);
        auto& tableIndex = primaryIndexes[query.tableName];
        for (const auto& entry : indexEntries) {
            tableIndex[entry.first] = entry.second;
        }
        auto& metadata = tableInsertMetadata[query.tableName];
        metadata.numericColumnIndices = metadataCopy.numericColumnIndices;
        metadata.nextDataOffset = startOffset + static_cast<long>(batchBuffer.size());
        metadata.hasKnownOffset = true;
    }
    if (indexEntries.empty() && !batchBuffer.empty()) {
        std::lock_guard<std::mutex> indexLock(engine_mutex);
        auto& metadata = tableInsertMetadata[query.tableName];
        metadata.numericColumnIndices = metadataCopy.numericColumnIndices;
        metadata.nextDataOffset = startOffset + static_cast<long>(batchBuffer.size());
        metadata.hasKnownOffset = true;
    }

    if (!batchBuffer.empty()) {
        invalidateCachedPages(query.tableName);
    }

    return true;
}

std::string StorageEngine::getTablePath(std::string tableName) {
    return "data/tables/" + tableName + ".data"; //
}

std::string StorageEngine::getSchemaPath(std::string tableName) {
    return "data/tables/" + tableName + ".schema"; //
}

std::string StorageEngine::getWALPath() {
    return "data/wal/redo.log"; //
}

size_t StorageEngine::readCachedPage(const std::string& tableName, long offset, size_t pageSize, std::vector<char>& outData) {
    const std::string cacheKey = tableName + ":" + std::to_string(offset);
    {
        std::lock_guard<std::mutex> lock(storage_mutex);
        auto it = pageCacheIndex.find(cacheKey);
        if (it != pageCacheIndex.end()) {
            pageCache.splice(pageCache.begin(), pageCache, it->second);
            outData = it->second->data;
            return outData.size();
        }
    }

    std::ifstream file(getTablePath(tableName), std::ios::binary);
    if (!file.is_open()) {
        outData.clear();
        return 0;
    }

    file.seekg(offset);
    std::vector<char> pageData(pageSize);
    file.read(pageData.data(), static_cast<std::streamsize>(pageSize));
    pageData.resize(static_cast<size_t>(file.gcount()));
    if (pageData.empty()) {
        outData.clear();
        return 0;
    }

    {
        std::lock_guard<std::mutex> lock(storage_mutex);
        auto existing = pageCacheIndex.find(cacheKey);
        if (existing != pageCacheIndex.end()) {
            pageCache.splice(pageCache.begin(), pageCache, existing->second);
            outData = existing->second->data;
            return outData.size();
        }

        pageCache.push_front(CachePage{tableName, offset, pageData});
        pageCacheIndex[cacheKey] = pageCache.begin();

        while (pageCache.size() > MAX_CACHE_PAGES) {
            const auto& evicted = pageCache.back();
            pageCacheIndex.erase(evicted.tableName + ":" + std::to_string(evicted.offset));
            pageCache.pop_back();
        }
    }

    outData = std::move(pageData);
    return outData.size();
}

void StorageEngine::invalidateCachedPages(const std::string& tableName) {
    std::lock_guard<std::mutex> lock(storage_mutex);
    for (auto it = pageCache.begin(); it != pageCache.end();) {
        if (it->tableName == tableName) {
            pageCacheIndex.erase(it->tableName + ":" + std::to_string(it->offset));
            it = pageCache.erase(it);
        } else {
            ++it;
        }
    }
}

bool StorageEngine::getSchema(const std::string& tableName, std::vector<std::pair<std::string, std::string>>& outSchema) {
    std::lock_guard<std::mutex> lock(getTableLock(tableName));
    if (schemaCache.find(tableName) == schemaCache.end()) {
        std::ifstream schemaFile(getSchemaPath(tableName));
        if (!schemaFile.is_open()) {
            return false;
        }

        std::string sName, sType;
        while (schemaFile >> sName >> sType) {
            schemaCache[tableName].push_back({sName, sType});
        }
    }

    outSchema = schemaCache[tableName];
    return !outSchema.empty();
}

void StorageEngine::flushTableDataStream(const std::string& tableName) {
    std::lock_guard<std::mutex> lock(engine_mutex);
    auto it = tableDataStreams.find(tableName);
    if (it != tableDataStreams.end() && it->second && it->second->is_open()) {
        it->second->flush();
    }
}

void StorageEngine::walWriterLoop() {
    std::ofstream walFile(getWALPath(), std::ios::app | std::ios::binary);
    if (!walFile.is_open()) {
        std::lock_guard<std::mutex> lock(wal_mutex);
        wal_writer_failed = true;
        wal_space_cv.notify_all();
        return;
    }

    constexpr size_t WAL_FLUSH_THRESHOLD_BYTES = 4 * 1024 * 1024;
    constexpr auto WAL_FLUSH_INTERVAL = std::chrono::milliseconds(50);
    size_t bytesSinceFlush = 0;
    auto lastFlushTime = std::chrono::steady_clock::now();

    while (true) {
        std::deque<std::string> localQueue;
        {
            std::unique_lock<std::mutex> lock(wal_mutex);
            wal_cv.wait_for(lock, std::chrono::milliseconds(10), [&]() {
                return wal_stop_requested || !wal_queue.empty();
            });

            if (wal_queue.empty() && wal_stop_requested) {
                break;
            }

            if (!wal_queue.empty()) {
                localQueue.swap(wal_queue);
                wal_queued_bytes = 0;
                wal_space_cv.notify_all();
            }
        }

        if (localQueue.empty()) {
            continue;
        }

        for (const auto& buffer : localQueue) {
            walFile.write(buffer.data(), buffer.size());
            if (!walFile.good()) {
                std::lock_guard<std::mutex> lock(wal_mutex);
                wal_writer_failed = true;
                wal_space_cv.notify_all();
                return;
            }
            bytesSinceFlush += buffer.size();
        }

        auto now = std::chrono::steady_clock::now();
        bool shouldFlush = bytesSinceFlush >= WAL_FLUSH_THRESHOLD_BYTES ||
                           (now - lastFlushTime) >= WAL_FLUSH_INTERVAL;
        if (shouldFlush) {
            walFile.flush();
            if (!walFile.good()) {
                std::lock_guard<std::mutex> lock(wal_mutex);
                wal_writer_failed = true;
                wal_space_cv.notify_all();
                return;
            }
            bytesSinceFlush = 0;
            lastFlushTime = now;
        }
    }

    walFile.flush();
}

// Optimization: Thread-safe Primary Index Lookup
long StorageEngine::getOffsetFromIndex(const std::string& tableName, const std::string& primaryKey) {
    std::lock_guard<std::mutex> lock(engine_mutex); 
    auto it = primaryIndexes.find(tableName);
    if (it != primaryIndexes.end()) {
        auto idxIt = it->second.find(primaryKey);
        if (idxIt != it->second.end()) return idxIt->second;
    }
    return -1; 
}

// Warm-up: Populate indexes from disk on startup
void StorageEngine::buildIndex(const std::string& tableName) {
    std::lock_guard<std::mutex> lock(getTableLock(tableName));
    {
        std::lock_guard<std::mutex> engineLock(engine_mutex);
        if (indexedTables.find(tableName) != indexedTables.end()) {
            return;
        }
    }

    std::string path = getTablePath(tableName);
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) return;

    if (schemaCache.find(tableName) == schemaCache.end()) {
        std::ifstream schemaFile(getSchemaPath(tableName));
        std::string sName, sType;
        while (schemaFile >> sName >> sType) schemaCache[tableName].push_back({sName, sType});
    }
    auto& schema = schemaCache[tableName];

    while (true) {
        long offset = file.tellg();
        std::time_t expiry;
        if (!file.read(reinterpret_cast<char*>(&expiry), sizeof(expiry))) break;

        for (size_t i = 0; i < schema.size(); ++i) {
            uint32_t len;
            if (!file.read(reinterpret_cast<char*>(&len), sizeof(len))) break;
            if (i == 0) { // Primary Key is always the first column
                std::string pk(len, ' ');
                file.read(&pk[0], len);
                {
                    std::lock_guard<std::mutex> engineLock(engine_mutex);
                    primaryIndexes[tableName][pk] = offset;
                }
            } else {
                file.seekg(len, std::ios::cur); 
            }
        }
    }

    {
        std::lock_guard<std::mutex> engineLock(engine_mutex);
        indexedTables.insert(tableName);
    }
}

void StorageEngine::warmUpIndexes() {
    DIR* dir = opendir("data/tables");
    if (!dir) {
        return;
    }

    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        std::string fileName = entry->d_name;
        if (fileName.size() <= 7 || fileName.substr(fileName.size() - 7) != ".schema") {
            continue;
        }

        std::string tableName = fileName.substr(0, fileName.size() - 7);
        buildIndex(tableName);
    }

    closedir(dir);
}

// WAL implementation for fault tolerance
bool StorageEngine::writeToWAL(const std::string& tableName, const std::vector<std::string>& values) {
    std::vector<std::vector<std::string>> batchValues = {values};
    return writeBatchToWAL(tableName, batchValues);
}

// Table Creation logic
bool StorageEngine::createTable(const ParsedQuery& query) {
    std::lock_guard<std::mutex> tableLock(getTableLock(query.tableName));

    if (!validateSchemaDefinition(query.schema)) {
        return false;
    }

    std::unique_ptr<std::ofstream> oldStream;
    {
        std::lock_guard<std::mutex> engineLock(engine_mutex);
        schemaCache.erase(query.tableName);
        tableInsertMetadata.erase(query.tableName);
        primaryIndexes.erase(query.tableName);
        indexedTables.erase(query.tableName);

        auto streamIt = tableDataStreams.find(query.tableName);
        if (streamIt != tableDataStreams.end()) {
            oldStream = std::move(streamIt->second);
            tableDataStreams.erase(streamIt);
        }
    }

    if (oldStream && oldStream->is_open()) {
        oldStream->close();
    }

    std::ofstream schemaFile(getSchemaPath(query.tableName), std::ios::out | std::ios::trunc);
    if (!schemaFile.is_open()) return false;

    for (const auto& col : query.schema) {
        schemaFile << col.first << " " << col.second << "\n";
    }
    schemaFile.close();

    std::ofstream dataFile(getTablePath(query.tableName), std::ios::binary | std::ios::out | std::ios::trunc);
    dataFile.close();
    invalidateCachedPages(query.tableName);
    return true;
}

void StorageEngine::recoverFromWAL() {
    std::cout << "FlexQL: Checking WAL for pending transactions..." << std::endl;

    std::ifstream walFile(getWALPath(), std::ios::binary);
    if (!walFile.is_open()) {
        return;
    }

    std::unordered_map<std::string, std::unique_ptr<std::ofstream>> recoveryStreams;
    std::unordered_map<std::string, long> recoveryOffsets;

    while (true) {
        uint32_t tableNameLength = 0;
        if (!walFile.read(reinterpret_cast<char*>(&tableNameLength), sizeof(tableNameLength))) {
            break;
        }

        std::string tableName(tableNameLength, '\0');
        if (!walFile.read(&tableName[0], tableNameLength)) {
            break;
        }

        std::time_t expiry = 0;
        if (!walFile.read(reinterpret_cast<char*>(&expiry), sizeof(expiry))) {
            break;
        }

        uint32_t valueCount = 0;
        if (!walFile.read(reinterpret_cast<char*>(&valueCount), sizeof(valueCount))) {
            break;
        }

        std::vector<std::string> rowValues;
        rowValues.reserve(valueCount);
        bool completeRecord = true;
        for (uint32_t i = 0; i < valueCount; ++i) {
            uint32_t valueLength = 0;
            if (!walFile.read(reinterpret_cast<char*>(&valueLength), sizeof(valueLength))) {
                completeRecord = false;
                break;
            }
            std::string value(valueLength, '\0');
            if (valueLength > 0 && !walFile.read(&value[0], valueLength)) {
                completeRecord = false;
                break;
            }
            rowValues.push_back(std::move(value));
        }
        if (!completeRecord || rowValues.empty()) {
            break;
        }

        buildIndex(tableName);
        if (getOffsetFromIndex(tableName, rowValues[0]) != -1) {
            continue;
        }

        std::vector<std::pair<std::string, std::string>> schema;
        if (!getSchema(tableName, schema) || rowValues.size() != schema.size()) {
            continue;
        }

        auto streamIt = recoveryStreams.find(tableName);
        if (streamIt == recoveryStreams.end()) {
            recoveryStreams[tableName] = std::make_unique<std::ofstream>(getTablePath(tableName), std::ios::app | std::ios::binary);
            streamIt = recoveryStreams.find(tableName);
            struct stat stat_buf;
            if (stat(getTablePath(tableName).c_str(), &stat_buf) == 0) {
                recoveryOffsets[tableName] = static_cast<long>(stat_buf.st_size);
            } else {
                recoveryOffsets[tableName] = 0;
            }
        }

        std::ofstream* dataFile = streamIt->second.get();
        if (!dataFile || !dataFile->is_open()) {
            continue;
        }

        long currentOffset = recoveryOffsets[tableName];
        dataFile->write(reinterpret_cast<const char*>(&expiry), sizeof(expiry));
        for (const auto& value : rowValues) {
            uint32_t valueLength = static_cast<uint32_t>(value.length());
            dataFile->write(reinterpret_cast<const char*>(&valueLength), sizeof(valueLength));
            dataFile->write(value.data(), valueLength);
            currentOffset += static_cast<long>(sizeof(valueLength) + valueLength);
        }
        currentOffset += static_cast<long>(sizeof(expiry));
        dataFile->flush();

        {
            std::lock_guard<std::mutex> engineLock(engine_mutex);
            primaryIndexes[tableName][rowValues[0]] = recoveryOffsets[tableName];
            tableInsertMetadata[tableName].hasKnownOffset = true;
            tableInsertMetadata[tableName].nextDataOffset = currentOffset;
        }
        recoveryOffsets[tableName] = currentOffset;
    }

    for (auto& entry : recoveryStreams) {
        if (entry.second && entry.second->is_open()) {
            entry.second->flush();
            fsyncPath(getTablePath(entry.first));
            entry.second->close();
        }
    }

    std::ofstream truncateWal(getWALPath(), std::ios::binary | std::ios::trunc);
    truncateWal.close();
}

bool StorageEngine::writeBatchToWAL(const std::string& tableName, const std::vector<std::vector<std::string>>& batch) {
    std::string walBuffer;
    uint32_t tLen = tableName.length();
    walBuffer.reserve(batch.size() * (sizeof(uint32_t) * 2 + tableName.size() + 64));

    for (const auto& row : batch) {
        // [TableLen][TableName][NumValues]
        walBuffer.append(reinterpret_cast<const char*>(&tLen), sizeof(tLen));
        walBuffer.append(tableName);

        uint32_t vCount = row.size();
        walBuffer.append(reinterpret_cast<const char*>(&vCount), sizeof(vCount));

        for (const auto& v : row) {
            uint32_t vLen = v.length();
            walBuffer.append(reinterpret_cast<const char*>(&vLen), sizeof(vLen));
            walBuffer.append(v);
        }
    }

    if (walBuffer.empty()) {
        return true;
    }

    {
        std::unique_lock<std::mutex> walLock(wal_mutex);
        wal_space_cv.wait(walLock, [&]() {
            return wal_stop_requested || wal_writer_failed ||
                   wal_queued_bytes + walBuffer.size() <= MAX_WAL_QUEUED_BYTES;
        });
        if (wal_stop_requested || wal_writer_failed) {
            return false;
        }

        wal_queued_bytes += walBuffer.size();
        wal_queue.push_back(std::move(walBuffer));
    }
    wal_cv.notify_one();
    return true;
}
