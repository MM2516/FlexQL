#include "../../include/parser/parser.hpp"
#include <regex>
#include <algorithm>
#include <iostream>
#include <sstream>
#include <cctype>

// Helper to trim whitespace
std::string trim(std::string s) {
    size_t first = s.find_first_not_of(" \t\n\r");
    if (std::string::npos == first) return s;
    size_t last = s.find_last_not_of(" \t\n\r");
    return s.substr(first, (last - first + 1));
}

static bool startsWithIgnoreCase(const std::string& text, const std::string& prefix) {
    if (text.size() < prefix.size()) {
        return false;
    }

    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(text[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

static std::vector<std::string> splitInsertRowValues(const std::string& rowText) {
    std::vector<std::string> values;
    std::string current;
    bool inQuotes = false;

    for (size_t i = 0; i < rowText.size(); ++i) {
        char ch = rowText[i];
        if (ch == '\'') {
            inQuotes = !inQuotes;
            continue;
        }

        if (ch == ',' && !inQuotes) {
            values.push_back(trim(current));
            current.clear();
            continue;
        }

        current += ch;
    }

    if (!current.empty() || !rowText.empty()) {
        values.push_back(trim(current));
    }

    return values;
}

static bool findKeywordIgnoreCase(
    const std::string& text,
    const std::string& keyword,
    size_t startPos,
    size_t& foundPos
) {
    if (keyword.empty() || startPos >= text.size()) {
        return false;
    }

    for (size_t i = startPos; i + keyword.size() <= text.size(); ++i) {
        size_t j = 0;
        for (; j < keyword.size(); ++j) {
            if (std::tolower(static_cast<unsigned char>(text[i + j])) !=
                std::tolower(static_cast<unsigned char>(keyword[j]))) {
                break;
            }
        }
        if (j == keyword.size()) {
            foundPos = i;
            return true;
        }
    }

    return false;
}

static bool parseInsertBatchValues(const std::string& text, ParsedQuery& pq) {
    size_t pos = 0;
    std::vector<std::string> currentRow;
    std::string currentValue;
    bool inQuotes = false;
    bool rowOpen = false;

    while (pos < text.size()) {
        char ch = text[pos++];

        if (inQuotes) {
            if (ch == '\'') {
                inQuotes = false;
            } else {
                currentValue += ch;
            }
            continue;
        }

        if (ch == '\'') {
            inQuotes = true;
            continue;
        }

        if (!rowOpen) {
            if (std::isspace(static_cast<unsigned char>(ch)) || ch == ',') {
                continue;
            }
            if (ch != '(') {
                return false;
            }
            rowOpen = true;
            currentRow.clear();
            currentValue.clear();
            continue;
        }

        if (ch == ',') {
            currentRow.push_back(trim(currentValue));
            currentValue.clear();
            continue;
        }

        if (ch == ')') {
            currentRow.push_back(trim(currentValue));
            currentValue.clear();
            pq.batchValues.push_back(currentRow);
            rowOpen = false;
            continue;
        }

        currentValue += ch;
    }

    return !inQuotes && !rowOpen;
}

ParsedQuery SQLParser::parse(std::string sql) {
    ParsedQuery pq;
    sql = trim(sql);
    if (!sql.empty() && sql.back() == ';') sql.pop_back();

    std::smatch match;

    // 1. Parse CREATE TABLE - Order Preserving Fix
    std::regex create_expr(R"(CREATE\s+TABLE\s+(\w+)\s*\((.*)\))", std::regex::icase);
    if (std::regex_search(sql, match, create_expr)) {
        pq.type = CommandType::CREATE;
        pq.tableName = match[1];
        std::string cols_raw = match[2];
        
        std::stringstream ss(cols_raw);
        std::string segment;
        while (std::getline(ss, segment, ',')) {
            std::stringstream line(segment);
            std::string colName, colType;
            if (line >> colName >> colType) {
                pq.schema.push_back({trim(colName), trim(colType)});
            }
        }
        return pq;
    }

    // 2. Updated Parse INSERT INTO - Supporting Batch Values for Benchmark
    // Captures: INSERT INTO table VALUES (row1), (row2), ...
    if (startsWithIgnoreCase(sql, "INSERT INTO ")) {
        pq.type = CommandType::INSERT;
        size_t intoPos = 0;
        size_t valuesPos = 0;
        if (!findKeywordIgnoreCase(sql, "INTO", 0, intoPos) ||
            !findKeywordIgnoreCase(sql, "VALUES", intoPos + 4, valuesPos)) {
            pq.type = CommandType::UNKNOWN;
            return pq;
        }
        if (intoPos == std::string::npos || valuesPos == std::string::npos || valuesPos <= intoPos + 4) {
            pq.type = CommandType::UNKNOWN;
            return pq;
        }

        pq.tableName = trim(sql.substr(intoPos + 4, valuesPos - (intoPos + 4)));
        std::string all_batches_raw = sql.substr(valuesPos + 6);
        if (!parseInsertBatchValues(all_batches_raw, pq) || pq.batchValues.empty()) {
            pq.type = CommandType::UNKNOWN;
            return pq;
        }

        if (!pq.batchValues.empty()) {
            pq.values = pq.batchValues[0];
        }

        return pq;
    }

    // 3. Parse SELECT (with JOIN and WHERE)
    // Supports operators: =, >, <, >=, <=, !=
    std::regex select_expr(R"(SELECT\s+(.*)\s+FROM\s+(\w+)(?:\s+INNER\s+JOIN\s+(\w+)\s+ON\s+([\w\.]+)\s*([<>=!]+)\s*([\w\.]+))?(?:\s+WHERE\s+([\w\.]+)\s*([<>=!]+)\s*(.*))?)", std::regex::icase);

    if (std::regex_search(sql, match, select_expr)) {
        pq.type = CommandType::SELECT;
        
        std::string cols_raw = trim(match[1]);
        if (cols_raw != "*") {
            std::stringstream ss(cols_raw);
            std::string col;
            while (std::getline(ss, col, ',')) {
                pq.columns.push_back(trim(col));
            }
        }
        
        pq.tableName = match[2];

        // Join logic
        if (match[3].matched) {
            pq.isJoin = true;
            pq.joinTable = match[3];
            pq.joinOp = match[5];
            
            std::string leftCol = match[4];
            std::string rightCol = match[6];

            if (leftCol.find('.') != std::string::npos) 
                leftCol = leftCol.substr(leftCol.find('.') + 1);
            if (rightCol.find('.') != std::string::npos) 
                rightCol = rightCol.substr(rightCol.find('.') + 1);

            pq.joinOnLeft = leftCol;
            pq.joinOnRight = rightCol;
        }

        // Where logic
        if (match[7].matched) {
            pq.whereColumn = match[7];
            pq.whereOp = match[8];
            
            std::string val = trim(match[9]);
            if (!val.empty() && val.front() == '\'' && val.back() == '\'') {
                val = val.substr(1, val.length() - 2);
            }
            pq.whereValue = val;
        }

        return pq;
    }

    pq.type = CommandType::UNKNOWN;
    return pq;
}
