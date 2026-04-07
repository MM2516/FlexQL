#include "../../include/storage/storage.hpp"
#include <iostream>
#include <vector>
#include <chrono>
#include <algorithm>
#include <unordered_map> 
#include <sstream>
#include <iomanip>
#include <sys/stat.h> 

// Full-table scans pull data through a shared page cache to reduce repeated
// pread() calls on large datasets.
const size_t PAGE_SIZE = 64 * 1024; 
const size_t STORED_DATETIME_WIDTH = 19;

// Extern reference to the global storage engine instance defined in main.cpp
extern StorageEngine g_storageEngine;

// PageBuffer provides sequential row reads on top of the shared storage-layer
// page cache while still allowing rows to span page boundaries.
struct PageBuffer {
    std::string tableName;
    std::vector<char> data;
    size_t pos = 0;
    long nextOffset = 0;
    bool eof = false;

    void init(const std::string& table) {
        tableName = table;
        data.clear();
        pos = 0;
        nextOffset = 0;
        eof = false;
    }

    // Predictive Fill: Grabs a chunk from the shared page cache or disk
    void fill() {
        data.clear();
        size_t bytesRead = g_storageEngine.readCachedPage(tableName, nextOffset, PAGE_SIZE, data);
        pos = 0;
        nextOffset += static_cast<long>(bytesRead);
        eof = bytesRead == 0;
    }

    // Fast RAM Read: Satisfies read requests from the cached pages.
    bool read(char* dest, size_t size) {
        size_t copied = 0;
        while (copied < size) {
            if (pos >= data.size()) {
                fill();
                if (eof) return false;
            }

            size_t available = data.size() - pos;
            size_t chunk = std::min(size - copied, available);
            std::copy(data.begin() + pos, data.begin() + pos + chunk, dest + copied);
            pos += chunk;
            copied += chunk;
        }
        return true;
    }

    bool skip(size_t size) {
        size_t skipped = 0;
        while (skipped < size) {
            if (pos >= data.size()) {
                fill();
                if (eof) return false;
            }

            size_t available = data.size() - pos;
            size_t chunk = std::min(size - skipped, available);
            pos += chunk;
            skipped += chunk;
        }
        return true;
    }
};

// Helper to get file size in bytes
long getFileSize(const std::string& filename) {
    struct stat stat_buf;
    int rc = stat(filename.c_str(), &stat_buf);
    return rc == 0 ? stat_buf.st_size : -1;
}

bool evaluateCondition(const std::string& storedVal, const std::string& op, const std::string& queryVal, const std::string& type);

struct PreparedWhereCondition {
    bool hasWhere = false;
    bool isNumeric = false;
    std::string op;
    std::string queryValue;
    double numericQueryValue = 0.0;
};

static bool rowMatchesPreparedWhereByIndex(
    const std::vector<std::string>& rowValues,
    const std::vector<std::string>& columnTypes,
    bool hasWhere,
    size_t whereIndex,
    const PreparedWhereCondition& prepared,
    bool& matches
);

static bool evaluatePreparedNumeric(double storedNumeric, const PreparedWhereCondition& prepared, bool& matches) {
    if (prepared.op == "=")  { matches = storedNumeric == prepared.numericQueryValue; return true; }
    if (prepared.op == ">")  { matches = storedNumeric > prepared.numericQueryValue; return true; }
    if (prepared.op == "<")  { matches = storedNumeric < prepared.numericQueryValue; return true; }
    if (prepared.op == ">=") { matches = storedNumeric >= prepared.numericQueryValue; return true; }
    if (prepared.op == "<=") { matches = storedNumeric <= prepared.numericQueryValue; return true; }
    if (prepared.op == "!=") { matches = storedNumeric != prepared.numericQueryValue; return true; }
    matches = false;
    return true;
}

/**
 * Helper function to clean quotes and whitespace from strings.
 */
std::string cleanString(std::string s) {
    s.erase(std::remove(s.begin(), s.end(), '\''), s.end());
    return s;
}

static std::string formatDoubleCompact(double value) {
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

static std::string normalizeLookupValue(const std::string& value, const std::string& type) {
    std::string cleaned = cleanString(value);
    if (type == "INT") {
        try {
            return std::to_string(std::stoll(cleaned));
        } catch (...) {
            return cleaned;
        }
    }
    if (type == "DECIMAL") {
        try {
            return formatDoubleCompact(std::stod(cleaned));
        } catch (...) {
            return cleaned;
        }
    }
    return cleaned;
}

static std::string normalizeColumnName(const std::string& columnName) {
    size_t dotPos = columnName.find('.');
    if (dotPos == std::string::npos) {
        return columnName;
    }
    return columnName.substr(dotPos + 1);
}

static bool findColumnIndex(
    const std::vector<std::string>& columnNames,
    const std::string& requestedColumn,
    size_t& indexOut
) {
    std::string normalizedRequest = normalizeColumnName(requestedColumn);

    for (size_t i = 0; i < columnNames.size(); ++i) {
        if (columnNames[i] == requestedColumn || normalizeColumnName(columnNames[i]) == normalizedRequest) {
            indexOut = i;
            return true;
        }
    }

    return false;
}

static bool resolveProjectionIndices(
    const ParsedQuery& query,
    const std::vector<std::string>& columnNames,
    std::vector<size_t>& projectionIndices
) {
    projectionIndices.clear();
    if (query.columns.empty()) {
        projectionIndices.reserve(columnNames.size());
        for (size_t i = 0; i < columnNames.size(); ++i) {
            projectionIndices.push_back(i);
        }
        return true;
    }

    projectionIndices.reserve(query.columns.size());
    for (const auto& requestedCol : query.columns) {
        size_t columnIndex = 0;
        if (!findColumnIndex(columnNames, requestedCol, columnIndex)) {
            return false;
        }
        projectionIndices.push_back(columnIndex);
    }
    return true;
}

static bool resolveWhereIndex(
    const ParsedQuery& query,
    const std::vector<std::string>& columnNames,
    size_t& whereIndexOut,
    bool& hasWhere
) {
    hasWhere = !query.whereColumn.empty();
    if (!hasWhere) {
        whereIndexOut = 0;
        return true;
    }

    return findColumnIndex(columnNames, query.whereColumn, whereIndexOut);
}

static bool emitProjectedRowByIndex(
    const std::vector<std::string>& rowValues,
    const std::vector<std::string>& columnNames,
    const std::vector<size_t>& projectionIndices,
    int (*callback)(void*, int, char**, char**),
    void* arg
) {
    if (!callback) {
        return true;
    }

    std::vector<char*> filteredVals;
    std::vector<char*> filteredNames;
    filteredVals.reserve(projectionIndices.size());
    filteredNames.reserve(projectionIndices.size());

    for (size_t projectionIndex : projectionIndices) {
        filteredVals.push_back(const_cast<char*>(rowValues[projectionIndex].c_str()));
        filteredNames.push_back(const_cast<char*>(columnNames[projectionIndex].c_str()));
    }

    return callback(arg, (int)filteredVals.size(), filteredVals.data(), filteredNames.data()) != 1;
}

static bool rowMatchesWhereByIndex(
    const ParsedQuery& query,
    const std::vector<std::string>& rowValues,
    const std::vector<std::string>& columnTypes,
    bool hasWhere,
    size_t whereIndex,
    bool& matches
) {
    matches = true;
    if (!hasWhere) {
        return true;
    }

    matches = evaluateCondition(rowValues[whereIndex], query.whereOp, query.whereValue, columnTypes[whereIndex]);
    return true;
}

static PreparedWhereCondition buildPreparedWhereCondition(
    const ParsedQuery& query,
    const std::vector<std::string>& columnTypes,
    bool hasWhere,
    size_t whereIndex
) {
    PreparedWhereCondition prepared;
    prepared.hasWhere = hasWhere;
    if (!hasWhere) {
        return prepared;
    }

    prepared.op = query.whereOp;
    prepared.queryValue = cleanString(query.whereValue);
    const std::string& type = columnTypes[whereIndex];
    if (type == "DECIMAL" || type == "INT") {
        try {
            prepared.numericQueryValue = std::stod(prepared.queryValue);
            prepared.isNumeric = true;
        } catch (...) {
            prepared.isNumeric = false;
        }
    }

    return prepared;
}

static int compareTypedValues(const std::string& leftValue, const std::string& rightValue, const std::string& type) {
    std::string left = cleanString(leftValue);
    std::string right = cleanString(rightValue);

    if (type == "DECIMAL" || type == "INT") {
        try {
            double leftNumeric = std::stod(left);
            double rightNumeric = std::stod(right);
            if (leftNumeric < rightNumeric) return -1;
            if (leftNumeric > rightNumeric) return 1;
            return 0;
        } catch (...) {
        }
    }

    if (left < right) return -1;
    if (left > right) return 1;
    return 0;
}

static bool emitJoinedRow(
    const std::vector<std::string>& leftRow,
    const std::vector<std::string>& rightRow,
    const std::vector<std::string>& combinedTypes,
    const std::vector<std::string>& combinedNames,
    const std::vector<size_t>& projectionIndices,
    bool hasWhere,
    size_t whereIndex,
    const PreparedWhereCondition& preparedWhere,
    int (*callback)(void*, int, char**, char**),
    void* arg
) {
    std::vector<std::string> combinedVals;
    combinedVals.reserve(leftRow.size() + rightRow.size());
    combinedVals.insert(combinedVals.end(), leftRow.begin(), leftRow.end());
    combinedVals.insert(combinedVals.end(), rightRow.begin(), rightRow.end());

    bool matches = true;
    if (!rowMatchesPreparedWhereByIndex(combinedVals, combinedTypes, hasWhere, whereIndex, preparedWhere, matches)) {
        return false;
    }
    if (!matches) {
        return true;
    }

    return emitProjectedRowByIndex(combinedVals, combinedNames, projectionIndices, callback, arg);
}

static bool rowMatchesPreparedWhereByIndex(
    const std::vector<std::string>& rowValues,
    const std::vector<std::string>& columnTypes,
    bool hasWhere,
    size_t whereIndex,
    const PreparedWhereCondition& prepared,
    bool& matches
) {
    matches = true;
    if (!hasWhere) {
        return true;
    }

    std::string stored = cleanString(rowValues[whereIndex]);
    const std::string& type = columnTypes[whereIndex];
    if (prepared.isNumeric && (type == "DECIMAL" || type == "INT")) {
        try {
            double storedNumeric = std::stod(stored);
            double queryNumeric = prepared.numericQueryValue;
            if (prepared.op == "=")  { matches = storedNumeric == queryNumeric; return true; }
            if (prepared.op == ">")  { matches = storedNumeric > queryNumeric; return true; }
            if (prepared.op == "<")  { matches = storedNumeric < queryNumeric; return true; }
            if (prepared.op == ">=") { matches = storedNumeric >= queryNumeric; return true; }
            if (prepared.op == "<=") { matches = storedNumeric <= queryNumeric; return true; }
            if (prepared.op == "!=") { matches = storedNumeric != queryNumeric; return true; }
        } catch (...) {
        }
    }

    if (prepared.op == "=")  { matches = stored == prepared.queryValue; return true; }
    if (prepared.op == ">")  { matches = stored > prepared.queryValue; return true; }
    if (prepared.op == "<")  { matches = stored < prepared.queryValue; return true; }
    if (prepared.op == ">=") { matches = stored >= prepared.queryValue; return true; }
    if (prepared.op == "<=") { matches = stored <= prepared.queryValue; return true; }
    if (prepared.op == "!=") { matches = stored != prepared.queryValue; return true; }
    matches = false;
    return true;
}

static bool emitProjectedValues(
    const std::vector<std::string>& projectedValues,
    const std::vector<std::string>& projectedNames,
    int (*callback)(void*, int, char**, char**),
    void* arg
) {
    if (!callback) {
        return true;
    }

    std::vector<char*> filteredVals;
    std::vector<char*> filteredNames;
    filteredVals.reserve(projectedValues.size());
    filteredNames.reserve(projectedNames.size());

    for (size_t i = 0; i < projectedValues.size(); ++i) {
        filteredVals.push_back(const_cast<char*>(projectedValues[i].c_str()));
        filteredNames.push_back(const_cast<char*>(projectedNames[i].c_str()));
    }

    return callback(arg, (int)filteredVals.size(), filteredVals.data(), filteredNames.data()) != 1;
}

// Helper to load schema into a vector using the storage-layer cache
std::vector<std::pair<std::string, std::string>> loadSchema(const std::string& tableName) {
    std::vector<std::pair<std::string, std::string>> schema;
    if (!g_storageEngine.getSchema(tableName, schema)) {
        return {};
    }
    return schema;
}

static bool readTypedValueBuffered(PageBuffer& buffer, const std::string& type, std::string& outValue) {
    if (type == "INT") {
        int64_t numericValue = 0;
        if (!buffer.read(reinterpret_cast<char*>(&numericValue), sizeof(numericValue))) return false;
        outValue = std::to_string(numericValue);
        return true;
    }
    if (type == "DECIMAL") {
        double numericValue = 0.0;
        if (!buffer.read(reinterpret_cast<char*>(&numericValue), sizeof(numericValue))) return false;
        outValue = formatDoubleCompact(numericValue);
        return true;
    }
    if (type == "DATETIME") {
        uint8_t textLength = 0;
        if (!buffer.read(reinterpret_cast<char*>(&textLength), sizeof(textLength))) return false;
        char stored[STORED_DATETIME_WIDTH] = {};
        if (!buffer.read(stored, STORED_DATETIME_WIDTH)) return false;
        outValue.assign(stored, stored + std::min<size_t>(textLength, STORED_DATETIME_WIDTH));
        return true;
    }

    uint32_t len = 0;
    if (!buffer.read(reinterpret_cast<char*>(&len), sizeof(len))) return false;
    outValue.assign(len, '\0');
    if (len > 0 && !buffer.read(&outValue[0], len)) return false;
    return true;
}

static bool skipTypedValueBuffered(PageBuffer& buffer, const std::string& type) {
    if (type == "INT") {
        return buffer.skip(sizeof(int64_t));
    }
    if (type == "DECIMAL") {
        return buffer.skip(sizeof(double));
    }
    if (type == "DATETIME") {
        return buffer.skip(sizeof(uint8_t) + STORED_DATETIME_WIDTH);
    }

    uint32_t len = 0;
    if (!buffer.read(reinterpret_cast<char*>(&len), sizeof(len))) return false;
    return buffer.skip(len);
}

static bool readTypedValueFile(std::ifstream& file, const std::string& type, std::string& outValue) {
    if (type == "INT") {
        int64_t numericValue = 0;
        if (!file.read(reinterpret_cast<char*>(&numericValue), sizeof(numericValue))) return false;
        outValue = std::to_string(numericValue);
        return true;
    }
    if (type == "DECIMAL") {
        double numericValue = 0.0;
        if (!file.read(reinterpret_cast<char*>(&numericValue), sizeof(numericValue))) return false;
        outValue = formatDoubleCompact(numericValue);
        return true;
    }
    if (type == "DATETIME") {
        uint8_t textLength = 0;
        if (!file.read(reinterpret_cast<char*>(&textLength), sizeof(textLength))) return false;
        char stored[STORED_DATETIME_WIDTH] = {};
        if (!file.read(stored, STORED_DATETIME_WIDTH)) return false;
        outValue.assign(stored, stored + std::min<size_t>(textLength, STORED_DATETIME_WIDTH));
        return true;
    }

    uint32_t len = 0;
    if (!file.read(reinterpret_cast<char*>(&len), sizeof(len))) return false;
    outValue.assign(len, '\0');
    if (len > 0) file.read(&outValue[0], len);
    return static_cast<bool>(file);
}

// Full-scan SELECT only materializes projected columns. Numeric WHERE filters
// are evaluated directly from typed bytes so scans do less string work.
static bool readProjectedRowBuffered(
    PageBuffer& buffer,
    const std::vector<std::string>& columnTypes,
    const std::vector<int>& projectionSlots,
    bool hasWhere,
    size_t whereIndex,
    const PreparedWhereCondition& preparedWhere,
    std::vector<std::string>& projectedValues,
    bool& matches,
    std::time_t& expiry
) {
    if (!buffer.read(reinterpret_cast<char*>(&expiry), sizeof(expiry))) return false;

    matches = true;
    for (size_t columnIndex = 0; columnIndex < columnTypes.size(); ++columnIndex) {
        const std::string& type = columnTypes[columnIndex];
        const int projectionSlot = projectionSlots[columnIndex];
        const bool isWhereColumn = hasWhere && columnIndex == whereIndex;

        if (isWhereColumn && preparedWhere.isNumeric && (type == "INT" || type == "DECIMAL")) {
            if (type == "INT") {
                int64_t numericValue = 0;
                if (!buffer.read(reinterpret_cast<char*>(&numericValue), sizeof(numericValue))) return false;
                if (!evaluatePreparedNumeric(static_cast<double>(numericValue), preparedWhere, matches)) return false;
                if (projectionSlot >= 0) {
                    projectedValues[projectionSlot] = std::to_string(numericValue);
                }
            } else {
                double numericValue = 0.0;
                if (!buffer.read(reinterpret_cast<char*>(&numericValue), sizeof(numericValue))) return false;
                if (!evaluatePreparedNumeric(numericValue, preparedWhere, matches)) return false;
                if (projectionSlot >= 0) {
                    projectedValues[projectionSlot] = formatDoubleCompact(numericValue);
                }
            }

            if (!matches) {
                for (size_t remaining = columnIndex + 1; remaining < columnTypes.size(); ++remaining) {
                    if (!skipTypedValueBuffered(buffer, columnTypes[remaining])) return false;
                }
                return true;
            }
            continue;
        }

        if (!isWhereColumn && projectionSlot < 0) {
            if (!skipTypedValueBuffered(buffer, type)) return false;
            continue;
        }

        std::string decodedValue;
        if (!readTypedValueBuffered(buffer, type, decodedValue)) return false;

        if (isWhereColumn) {
            if (!rowMatchesPreparedWhereByIndex(
                    std::vector<std::string>{decodedValue},
                    std::vector<std::string>{type},
                    true,
                    0,
                    preparedWhere,
                    matches)) {
                return false;
            }
            if (!matches) {
                for (size_t remaining = columnIndex + 1; remaining < columnTypes.size(); ++remaining) {
                    if (!skipTypedValueBuffered(buffer, columnTypes[remaining])) return false;
                }
                return true;
            }
        }

        if (projectionSlot >= 0) {
            projectedValues[projectionSlot] = std::move(decodedValue);
        }
    }

    return true;
}

// Unbuffered readRow (fallback for Index Seeks where predictive caching isn't needed)
bool readRow(std::ifstream& file, const std::vector<std::string>& columnTypes, std::vector<std::string>& row, std::time_t& expiry) {
    if (!file.read(reinterpret_cast<char*>(&expiry), sizeof(expiry))) return false;
    row.clear();
    if (row.capacity() < columnTypes.size()) {
        row.reserve(columnTypes.size());
    }
    for (size_t i = 0; i < columnTypes.size(); ++i) {
        std::string val;
        if (!readTypedValueFile(file, columnTypes[i], val)) return false;
        row.push_back(val);
    }
    return true;
}

// Helper to evaluate conditions based on type
bool evaluateCondition(const std::string& storedVal, const std::string& op, const std::string& queryVal, const std::string& type) {
    std::string s = cleanString(storedVal);
    std::string q = cleanString(queryVal);
    
    if (type == "DECIMAL" || type == "INT") {
        try {
            double ds = std::stod(s);
            double dq = std::stod(q);
            if (op == "=")  return ds == dq;
            if (op == ">")  return ds > dq;
            if (op == "<")  return ds < dq;
            if (op == ">=") return ds >= dq;
            if (op == "<=") return ds <= dq;
            if (op == "!=") return ds != dq;
        } catch (...) { return s == q; }
    } else {
        if (op == "=")  return s == q;
        if (op == ">")  return s > q;
        if (op == "<")  return s < q;
        if (op == ">=") return s >= q;
        if (op == "<=") return s <= q;
        if (op == "!=") return s != q;
    }
    return false;
}

bool executeSelect(const ParsedQuery& query, int (*callback)(void*, int, char**, char**), void* arg) {
    g_storageEngine.flushTableDataStream(query.tableName);
    if (query.isJoin) {
        g_storageEngine.flushTableDataStream(query.joinTable);
    }

    auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    auto schema = loadSchema(query.tableName);
    if (schema.empty()) return false;

    std::vector<std::string> baseColumnNames;
    std::vector<std::string> baseColumnTypes;
    baseColumnNames.reserve(schema.size());
    baseColumnTypes.reserve(schema.size());
    for (const auto& col : schema) {
        baseColumnNames.push_back(col.first);
        baseColumnTypes.push_back(col.second);
    }
    std::vector<size_t> baseProjectionIndices;
    size_t baseWhereIndex = 0;
    bool baseHasWhere = false;
    if (!query.isJoin) {
        if (!resolveProjectionIndices(query, baseColumnNames, baseProjectionIndices) ||
            !resolveWhereIndex(query, baseColumnNames, baseWhereIndex, baseHasWhere)) {
            return false;
        }
    }
    PreparedWhereCondition basePreparedWhere =
        buildPreparedWhereCondition(query, baseColumnTypes, baseHasWhere, baseWhereIndex);

    // --- JOIN LOGIC (Includes Optimized Hash/Sort-Merge) ---
    if (query.isJoin) {
        if (query.joinOp == "=") {
            // HASH JOIN Implementation
            std::string pathL = "data/tables/" + query.tableName + ".data";
            std::string pathR = "data/tables/" + query.joinTable + ".data";
            bool swapped = (getFileSize(pathL) > getFileSize(pathR));
            
            std::string buildTabName  = swapped ? query.joinTable : query.tableName;
            std::string probeTabName  = swapped ? query.tableName : query.joinTable;
            std::string buildColName  = swapped ? query.joinOnRight : query.joinOnLeft;
            std::string probeColName  = swapped ? query.joinOnLeft : query.joinOnRight;

            auto schemaBuild = loadSchema(buildTabName);
            auto schemaProbe = loadSchema(probeTabName);
            if (schemaBuild.empty() || schemaProbe.empty()) return false;

            int idxBuild = -1, idxProbe = -1;
            for(int i=0; i < (int)schemaBuild.size(); ++i) if(schemaBuild[i].first == buildColName) idxBuild = i;
            for(int i=0; i < (int)schemaProbe.size(); ++i) if(schemaProbe[i].first == probeColName) idxProbe = i;
            if (idxBuild == -1 || idxProbe == -1) return false;

            std::unordered_multimap<std::string, std::vector<std::string>> hashTable;
            std::ifstream fileBuild("data/tables/" + buildTabName + ".data", std::ios::binary);
            std::vector<std::string> rowBuild;
            std::time_t expiryBuild;

            std::vector<std::string> buildColumnTypes;
            buildColumnTypes.reserve(schemaBuild.size());
            for (const auto& col : schemaBuild) buildColumnTypes.push_back(col.second);

            while (readRow(fileBuild, buildColumnTypes, rowBuild, expiryBuild)) {
                if (expiryBuild < now) continue;
                hashTable.insert({cleanString(rowBuild[idxBuild]), rowBuild});
            }
            fileBuild.close();

            std::ifstream fileProbe("data/tables/" + probeTabName + ".data", std::ios::binary);
            std::vector<std::string> rowProbe;
            std::time_t expiryProbe;
            const auto& sLeft  = swapped ? schemaProbe : schemaBuild;
            const auto& sRight = swapped ? schemaBuild : schemaProbe;
            const std::string& nameLeft  = swapped ? probeTabName : buildTabName;
            const std::string& nameRight = swapped ? buildTabName : probeTabName;
            std::vector<std::string> combinedTypes;
            std::vector<std::string> combinedNames;
            combinedTypes.reserve(sLeft.size() + sRight.size());
            combinedNames.reserve(sLeft.size() + sRight.size());
            for (const auto& col : sLeft) {
                combinedNames.push_back(nameLeft + "." + col.first);
                combinedTypes.push_back(col.second);
            }
            for (const auto& col : sRight) {
                combinedNames.push_back(nameRight + "." + col.first);
                combinedTypes.push_back(col.second);
            }
            std::vector<size_t> combinedProjectionIndices;
            size_t combinedWhereIndex = 0;
            bool combinedHasWhere = false;
            if (!resolveProjectionIndices(query, combinedNames, combinedProjectionIndices) ||
                !resolveWhereIndex(query, combinedNames, combinedWhereIndex, combinedHasWhere)) {
                fileProbe.close();
                return false;
            }

            std::vector<std::string> probeColumnTypes;
            probeColumnTypes.reserve(schemaProbe.size());
            for (const auto& col : schemaProbe) probeColumnTypes.push_back(col.second);

            while (readRow(fileProbe, probeColumnTypes, rowProbe, expiryProbe)) {
                if (expiryProbe < now) continue;
                auto range = hashTable.equal_range(cleanString(rowProbe[idxProbe]));
                for (auto it = range.first; it != range.second; ++it) {
                    const auto& matchedRowBuild = it->second;
                    const std::vector<std::string>& rowLeft  = swapped ? rowProbe : matchedRowBuild;
                    const std::vector<std::string>& rowRight = swapped ? matchedRowBuild : rowProbe;
                    std::vector<std::string> combinedVals;
                    combinedVals.reserve(rowLeft.size() + rowRight.size());

                    for(size_t i=0; i < rowLeft.size(); ++i) {
                        combinedVals.push_back(rowLeft[i]);
                    }
                    for(size_t i=0; i < rowRight.size(); ++i) {
                        combinedVals.push_back(rowRight[i]);
                    }

                    bool matches = true;
                    if (!rowMatchesWhereByIndex(query, combinedVals, combinedTypes, combinedHasWhere, combinedWhereIndex, matches)) {
                        fileProbe.close();
                        return false;
                    }
                    if (!matches) {
                        continue;
                    }

                    if (!emitProjectedRowByIndex(combinedVals, combinedNames, combinedProjectionIndices, callback, arg)) {
                        fileProbe.close();
                        return false;
                    }
                }
            }
            fileProbe.close(); return true;
        } else {
            // SORT-MERGE JOIN for Inequality Conditions
            auto sL = loadSchema(query.tableName);
            auto sR = loadSchema(query.joinTable);
            if (sL.empty() || sR.empty()) return false;

            int idxL = -1, idxR = -1;
            for(int i=0; i<(int)sL.size(); ++i) if(sL[i].first == query.joinOnLeft) idxL = i;
            for(int i=0; i<(int)sR.size(); ++i) if(sR[i].first == query.joinOnRight) idxR = i;
            if (idxL == -1 || idxR == -1) return false;

            std::vector<std::vector<std::string>> tL, tR;
            std::vector<std::string> row; std::time_t exp;
            
            std::ifstream fL("data/tables/" + query.tableName + ".data", std::ios::binary);
            std::vector<std::string> leftColumnTypes;
            leftColumnTypes.reserve(sL.size());
            for (const auto& col : sL) leftColumnTypes.push_back(col.second);
            while(readRow(fL, leftColumnTypes, row, exp)) if(exp >= now) tL.push_back(row);
            fL.close();

            std::ifstream fR("data/tables/" + query.joinTable + ".data", std::ios::binary);
            std::vector<std::string> rightColumnTypes;
            rightColumnTypes.reserve(sR.size());
            for (const auto& col : sR) rightColumnTypes.push_back(col.second);
            while(readRow(fR, rightColumnTypes, row, exp)) if(exp >= now) tR.push_back(row);
            fR.close();

            const std::string& joinType = sL[idxL].second;
            std::sort(tL.begin(), tL.end(), [&](const auto& a, const auto& b) {
                return compareTypedValues(a[idxL], b[idxL], joinType) < 0;
            });
            std::sort(tR.begin(), tR.end(), [&](const auto& a, const auto& b) {
                return compareTypedValues(a[idxR], b[idxR], joinType) < 0;
            });
            std::vector<std::string> cTypes;
            std::vector<std::string> cNames;
            cTypes.reserve(sL.size() + sR.size());
            cNames.reserve(sL.size() + sR.size());
            for (const auto& col : sL) cTypes.push_back(col.second);
            for (const auto& col : sL) cNames.push_back(query.tableName + "." + col.first);
            for (const auto& col : sR) cTypes.push_back(col.second);
            for (const auto& col : sR) cNames.push_back(query.joinTable + "." + col.first);
            std::vector<size_t> joinProjectionIndices;
            size_t joinWhereIndex = 0;
            bool joinHasWhere = false;
            if (!resolveProjectionIndices(query, cNames, joinProjectionIndices) ||
                !resolveWhereIndex(query, cNames, joinWhereIndex, joinHasWhere)) {
                return false;
            }
            PreparedWhereCondition joinPreparedWhere =
                buildPreparedWhereCondition(query, cTypes, joinHasWhere, joinWhereIndex);

            if (query.joinOp == "<" || query.joinOp == "<=") {
                size_t firstGreaterOrEqual = 0;
                for (const auto& rL : tL) {
                    while (firstGreaterOrEqual < tR.size()) {
                        int cmp = compareTypedValues(tR[firstGreaterOrEqual][idxR], rL[idxL], joinType);
                        bool shouldAdvance = (query.joinOp == "<") ? (cmp <= 0) : (cmp < 0);
                        if (!shouldAdvance) {
                            break;
                        }
                        ++firstGreaterOrEqual;
                    }

                    for (size_t rightIndex = firstGreaterOrEqual; rightIndex < tR.size(); ++rightIndex) {
                        if (!emitJoinedRow(rL, tR[rightIndex], cTypes, cNames, joinProjectionIndices,
                                           joinHasWhere, joinWhereIndex, joinPreparedWhere, callback, arg)) {
                            return false;
                        }
                    }
                }
                return true;
            }

            if (query.joinOp == ">" || query.joinOp == ">=") {
                size_t matchingPrefix = 0;
                for (const auto& rL : tL) {
                    while (matchingPrefix < tR.size()) {
                        int cmp = compareTypedValues(tR[matchingPrefix][idxR], rL[idxL], joinType);
                        bool shouldAdvance = (query.joinOp == ">") ? (cmp < 0) : (cmp <= 0);
                        if (!shouldAdvance) {
                            break;
                        }
                        ++matchingPrefix;
                    }

                    for (size_t rightIndex = 0; rightIndex < matchingPrefix; ++rightIndex) {
                        if (!emitJoinedRow(rL, tR[rightIndex], cTypes, cNames, joinProjectionIndices,
                                           joinHasWhere, joinWhereIndex, joinPreparedWhere, callback, arg)) {
                            return false;
                        }
                    }
                }
                return true;
            }

            for (const auto& rL : tL) {
                for (const auto& rR : tR) {
                    if (compareTypedValues(rL[idxL], rR[idxR], joinType) == 0) {
                        continue;
                    }
                    if (!emitJoinedRow(rL, rR, cTypes, cNames, joinProjectionIndices,
                                       joinHasWhere, joinWhereIndex, joinPreparedWhere, callback, arg)) {
                        return false;
                    }
                }
            }
            return true;
        }
    }

    // Primary Index Lookup (O(1))
    if (!query.whereColumn.empty() && normalizeColumnName(query.whereColumn) == schema[0].first && query.whereOp == "=") {
        long offset = g_storageEngine.getOffsetFromIndex(query.tableName, normalizeLookupValue(query.whereValue, baseColumnTypes[0]));
        if (offset != -1) {
            std::ifstream dataFile("data/tables/" + query.tableName + ".data", std::ios::binary);
            if (!dataFile.is_open()) return false;
            dataFile.seekg(offset);
            std::vector<std::string> rowValues;
            std::time_t expiry;
            if (readRow(dataFile, baseColumnTypes, rowValues, expiry)) {
                if (expiry >= now) {
                    bool matches = true;
                    if (!rowMatchesPreparedWhereByIndex(rowValues, baseColumnTypes, baseHasWhere, baseWhereIndex, basePreparedWhere, matches)) {
                        return false;
                    }
                    if (!matches) {
                        return true;
                    }

                    return emitProjectedRowByIndex(rowValues, baseColumnNames, baseProjectionIndices, callback, arg);
                }
            }
            return true; 
        }
        return true; 
    }

    // Shared LRU cached full scan
    std::vector<int> projectionSlots(baseColumnTypes.size(), -1);
    std::vector<std::string> projectedNames;
    projectedNames.reserve(baseProjectionIndices.size());
    for (size_t i = 0; i < baseProjectionIndices.size(); ++i) {
        projectionSlots[baseProjectionIndices[i]] = static_cast<int>(i);
        projectedNames.push_back(baseColumnNames[baseProjectionIndices[i]]);
    }

    PageBuffer buffer;
    buffer.init(query.tableName);
    buffer.fill();
    std::vector<std::string> projectedValues(baseProjectionIndices.size());

    while (true) {
        std::time_t expiry;
        bool matches = true;
        for (std::string& value : projectedValues) {
            value.clear();
        }

        if (!readProjectedRowBuffered(
                buffer,
                baseColumnTypes,
                projectionSlots,
                baseHasWhere,
                baseWhereIndex,
                basePreparedWhere,
                projectedValues,
                matches,
                expiry)) break;

        if (expiry < now) continue;

        if (matches && callback) {
            if (!emitProjectedValues(projectedValues, projectedNames, callback, arg)) {
                return false;
            }
        }
    }
    return true;
}
