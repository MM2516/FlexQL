#include "../../include/storage/storage.hpp"
#include <iostream>
#include <vector>
#include <chrono>
#include <algorithm>
#include <unordered_map> 
#include <sys/stat.h> 

// Leaderboard Config: 64KB/256KB/1MB Page Size for Predictive Caching
const size_t PAGE_SIZE = 64 * 1024; 

// Extern reference to the global storage engine instance defined in main.cpp
extern StorageEngine g_storageEngine;

// Structure to handle Predictive Page Caching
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
};

// Helper to get file size in bytes
long getFileSize(const std::string& filename) {
    struct stat stat_buf;
    int rc = stat(filename.c_str(), &stat_buf);
    return rc == 0 ? stat_buf.st_size : -1;
}

bool evaluateCondition(const std::string& storedVal, const std::string& op, const std::string& queryVal, const std::string& type);

/**
 * Helper function to clean quotes and whitespace from strings.
 */
std::string cleanString(std::string s) {
    s.erase(std::remove(s.begin(), s.end(), '\''), s.end());
    return s;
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

static bool emitProjectedRow(
    const ParsedQuery& query,
    const std::vector<std::string>& rowValues,
    const std::vector<std::string>& columnNames,
    int (*callback)(void*, int, char**, char**),
    void* arg
) {
    if (!callback) {
        return true;
    }

    std::vector<char*> filteredVals;
    std::vector<char*> filteredNames;

    if (query.columns.empty()) {
        for (size_t i = 0; i < rowValues.size(); ++i) {
            filteredVals.push_back(const_cast<char*>(rowValues[i].c_str()));
            filteredNames.push_back(const_cast<char*>(columnNames[i].c_str()));
        }
    } else {
        for (const auto& requestedCol : query.columns) {
            size_t columnIndex = 0;
            if (!findColumnIndex(columnNames, requestedCol, columnIndex)) {
                return false;
            }
            filteredVals.push_back(const_cast<char*>(rowValues[columnIndex].c_str()));
            filteredNames.push_back(const_cast<char*>(columnNames[columnIndex].c_str()));
        }
    }

    return callback(arg, (int)filteredVals.size(), filteredVals.data(), filteredNames.data()) != 1;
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

static bool rowMatchesWhere(
    const ParsedQuery& query,
    const std::vector<std::string>& rowValues,
    const std::vector<std::string>& columnNames,
    const std::vector<std::string>& columnTypes,
    bool& matches
) {
    matches = true;
    if (query.whereColumn.empty()) {
        return true;
    }

    size_t whereIndex = 0;
    if (!findColumnIndex(columnNames, query.whereColumn, whereIndex)) {
        return false;
    }

    matches = evaluateCondition(rowValues[whereIndex], query.whereOp, query.whereValue, columnTypes[whereIndex]);
    return true;
}

// Helper to load schema into a vector using the storage-layer cache
std::vector<std::pair<std::string, std::string>> loadSchema(const std::string& tableName) {
    std::vector<std::pair<std::string, std::string>> schema;
    if (!g_storageEngine.getSchema(tableName, schema)) {
        return {};
    }
    return schema;
}

// Helper to read a single row using the shared cached PageBuffer
bool readRowBuffered(PageBuffer& buffer, size_t colCount, std::vector<std::string>& row, std::time_t& expiry) {
    if (!buffer.read(reinterpret_cast<char*>(&expiry), sizeof(expiry))) return false;
    row.clear();
    if (row.capacity() < colCount) {
        row.reserve(colCount);
    }
    for (size_t i = 0; i < colCount; ++i) {
        uint32_t len;
        if (!buffer.read(reinterpret_cast<char*>(&len), sizeof(len))) return false;
        std::string val(len, ' ');
        if (len > 0 && !buffer.read(&val[0], len)) return false;
        row.push_back(val);
    }
    return true;
}

// Unbuffered readRow (fallback for Index Seeks where predictive caching isn't needed)
bool readRow(std::ifstream& file, size_t colCount, std::vector<std::string>& row, std::time_t& expiry) {
    if (!file.read(reinterpret_cast<char*>(&expiry), sizeof(expiry))) return false;
    row.clear();
    if (row.capacity() < colCount) {
        row.reserve(colCount);
    }
    for (size_t i = 0; i < colCount; ++i) {
        uint32_t len;
        if (!file.read(reinterpret_cast<char*>(&len), sizeof(len))) return false;
        std::string val(len, ' ');
        if (len > 0) file.read(&val[0], len);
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

            while (readRow(fileBuild, schemaBuild.size(), rowBuild, expiryBuild)) {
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

            while (readRow(fileProbe, schemaProbe.size(), rowProbe, expiryProbe)) {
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
            while(readRow(fL, sL.size(), row, exp)) if(exp >= now) tL.push_back(row);
            fL.close();

            std::ifstream fR("data/tables/" + query.joinTable + ".data", std::ios::binary);
            while(readRow(fR, sR.size(), row, exp)) if(exp >= now) tR.push_back(row);
            fR.close();

            auto comparator = [&](const std::vector<std::string>& a, const std::vector<std::string>& b, int idx, const std::string& type) {
                if (type == "DECIMAL" || type == "INT") {
                    try { return std::stod(cleanString(a[idx])) < std::stod(cleanString(b[idx])); }
                    catch (...) { return cleanString(a[idx]) < cleanString(b[idx]); }
                }
                return cleanString(a[idx]) < cleanString(b[idx]);
            };

            std::sort(tL.begin(), tL.end(), [&](auto& a, auto& b){ return comparator(a, b, idxL, sL[idxL].second); });
            std::sort(tR.begin(), tR.end(), [&](auto& a, auto& b){ return comparator(a, b, idxR, sR[idxR].second); });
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

            for (const auto& rL : tL) {
                for (const auto& rR : tR) {
                    if (evaluateCondition(rL[idxL], query.joinOp, rR[idxR], sL[idxL].second)) {
                        std::vector<std::string> cVals;
                        cVals.reserve(rL.size() + rR.size());
                        for(size_t i=0; i<rL.size(); ++i) { cVals.push_back(rL[i]); }
                        for(size_t i=0; i<rR.size(); ++i) { cVals.push_back(rR[i]); }

                        bool matches = true;
                        if (!rowMatchesWhereByIndex(query, cVals, cTypes, joinHasWhere, joinWhereIndex, matches)) {
                            return false;
                        }
                        if (!matches) {
                            continue;
                        }

                        if (!emitProjectedRowByIndex(cVals, cNames, joinProjectionIndices, callback, arg)) return false;
                    } else if (query.joinOp == "<" || query.joinOp == "<=") {
                        if (!comparator(rL, rR, idxR, sR[idxR].second)) break;
                    }
                }
            }
            return true;
        }
    }

    // --- STANDARD SELECT ---
    std::ifstream dataFile("data/tables/" + query.tableName + ".data", std::ios::binary);
    if (!dataFile.is_open()) return false;

    // LEADERBOARD OPTIMIZATION 1: Primary Index Lookup (O(1))
    if (!query.whereColumn.empty() && normalizeColumnName(query.whereColumn) == schema[0].first && query.whereOp == "=") {
        long offset = g_storageEngine.getOffsetFromIndex(query.tableName, cleanString(query.whereValue));
        if (offset != -1) {
            dataFile.seekg(offset);
            std::vector<std::string> rowValues;
            std::time_t expiry;
            if (readRow(dataFile, schema.size(), rowValues, expiry)) {
                if (expiry >= now) {
                    bool matches = true;
                    if (!rowMatchesWhereByIndex(query, rowValues, baseColumnTypes, baseHasWhere, baseWhereIndex, matches)) {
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

    // LEADERBOARD OPTIMIZATION 2: Shared LRU cached full scan
    PageBuffer buffer;
    buffer.init(query.tableName);
    buffer.fill();

    while (true) {
        std::time_t expiry;
        std::vector<std::string> rowValues;
        
        // Use buffered reader for high-speed sequential scanning
        if (!readRowBuffered(buffer, schema.size(), rowValues, expiry)) break;

        if (expiry < now) continue;

        bool matches = true;
        if (!rowMatchesWhereByIndex(query, rowValues, baseColumnTypes, baseHasWhere, baseWhereIndex, matches)) {
            return false;
        }

        if (matches && callback) {
            if (!emitProjectedRowByIndex(rowValues, baseColumnNames, baseProjectionIndices, callback, arg)) {
                return false;
            }
        }
    }
    return true;
}
