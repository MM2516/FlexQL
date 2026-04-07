#include "../../include/parser/parser.hpp"
#include <algorithm>
#include <cctype>
#include <string_view>

// The parser is intentionally hand-written for the restricted SQL grammar used
// by FlexQL so that large batched INSERT statements avoid regex overhead.
std::string trim(std::string s) {
    size_t first = s.find_first_not_of(" \t\n\r");
    if (std::string::npos == first) return s;
    size_t last = s.find_last_not_of(" \t\n\r");
    return s.substr(first, (last - first + 1));
}

static std::string_view trimView(std::string_view s) {
    size_t first = 0;
    while (first < s.size() && std::isspace(static_cast<unsigned char>(s[first]))) {
        ++first;
    }

    size_t last = s.size();
    while (last > first && std::isspace(static_cast<unsigned char>(s[last - 1]))) {
        --last;
    }

    return s.substr(first, last - first);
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

static size_t skipSpaces(const std::string& text, size_t pos) {
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
        ++pos;
    }
    return pos;
}

static bool isWordBoundary(const std::string& text, size_t pos) {
    return pos >= text.size() || !std::isalnum(static_cast<unsigned char>(text[pos])) && text[pos] != '_';
}

static bool findWholeKeywordIgnoreCase(
    const std::string& text,
    const std::string& keyword,
    size_t startPos,
    size_t& foundPos
) {
    if (!findKeywordIgnoreCase(text, keyword, startPos, foundPos)) {
        return false;
    }

    while (true) {
        bool leftBoundary = (foundPos == 0) || isWordBoundary(text, foundPos - 1);
        bool rightBoundary = isWordBoundary(text, foundPos + keyword.size());
        if (leftBoundary && rightBoundary) {
            return true;
        }

        size_t nextStart = foundPos + 1;
        if (!findKeywordIgnoreCase(text, keyword, nextStart, foundPos)) {
            return false;
        }
    }
}

static std::vector<std::string> splitCommaSeparated(const std::string& text) {
    std::vector<std::string> parts;
    parts.reserve(8);
    std::string current;
    bool inQuotes = false;
    int parenDepth = 0;

    for (char ch : text) {
        if (ch == '\'') {
            inQuotes = !inQuotes;
            current += ch;
            continue;
        }
        if (!inQuotes) {
            if (ch == '(') {
                ++parenDepth;
            } else if (ch == ')' && parenDepth > 0) {
                --parenDepth;
            } else if (ch == ',' && parenDepth == 0) {
                parts.push_back(trim(current));
                current.clear();
                continue;
            }
        }
        current += ch;
    }

    if (!current.empty() || !text.empty()) {
        parts.push_back(trim(current));
    }

    return parts;
}

static bool splitComparisonExpression(
    const std::string& text,
    std::string& left,
    std::string& op,
    std::string& right
) {
    static const char* kOperators[] = {"!=", ">=", "<=", "=", ">", "<"};
    bool inQuotes = false;

    for (size_t i = 0; i < text.size(); ++i) {
        char ch = text[i];
        if (ch == '\'') {
            inQuotes = !inQuotes;
            continue;
        }
        if (inQuotes) {
            continue;
        }

        for (const char* candidate : kOperators) {
            size_t opLen = std::char_traits<char>::length(candidate);
            if (i + opLen <= text.size() && text.compare(i, opLen, candidate) == 0) {
                left = trim(text.substr(0, i));
                op = candidate;
                right = trim(text.substr(i + opLen));
                return !left.empty() && !right.empty();
            }
        }
    }

    return false;
}

static std::string unquoteLiteral(const std::string& value) {
    if (value.size() >= 2 && value.front() == '\'' && value.back() == '\'') {
        return value.substr(1, value.size() - 2);
    }
    return value;
}

static std::string readIdentifierToken(const std::string& text, size_t& pos) {
    pos = skipSpaces(text, pos);
    size_t start = pos;
    while (pos < text.size()) {
        char ch = text[pos];
        if (std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' || ch == '.') {
            ++pos;
        } else {
            break;
        }
    }
    return text.substr(start, pos - start);
}

static bool parseColumnDefinition(const std::string& segment, std::string& colName, std::string& colType) {
    std::string_view view = trimView(segment);
    if (view.empty()) {
        return false;
    }

    size_t splitPos = 0;
    while (splitPos < view.size() && !std::isspace(static_cast<unsigned char>(view[splitPos]))) {
        ++splitPos;
    }
    if (splitPos == 0 || splitPos == view.size()) {
        return false;
    }

    std::string_view nameView = view.substr(0, splitPos);
    std::string_view typeView = trimView(view.substr(splitPos));
    if (typeView.empty()) {
        return false;
    }

    colName.assign(nameView.data(), nameView.size());
    colType.assign(typeView.data(), typeView.size());
    return true;
}

static bool parseCreateTable(const std::string& sql, ParsedQuery& pq) {
    if (!startsWithIgnoreCase(sql, "CREATE TABLE")) {
        return false;
    }

    size_t pos = std::char_traits<char>::length("CREATE TABLE");
    pq.tableName = readIdentifierToken(sql, pos);
    if (pq.tableName.empty()) {
        return false;
    }

    pos = skipSpaces(sql, pos);
    if (pos >= sql.size() || sql[pos] != '(' || sql.back() != ')') {
        return false;
    }

    std::string colsRaw = sql.substr(pos + 1, sql.size() - pos - 2);
    std::vector<std::string> segments = splitCommaSeparated(colsRaw);
    pq.schema.reserve(segments.size());
    for (const std::string& segment : segments) {
        std::string colName;
        std::string colType;
        if (!parseColumnDefinition(segment, colName, colType)) {
            return false;
        }
        pq.schema.push_back({std::move(colName), std::move(colType)});
    }

    pq.type = pq.schema.empty() ? CommandType::UNKNOWN : CommandType::CREATE;
    return pq.type == CommandType::CREATE;
}

static bool parseSelect(const std::string& sql, ParsedQuery& pq) {
    if (!startsWithIgnoreCase(sql, "SELECT")) {
        return false;
    }

    size_t fromPos = 0;
    if (!findWholeKeywordIgnoreCase(sql, "FROM", 0, fromPos)) {
        return false;
    }

    std::string colsRaw = trim(sql.substr(6, fromPos - 6));
    if (colsRaw.empty()) {
        return false;
    }
    if (colsRaw != "*") {
        pq.columns = splitCommaSeparated(colsRaw);
    }

    size_t pos = fromPos + 4;
    pq.tableName = readIdentifierToken(sql, pos);
    if (pq.tableName.empty()) {
        return false;
    }

    size_t joinPos = 0;
    size_t wherePos = 0;
    bool hasJoin = findWholeKeywordIgnoreCase(sql, "INNER JOIN", pos, joinPos);
    bool hasWhere = findWholeKeywordIgnoreCase(sql, "WHERE", pos, wherePos);

    if (hasJoin && (!hasWhere || joinPos < wherePos)) {
        size_t joinScan = joinPos + std::char_traits<char>::length("INNER JOIN");
        pq.joinTable = readIdentifierToken(sql, joinScan);
        if (pq.joinTable.empty()) {
            return false;
        }

        size_t onPos = 0;
        if (!findWholeKeywordIgnoreCase(sql, "ON", joinScan, onPos) || (hasWhere && onPos > wherePos)) {
            return false;
        }

        size_t conditionStart = onPos + 2;
        size_t conditionEnd = hasWhere ? wherePos : sql.size();
        std::string onClause = trim(sql.substr(conditionStart, conditionEnd - conditionStart));
        std::string leftExpr;
        std::string rightExpr;
        if (!splitComparisonExpression(onClause, leftExpr, pq.joinOp, rightExpr)) {
            return false;
        }

        size_t leftDot = leftExpr.find('.');
        size_t rightDot = rightExpr.find('.');
        pq.joinOnLeft = (leftDot == std::string::npos) ? leftExpr : leftExpr.substr(leftDot + 1);
        pq.joinOnRight = (rightDot == std::string::npos) ? rightExpr : rightExpr.substr(rightDot + 1);
        pq.isJoin = true;
    }

    if (hasWhere) {
        std::string whereClause = trim(sql.substr(wherePos + 5));
        if (!splitComparisonExpression(whereClause, pq.whereColumn, pq.whereOp, pq.whereValue)) {
            return false;
        }
        pq.whereValue = unquoteLiteral(pq.whereValue);
    }

    pq.type = CommandType::SELECT;
    return true;
}

static bool parseInsertBatchValues(const std::string& text, ParsedQuery& pq) {
    size_t pos = 0;
    std::vector<std::string> currentRow;
    std::string currentValue;
    bool inQuotes = false;
    bool rowOpen = false;
    pq.batchValues.reserve(static_cast<size_t>(std::count(text.begin(), text.end(), '(')));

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
            currentRow.reserve(8);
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
    if (parseCreateTable(sql, pq)) {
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

        size_t tablePos = intoPos + 4;
        pq.tableName = readIdentifierToken(sql, tablePos);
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

    if (parseSelect(sql, pq)) {
        return pq;
    }

    pq.type = CommandType::UNKNOWN;
    return pq;
}
