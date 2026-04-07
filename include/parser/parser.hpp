#ifndef PARSER_HPP
#define PARSER_HPP

#include <string>
#include <vector>
#include <utility> // For std::pair

enum class CommandType { CREATE, INSERT, SELECT, UNKNOWN };

// ParsedQuery captures only the SQL subset required by the project.
struct ParsedQuery {
    CommandType type = CommandType::UNKNOWN;
    std::string tableName;
    
    std::vector<std::vector<std::string>> batchValues;
    
    // Schema preserved as a vector of pairs to maintain order (ColumnName, ColumnType)
    std::vector<std::pair<std::string, std::string>> schema; 
    
    std::vector<std::string> columns; // For SELECT: columns to fetch
    std::vector<std::string> values;  // For INSERT: values to store
    
    // WHERE clause members
    std::string whereColumn;
    std::string whereValue;
    
    // JOIN members
    bool isJoin = false;
    std::string joinTable;
    std::string joinOnLeft;
    std::string joinOnRight;

    std::string whereOp = "="; // Default to equals
    std::string joinOp = "=";
};

class SQLParser {
public:
    static ParsedQuery parse(std::string sql);
};

#endif
