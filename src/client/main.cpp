#include <iostream>
#include <string>
#include <vector>
#include "../../include/flexql.h"

// The callback function invoked for every row returned by a SELECT query [cite: 164, 172-178]
int query_callback(void *data, int columnCount, char **values, char **columnNames) {
    for (int i = 0; i < columnCount; i++) {
        // Print "COLUMN_NAME = VALUE" [cite: 227]
        std::cout << columnNames[i] << " = " << (values[i] ? values[i] : "NULL") << std::endl;
    }
    std::cout << "---" << std::endl;
    return 0; // Return 0 to continue processing more rows [cite: 204]
}

int main(int argc, char const *argv[]) {
    // Check for IP and Port arguments [cite: 7, 122-123]
    if (argc < 3) {
        std::cerr << "Usage: ./flexql-client <server_ip> <port>" << std::endl;
        return 1;
    }

    FlexQL *db = nullptr;
    char *errMsg = nullptr;

    // 1. Establish connection to the server [cite: 120, 237]
    int rc = flexql_open(argv[1], std::stoi(argv[2]), &db);
    if (rc != FLEXQL_OK) {
        std::cerr << "Cannot connect to FlexQL server" << std::endl; 
        return 1;
    }

    std::cout << "Connected to FlexQL server" << std::endl;
    std::string input;

    // 2. Interactive REPL Loop [cite: 5, 23]
    while (true) {
        std::cout << "flexql> ";
        if (!std::getline(std::cin, input) || input == ".exit") { 
            break;
        }

        if (input.empty()) continue;

        // 3. Execute the SQL command [cite: 152-154, 272]
        rc = flexql_exec(db, input.c_str(), query_callback, nullptr, &errMsg);

        if (rc != FLEXQL_OK) {
            if (errMsg) {
                std::cerr << "SQL error: " << errMsg << std::endl; 
                flexql_free(errMsg); 
                errMsg = nullptr;
            }
        } else if (input.find("SELECT") != std::string::npos || input.find("select") != std::string::npos) {
            std::cout << "Query executed successfully" << std::endl; 
        }
    }

    // 4. Close connection and cleanup [cite: 131, 279]
    flexql_close(db);
    std::cout << "Connection closed" << std::endl; 

    return 0;
}