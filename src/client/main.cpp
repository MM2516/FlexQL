#include <iostream>
#include <string>
#include "../../include/flexql.h"

// The interactive client is a simple REPL layered entirely on top of the
// public C API, as required by the project specification.
int query_callback(void *data, int columnCount, char **values, char **columnNames) {
    (void)data;
    for (int i = 0; i < columnCount; i++) {
        std::cout << columnNames[i] << " = " << (values[i] ? values[i] : "NULL") << std::endl;
    }
    std::cout << "---" << std::endl;
    return 0;
}

int main(int argc, char const *argv[]) {
    if (argc < 3) {
        std::cerr << "Usage: ./flexql-client <server_ip> <port>" << std::endl;
        return 1;
    }

    FlexQL *db = nullptr;
    char *errMsg = nullptr;

    int rc = flexql_open(argv[1], std::stoi(argv[2]), &db);
    if (rc != FLEXQL_OK) {
        std::cerr << "Cannot connect to FlexQL server" << std::endl; 
        return 1;
    }

    std::cout << "Connected to FlexQL server" << std::endl;
    std::string input;

    while (true) {
        std::cout << "flexql> ";
        if (!std::getline(std::cin, input) || input == ".exit") { 
            break;
        }

        if (input.empty()) continue;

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

    flexql_close(db);
    std::cout << "Connection closed" << std::endl; 

    return 0;
}
