#include "../../include/storage/storage.hpp"
#include <iostream>
#include <chrono>
#include <mutex>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>
#include <utility>
#include <sstream>
#include <iomanip>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

namespace {

constexpr char kBatchWalMagic[] = "FWALB01";
constexpr size_t kBatchWalMagicSize = sizeof(kBatchWalMagic) - 1;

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

constexpr size_t kStoredDateTimeWidth = 19;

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

std::string formatDoubleCompact(double value) {
    std::ostringstream out;
    out << std::setprecision(15) << value;
    std::string text = out.str();
    size_t dotPos = text.find('.');
    if (dotPos != std::string::npos) {
        while (!text.empty() && text.back() == '0') {
            text.pop_back();
        }
        if (!text.empty() && text.back() == '.') {
            text.pop_back();
        }
    }
    if (text.empty()) {
        return "0";
    }
    return text;
}

std::string normalizeTypedValueForIndex(const std::string& value, int kindValue) {
    ColumnTypeKind kind = static_cast<ColumnTypeKind>(kindValue);
    switch (kind) {
        case ColumnTypeKind::Int:
            try {
                return std::to_string(std::stoll(value));
            } catch (...) {
                return value;
            }
        case ColumnTypeKind::Decimal:
            try {
                return formatDoubleCompact(std::stod(value));
            } catch (...) {
                return value;
            }
        case ColumnTypeKind::Varchar:
        case ColumnTypeKind::DateTime:
        case ColumnTypeKind::Unknown:
            return value;
    }
    return value;
}

} // namespace

bool syncFD(int fd);
void resetPendingSyncBytes(std::unordered_map<std::string, size_t>& tablePendingSyncBytes);
void resetPendingSyncBatches(std::unordered_map<std::string, size_t>& tablePendingSyncBatches);
template <typename T>
void appendBinary(std::string& buffer, const T& value);

bool isFixedWidthDigits(const std::string& s, size_t start, size_t count) {
    if (start + count > s.size()) {
        return false;
    }
    for (size_t i = start; i < start + count; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) {
            return false;
        }
    }
    return true;
}

bool shouldAdaptiveSync(size_t pendingBytes, size_t pendingBatches,
                        std::chrono::steady_clock::time_point lastSyncTime,
                        size_t byteThreshold, size_t batchThreshold,
                        std::chrono::milliseconds intervalThreshold) {
    if (pendingBytes >= byteThreshold) {
        return true;
    }
    if (pendingBatches >= batchThreshold) {
        return true;
    }
    if (intervalThreshold.count() <= 0) {
        return false;
    }
    return (std::chrono::steady_clock::now() - lastSyncTime) >= intervalThreshold;
}

StorageEngine::StorageEngine() {
    recoverFromWAL();
}

StorageEngine::~StorageEngine() {
    for (auto& entry : tableWriteFDs) {
        if (entry.second >= 0) {
            syncFD(entry.second);
        }
    }
    resetPendingSyncBytes(tablePendingSyncBytes);
    resetPendingSyncBatches(tablePendingSyncBatches);

    for (auto& entry : tableWriteFDs) {
        if (entry.second >= 0) {
            ::close(entry.second);
        }
    }

    for (auto& entry : tableReadFDs) {
        if (entry.second >= 0) {
            ::close(entry.second);
        }
    }

    if (walFD >= 0) {
        syncFD(walFD);
        ::close(walFD);
    }
}

// Validation stays lightweight because it runs inside the insert hot path.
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

// DATETIME accepts YYYY-MM-DD and YYYY-MM-DD HH:MM:SS.
bool isValidDateTime(const std::string& s) {
    if (s.size() != 10 && s.size() != 19) {
        return false;
    }
    if (!isFixedWidthDigits(s, 0, 4) || s[4] != '-' ||
        !isFixedWidthDigits(s, 5, 2) || s[7] != '-' ||
        !isFixedWidthDigits(s, 8, 2)) {
        return false;
    }
    if (s.size() == 10) {
        return true;
    }
    return s[10] == ' ' &&
           isFixedWidthDigits(s, 11, 2) && s[13] == ':' &&
           isFixedWidthDigits(s, 14, 2) && s[16] == ':' &&
           isFixedWidthDigits(s, 17, 2);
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

bool validateValueForCachedType(const std::string& value, int kindValue, size_t varcharLimit) {
    ParsedColumnType columnType;
    columnType.kind = static_cast<ColumnTypeKind>(kindValue);
    columnType.varcharLimit = varcharLimit;
    return validateValueForType(value, columnType);
}

bool parseExpiryTimestamp(const std::string& value, int kindValue, std::time_t& outExpiry) {
    ColumnTypeKind kind = static_cast<ColumnTypeKind>(kindValue);
    try {
        switch (kind) {
            case ColumnTypeKind::Int:
                outExpiry = static_cast<std::time_t>(std::stoll(value));
                return true;
            case ColumnTypeKind::Decimal:
                outExpiry = static_cast<std::time_t>(std::stod(value));
                return true;
            case ColumnTypeKind::DateTime: {
                std::tm tm = {};
                std::istringstream input(value);
                if (value.size() == 10) {
                    input >> std::get_time(&tm, "%Y-%m-%d");
                } else {
                    input >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
                }
                if (input.fail()) {
                    return false;
                }
                std::time_t parsed = std::mktime(&tm);
                if (parsed == static_cast<std::time_t>(-1)) {
                    return false;
                }
                outExpiry = parsed;
                return true;
            }
            case ColumnTypeKind::Varchar:
            case ColumnTypeKind::Unknown:
                return false;
        }
    } catch (...) {
        return false;
    }

    return false;
}

bool appendTypedValue(std::string& buffer, const std::string& value, int kindValue, size_t varcharLimit) {
    ParsedColumnType columnType;
    columnType.kind = static_cast<ColumnTypeKind>(kindValue);
    columnType.varcharLimit = varcharLimit;

    if (!validateValueForType(value, columnType)) {
        return false;
    }

    switch (columnType.kind) {
        case ColumnTypeKind::Int: {
            int64_t numericValue = 0;
            try {
                numericValue = std::stoll(value);
            } catch (...) {
                return false;
            }
            appendBinary(buffer, numericValue);
            return true;
        }
        case ColumnTypeKind::Decimal: {
            double numericValue = 0.0;
            try {
                numericValue = std::stod(value);
            } catch (...) {
                return false;
            }
            appendBinary(buffer, numericValue);
            return true;
        }
        case ColumnTypeKind::DateTime: {
            uint8_t textLength = static_cast<uint8_t>(value.size());
            appendBinary(buffer, textLength);
            buffer.append(value);
            if (value.size() < kStoredDateTimeWidth) {
                buffer.append(kStoredDateTimeWidth - value.size(), '\0');
            }
            return true;
        }
        case ColumnTypeKind::Varchar: {
            uint32_t length = static_cast<uint32_t>(value.length());
            appendBinary(buffer, length);
            buffer.append(value);
            return true;
        }
        case ColumnTypeKind::Unknown:
            return false;
    }

    return false;
}

bool readTypedValue(std::istream& input, int kindValue, size_t varcharLimit, std::string& outValue) {
    (void)varcharLimit;
    ColumnTypeKind kind = static_cast<ColumnTypeKind>(kindValue);
    switch (kind) {
        case ColumnTypeKind::Int: {
            int64_t numericValue = 0;
            if (!input.read(reinterpret_cast<char*>(&numericValue), sizeof(numericValue))) {
                return false;
            }
            outValue = std::to_string(numericValue);
            return true;
        }
        case ColumnTypeKind::Decimal: {
            double numericValue = 0.0;
            if (!input.read(reinterpret_cast<char*>(&numericValue), sizeof(numericValue))) {
                return false;
            }
            outValue = formatDoubleCompact(numericValue);
            return true;
        }
        case ColumnTypeKind::DateTime: {
            uint8_t textLength = 0;
            if (!input.read(reinterpret_cast<char*>(&textLength), sizeof(textLength))) {
                return false;
            }
            char stored[kStoredDateTimeWidth] = {};
            if (!input.read(stored, kStoredDateTimeWidth)) {
                return false;
            }
            outValue.assign(stored, stored + std::min<size_t>(textLength, kStoredDateTimeWidth));
            return true;
        }
        case ColumnTypeKind::Varchar: {
            uint32_t length = 0;
            if (!input.read(reinterpret_cast<char*>(&length), sizeof(length))) {
                return false;
            }
            outValue.assign(length, '\0');
            if (length > 0 && !input.read(&outValue[0], length)) {
                return false;
            }
            return true;
        }
        case ColumnTypeKind::Unknown:
            return false;
    }
    return false;
}

bool skipTypedValue(std::istream& input, int kindValue, size_t varcharLimit) {
    (void)varcharLimit;
    ColumnTypeKind kind = static_cast<ColumnTypeKind>(kindValue);
    switch (kind) {
        case ColumnTypeKind::Int:
            input.seekg(sizeof(int64_t), std::ios::cur);
            return static_cast<bool>(input);
        case ColumnTypeKind::Decimal:
            input.seekg(sizeof(double), std::ios::cur);
            return static_cast<bool>(input);
        case ColumnTypeKind::DateTime:
            input.seekg(sizeof(uint8_t) + kStoredDateTimeWidth, std::ios::cur);
            return static_cast<bool>(input);
        case ColumnTypeKind::Varchar: {
            uint32_t length = 0;
            if (!input.read(reinterpret_cast<char*>(&length), sizeof(length))) {
                return false;
            }
            input.seekg(length, std::ios::cur);
            return static_cast<bool>(input);
        }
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

template <typename T>
void appendBinary(std::string& buffer, const T& value) {
    buffer.append(reinterpret_cast<const char*>(&value), sizeof(T));
}

bool syncFD(int fd) {
    return fd >= 0 && ::fdatasync(fd) == 0;
}

bool syncPathFD(const std::string& path) {
    int fd = ::open(path.c_str(), O_WRONLY);
    if (fd < 0) {
        return false;
    }
    bool ok = syncFD(fd);
    ::close(fd);
    return ok;
}

void resetPendingSyncBytes(std::unordered_map<std::string, size_t>& tablePendingSyncBytes) {
    for (auto& entry : tablePendingSyncBytes) {
        entry.second = 0;
    }
}

void resetPendingSyncBatches(std::unordered_map<std::string, size_t>& tablePendingSyncBatches) {
    for (auto& entry : tablePendingSyncBatches) {
        entry.second = 0;
    }
}

// Single-row INSERT uses the same code path as batched INSERT to keep storage,
// WAL, and index maintenance consistent.
bool StorageEngine::insertRow(const ParsedQuery& query) {
    if (query.batchValues.empty() && !query.values.empty()) {
        ParsedQuery batchQuery = query;
        batchQuery.batchValues.push_back(query.values);
        return insertBatch(batchQuery);
    }
    return insertBatch(query);
}

// The batch insert path serializes each row once into the typed on-disk format,
// appends it to both the WAL and table buffer, then publishes new index offsets.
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
    {
        std::lock_guard<std::mutex> engineLock(engine_mutex);
        auto& metadata = tableInsertMetadata[query.tableName];
        if (metadata.columnTypeKinds.empty()) {
            metadata.columnTypeKinds.reserve(schema.size());
            metadata.varcharLimits.reserve(schema.size());
            metadata.numericColumnIndices.reserve(schema.size());
            for (size_t i = 0; i < schema.size(); ++i) {
                ParsedColumnType columnType = parseColumnType(schema[i].second);
                if (columnType.kind == ColumnTypeKind::Unknown) {
                    return false;
                }
                metadata.columnTypeKinds.push_back(static_cast<int>(columnType.kind));
                metadata.varcharLimits.push_back(columnType.varcharLimit);
                if (columnType.kind == ColumnTypeKind::Decimal || columnType.kind == ColumnTypeKind::Int) {
                    metadata.numericColumnIndices.push_back(i);
                }
                if (toUpperCopy(schema[i].first) == "EXPIRES_AT") {
                    metadata.hasExpiryColumn = true;
                    metadata.expiryColumnIndex = i;
                    metadata.expiryColumnKind = static_cast<int>(columnType.kind);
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

    // 3. Reuse a persistent append file descriptor for this table across batches.
    int dataFd = -1;
    {
        std::lock_guard<std::mutex> engineLock(engine_mutex);
        auto fdIt = tableWriteFDs.find(query.tableName);
        if (fdIt == tableWriteFDs.end() || fdIt->second < 0) {
            int fd = ::open(getTablePath(query.tableName).c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (fd < 0) {
                return false;
            }
            tableWriteFDs[query.tableName] = fd;
            dataFd = fd;
        } else {
            dataFd = fdIt->second;
        }
    }
    // 4. Reuse per-thread buffers across benchmark batches to reduce allocator churn.
    thread_local std::string batchBuffer;
    thread_local std::string walBuffer;
    thread_local std::string rowBuffer;
    thread_local std::vector<std::pair<std::string, long>> indexEntries;
    batchBuffer.clear();
    walBuffer.clear();
    rowBuffer.clear();
    indexEntries.clear();
    batchBuffer.reserve(query.batchValues.size() * (sizeof(std::time_t) + schema.size() * (sizeof(uint32_t) + 64)));
    walBuffer.reserve(query.batchValues.size() * (sizeof(uint32_t) * 2 + query.tableName.size() + schema.size() * (sizeof(uint32_t) + 64)));

    uint32_t tableNameLength = static_cast<uint32_t>(query.tableName.length());
    uint32_t batchRowCount = static_cast<uint32_t>(query.batchValues.size());
    
    // 5. Build one WAL batch record, table rows, and index updates in one pass.
    long startOffset = metadataCopy.nextDataOffset;
    indexEntries.reserve(query.batchValues.size());

    walBuffer.append(kBatchWalMagic, kBatchWalMagicSize);
    appendBinary(walBuffer, tableNameLength);
    walBuffer.append(query.tableName);
    appendBinary(walBuffer, batchRowCount);

    for (const auto& rowValues : query.batchValues) {
        if (rowValues.size() != schema.size()) {
            return false;
        }

        for (size_t i = 0; i < rowValues.size(); ++i) {
            if (!validateValueForCachedType(rowValues[i], metadataCopy.columnTypeKinds[i], metadataCopy.varcharLimits[i])) {
                return false;
            }
        }

        // Record the exact offset for the Primary Index
        long currentOffset = startOffset + batchBuffer.size();

        std::time_t expiry = std::numeric_limits<std::time_t>::max();
        if (metadataCopy.hasExpiryColumn) {
            if (!parseExpiryTimestamp(
                    rowValues[metadataCopy.expiryColumnIndex],
                    metadataCopy.expiryColumnKind,
                    expiry)) {
                return false;
            }
        }

        rowBuffer.clear();
        rowBuffer.reserve(sizeof(expiry) + rowValues.size() * 16);
        appendBinary(rowBuffer, expiry);
        for (size_t i = 0; i < rowValues.size(); ++i) {
            if (!appendTypedValue(rowBuffer, rowValues[i], metadataCopy.columnTypeKinds[i], metadataCopy.varcharLimits[i])) {
                return false;
            }
        }
        walBuffer.append(rowBuffer);
        batchBuffer.append(rowBuffer);

        if (!rowValues.empty()) {
            indexEntries.push_back({normalizeTypedValueForIndex(rowValues[0], metadataCopy.columnTypeKinds[0]), currentOffset});
        }
    }

    // 6. Persist WAL first, then write table data, then fsync data.
    if (!walBuffer.empty()) {
        std::lock_guard<std::mutex> walLock(wal_mutex);
        if (walFD < 0) {
            walFD = ::open(getWALPath().c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        }
        if (walFD < 0 || !writeFully(walFD, walBuffer.data(), walBuffer.size())) {
            return false;
        }
        walPendingSyncBytes += walBuffer.size();
        walPendingSyncBatches += 1;
        if (shouldAdaptiveSync(walPendingSyncBytes, walPendingSyncBatches, walLastSyncTime,
                               SYNC_THRESHOLD_BYTES, SYNC_THRESHOLD_BATCHES, SYNC_THRESHOLD_INTERVAL)) {
            if (!syncFD(walFD)) {
                return false;
            }
            walPendingSyncBytes = 0;
            walPendingSyncBatches = 0;
            walLastSyncTime = std::chrono::steady_clock::now();
        }
    }
    if (!batchBuffer.empty()) {
        if (!writeFully(dataFd, batchBuffer.data(), batchBuffer.size())) {
            return false;
        }
        std::lock_guard<std::mutex> engineLock(engine_mutex);
        size_t& pendingBytes = tablePendingSyncBytes[query.tableName];
        size_t& pendingBatches = tablePendingSyncBatches[query.tableName];
        auto& lastSyncTime = tableLastSyncTimes[query.tableName];
        if (lastSyncTime.time_since_epoch().count() == 0) {
            lastSyncTime = std::chrono::steady_clock::now();
        }
        pendingBytes += batchBuffer.size();
        pendingBatches += 1;
        if (shouldAdaptiveSync(pendingBytes, pendingBatches, lastSyncTime,
                               SYNC_THRESHOLD_BYTES, SYNC_THRESHOLD_BATCHES, SYNC_THRESHOLD_INTERVAL)) {
            if (!syncFD(dataFd)) {
                return false;
            }
            pendingBytes = 0;
            pendingBatches = 0;
            lastSyncTime = std::chrono::steady_clock::now();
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

    return true;
}

std::string StorageEngine::getTablePath(std::string tableName) {
    return "data/tables/" + tableName + ".data";
}

std::string StorageEngine::getSchemaPath(std::string tableName) {
    return "data/tables/" + tableName + ".schema";
}

std::string StorageEngine::getWALPath() {
    return "data/wal/redo.log";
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

    int tableFd = -1;
    {
        std::lock_guard<std::mutex> lock(engine_mutex);
        auto fdIt = tableReadFDs.find(tableName);
        if (fdIt == tableReadFDs.end() || fdIt->second < 0) {
            int fd = ::open(getTablePath(tableName).c_str(), O_RDONLY);
            if (fd < 0) {
                outData.clear();
                return 0;
            }
            tableReadFDs[tableName] = fd;
            tableFd = fd;
        } else {
            tableFd = fdIt->second;
        }
    }

    std::vector<char> pageData(pageSize);
    ssize_t bytesRead = ::pread(tableFd, pageData.data(), pageSize, static_cast<off_t>(offset));
    if (bytesRead < 0) {
        std::lock_guard<std::mutex> lock(engine_mutex);
        auto fdIt = tableReadFDs.find(tableName);
        if (fdIt != tableReadFDs.end() && fdIt->second >= 0) {
            ::close(fdIt->second);
            fdIt->second = -1;
        }
        outData.clear();
        return 0;
    }
    pageData.resize(static_cast<size_t>(bytesRead));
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
    {
        std::lock_guard<std::mutex> engineLock(engine_mutex);
        auto fdIt = tableWriteFDs.find(tableName);
        auto pendingIt = tablePendingSyncBytes.find(tableName);
        auto batchIt = tablePendingSyncBatches.find(tableName);
        auto lastSyncIt = tableLastSyncTimes.find(tableName);
        if (fdIt != tableWriteFDs.end() && pendingIt != tablePendingSyncBytes.end() &&
            fdIt->second >= 0 && pendingIt->second > 0) {
            if (syncFD(fdIt->second)) {
                pendingIt->second = 0;
                if (batchIt != tablePendingSyncBatches.end()) {
                    batchIt->second = 0;
                }
                if (lastSyncIt != tableLastSyncTimes.end()) {
                    lastSyncIt->second = std::chrono::steady_clock::now();
                }
            }
        }
    }

    {
        std::lock_guard<std::mutex> walLock(wal_mutex);
        if (walFD >= 0 && walPendingSyncBytes > 0) {
            if (syncFD(walFD)) {
                walPendingSyncBytes = 0;
                walPendingSyncBatches = 0;
                walLastSyncTime = std::chrono::steady_clock::now();
            }
        }
    }
}

// Primary-key lookups are lock-protected because inserts publish offsets
// concurrently with query execution.
long StorageEngine::getOffsetFromIndex(const std::string& tableName, const std::string& primaryKey) {
    std::lock_guard<std::mutex> lock(engine_mutex); 
    auto it = primaryIndexes.find(tableName);
    if (it != primaryIndexes.end()) {
        auto idxIt = it->second.find(primaryKey);
        if (idxIt != it->second.end()) return idxIt->second;
    }
    return -1; 
}

// Startup index warm-up scans only the primary-key column plus enough bytes to
// skip the rest of each typed row.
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
    std::vector<ParsedColumnType> parsedSchema;
    parsedSchema.reserve(schema.size());
    for (const auto& column : schema) {
        ParsedColumnType parsedType = parseColumnType(column.second);
        if (parsedType.kind == ColumnTypeKind::Unknown) {
            return;
        }
        parsedSchema.push_back(parsedType);
    }

    while (true) {
        long offset = file.tellg();
        std::time_t expiry;
        if (!file.read(reinterpret_cast<char*>(&expiry), sizeof(expiry))) break;

        for (size_t i = 0; i < schema.size(); ++i) {
            const ParsedColumnType& columnType = parsedSchema[i];
            if (i == 0) { // Primary Key is always the first column
                std::string pk;
                if (!readTypedValue(file, static_cast<int>(columnType.kind), columnType.varcharLimit, pk)) {
                    return;
                }
                {
                    std::lock_guard<std::mutex> engineLock(engine_mutex);
                    primaryIndexes[tableName][pk] = offset;
                }
            } else {
                if (!skipTypedValue(file, static_cast<int>(columnType.kind), columnType.varcharLimit)) {
                    return;
                }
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

// CREATE TABLE resets persistent files and clears any cached state tied to the
// table so future reads and writes start from a clean slate.
bool StorageEngine::createTable(const ParsedQuery& query) {
    std::lock_guard<std::mutex> tableLock(getTableLock(query.tableName));

    if (!validateSchemaDefinition(query.schema)) {
        return false;
    }

    int oldWriteFd = -1;
    int oldReadFd = -1;
    {
        std::lock_guard<std::mutex> engineLock(engine_mutex);
        schemaCache.erase(query.tableName);
        tableInsertMetadata.erase(query.tableName);
        primaryIndexes.erase(query.tableName);
        indexedTables.erase(query.tableName);

        auto writeFdIt = tableWriteFDs.find(query.tableName);
        if (writeFdIt != tableWriteFDs.end()) {
            oldWriteFd = writeFdIt->second;
            tableWriteFDs.erase(writeFdIt);
        }
        tablePendingSyncBytes.erase(query.tableName);
        tablePendingSyncBatches.erase(query.tableName);
        tableLastSyncTimes.erase(query.tableName);

        auto readFdIt = tableReadFDs.find(query.tableName);
        if (readFdIt != tableReadFDs.end()) {
            oldReadFd = readFdIt->second;
            tableReadFDs.erase(readFdIt);
        }
    }

    if (oldWriteFd >= 0) {
        ::close(oldWriteFd);
    }
    if (oldReadFd >= 0) {
        ::close(oldReadFd);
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

// WAL recovery replays any committed typed rows that were not yet reflected in
// the table file at the time of the previous shutdown/crash.
void StorageEngine::recoverFromWAL() {
    std::ifstream walFile(getWALPath(), std::ios::binary);
    if (!walFile.is_open()) {
        return;
    }

    walFile.seekg(0, std::ios::end);
    std::streamoff walSize = walFile.tellg();
    if (walSize <= 0) {
        walFile.close();
        return;
    }
    walFile.seekg(0, std::ios::beg);

    std::cout << "FlexQL: Checking WAL for pending transactions..." << std::endl;

    std::unordered_map<std::string, std::unique_ptr<std::ofstream>> recoveryStreams;
    std::unordered_map<std::string, long> recoveryOffsets;
    std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>> recoverySchemas;
    std::unordered_set<std::string> preparedTables;
    std::unordered_set<std::string> touchedTables;
    size_t recoveredRows = 0;

    auto prepareRecoveryTable = [&](const std::string& tableName) -> bool {
        if (preparedTables.find(tableName) != preparedTables.end()) {
            return true;
        }

        buildIndex(tableName);

        std::vector<std::pair<std::string, std::string>> schema;
        if (!getSchema(tableName, schema) || schema.empty()) {
            return false;
        }

        auto stream = std::make_unique<std::ofstream>(getTablePath(tableName), std::ios::app | std::ios::binary);
        if (!stream || !stream->is_open()) {
            return false;
        }

        struct stat stat_buf;
        long currentOffset = 0;
        if (stat(getTablePath(tableName).c_str(), &stat_buf) == 0) {
            currentOffset = static_cast<long>(stat_buf.st_size);
        }

        recoverySchemas[tableName] = std::move(schema);
        recoveryOffsets[tableName] = currentOffset;
        recoveryStreams[tableName] = std::move(stream);
        preparedTables.insert(tableName);
        return true;
    };

    auto applyRecoveredRow = [&](const std::string& tableName, std::time_t expiry, const std::vector<std::string>& rowValues) -> bool {
        if (rowValues.empty()) {
            return true;
        }
        if (!prepareRecoveryTable(tableName)) {
            return true;
        }

        auto schemaIt = recoverySchemas.find(tableName);
        if (schemaIt == recoverySchemas.end() || rowValues.size() != schemaIt->second.size()) {
            return true;
        }

        if (getOffsetFromIndex(tableName, rowValues[0]) != -1) {
            return true;
        }

        std::ofstream* dataFile = recoveryStreams[tableName].get();
        if (!dataFile || !dataFile->is_open()) {
            return true;
        }

        long rowOffset = recoveryOffsets[tableName];
        long currentOffset = rowOffset;
        std::string recoveredRowBuffer;
        recoveredRowBuffer.reserve(sizeof(expiry) + rowValues.size() * 16);
        appendBinary(recoveredRowBuffer, expiry);
        for (size_t i = 0; i < rowValues.size(); ++i) {
            ParsedColumnType columnType = parseColumnType(schemaIt->second[i].second);
            if (!appendTypedValue(recoveredRowBuffer, rowValues[i], static_cast<int>(columnType.kind), columnType.varcharLimit)) {
                return true;
            }
        }

        dataFile->write(recoveredRowBuffer.data(), static_cast<std::streamsize>(recoveredRowBuffer.size()));
        currentOffset += static_cast<long>(recoveredRowBuffer.size());

        {
            std::lock_guard<std::mutex> engineLock(engine_mutex);
            ParsedColumnType primaryType = parseColumnType(schemaIt->second[0].second);
            primaryIndexes[tableName][normalizeTypedValueForIndex(rowValues[0], static_cast<int>(primaryType.kind))] = rowOffset;
            tableInsertMetadata[tableName].hasKnownOffset = true;
            tableInsertMetadata[tableName].nextDataOffset = currentOffset;
        }

        recoveryOffsets[tableName] = currentOffset;
        touchedTables.insert(tableName);
        ++recoveredRows;
        return true;
    };

    while (true) {
        std::streampos recordStart = walFile.tellg();
        char magic[kBatchWalMagicSize];
        if (!walFile.read(magic, kBatchWalMagicSize)) {
            break;
        }

        if (std::memcmp(magic, kBatchWalMagic, kBatchWalMagicSize) == 0) {
            uint32_t tableNameLength = 0;
            uint32_t rowCount = 0;
            if (!walFile.read(reinterpret_cast<char*>(&tableNameLength), sizeof(tableNameLength))) {
                break;
            }

            std::string tableName(tableNameLength, '\0');
            if (!walFile.read(&tableName[0], tableNameLength) ||
                !walFile.read(reinterpret_cast<char*>(&rowCount), sizeof(rowCount))) {
                break;
            }

            if (!prepareRecoveryTable(tableName)) {
                break;
            }

            const auto& schema = recoverySchemas[tableName];
            std::vector<ParsedColumnType> parsedSchema;
            parsedSchema.reserve(schema.size());
            for (const auto& column : schema) {
                ParsedColumnType parsedType = parseColumnType(column.second);
                if (parsedType.kind == ColumnTypeKind::Unknown) {
                    break;
                }
                parsedSchema.push_back(parsedType);
            }
            if (parsedSchema.size() != schema.size()) {
                break;
            }

            bool completeBatch = true;
            for (uint32_t rowIdx = 0; rowIdx < rowCount; ++rowIdx) {
                std::time_t expiry = 0;
                if (!walFile.read(reinterpret_cast<char*>(&expiry), sizeof(expiry))) {
                    completeBatch = false;
                    break;
                }

                std::vector<std::string> rowValues;
                rowValues.reserve(parsedSchema.size());
                for (const auto& parsedType : parsedSchema) {
                    std::string value;
                    if (!readTypedValue(walFile, static_cast<int>(parsedType.kind), parsedType.varcharLimit, value)) {
                        completeBatch = false;
                        break;
                    }
                    rowValues.push_back(std::move(value));
                }
                if (!completeBatch) {
                    break;
                }

                applyRecoveredRow(tableName, expiry, rowValues);
            }

            if (!completeBatch) {
                break;
            }
            continue;
        }

        walFile.clear();
        walFile.seekg(recordStart);

        uint32_t tableNameLength = 0;
        if (!walFile.read(reinterpret_cast<char*>(&tableNameLength), sizeof(tableNameLength))) {
            break;
        }

        std::string tableName(tableNameLength, '\0');
        if (!walFile.read(&tableName[0], tableNameLength)) {
            break;
        }

        std::time_t expiry = 0;
        uint32_t valueCount = 0;
        if (!walFile.read(reinterpret_cast<char*>(&expiry), sizeof(expiry)) ||
            !walFile.read(reinterpret_cast<char*>(&valueCount), sizeof(valueCount))) {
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
        if (!completeRecord) {
            break;
        }

        applyRecoveredRow(tableName, expiry, rowValues);
    }

    for (auto& entry : recoveryStreams) {
        if (entry.second && entry.second->is_open()) {
            entry.second->flush();
            syncPathFD(getTablePath(entry.first));
            entry.second->close();
        }
    }

    std::ofstream truncateWal(getWALPath(), std::ios::binary | std::ios::trunc);
    truncateWal.close();

    for (const auto& tableName : touchedTables) {
        invalidateCachedPages(tableName);
    }

    if (recoveredRows > 0) {
        std::cout << "FlexQL: Recovered " << recoveredRows << " row(s) from WAL." << std::endl;
    }
}
