#include <iostream>
#include <thread>
#include <vector>
#include <netinet/in.h>
#include <unistd.h>
#include <cstring>
#include <string>
#include <sstream>

// Include our custom modules [cite: 324-344]
#include "../../include/flexql.h"
#include "../../include/parser/parser.hpp"
#include "../include/storage/storage.hpp"

// Define the global instance that select.cpp and handle_client use
StorageEngine g_storageEngine;

// External function declaration (Implemented in src/storage/select.cpp)
bool executeSelect(const ParsedQuery& query, int (*callback)(void*, int, char**, char**), void* arg);

/**
 * Server-side callback that serializes row data to the client socket [cite: 164-168, 171-177].
 */

int server_send_row(void* arg, int colCount, char** vals, char** cols) {
    int client_socket = *static_cast<int*>(arg);
    std::string row_payload = "ROW ";
    row_payload += std::to_string(colCount);
    row_payload += " ";

    for (int i = 0; i < colCount; i++) {
        const char* col_name = cols && cols[i] ? cols[i] : "";
        const char* value = vals && vals[i] ? vals[i] : "NULL";
        row_payload += std::to_string(std::strlen(col_name));
        row_payload += ":";
        row_payload += col_name;
        row_payload += std::to_string(std::strlen(value));
        row_payload += ":";
        row_payload += value;
    }

    row_payload += "\n";
    send(client_socket, row_payload.c_str(), row_payload.length(), MSG_NOSIGNAL);
    return 0;
}

static void send_result(int client_socket, const std::string& message) {
    send(client_socket, message.c_str(), message.length(), MSG_NOSIGNAL);
}

static std::string formatQueryForLog(const std::string& sql) {
    constexpr size_t MAX_LOG_LENGTH = 180;
    if (sql.size() <= MAX_LOG_LENGTH) {
        return sql;
    }
    return sql.substr(0, MAX_LOG_LENGTH) + "... [truncated]";
}

static bool shouldLogQuery(const ParsedQuery& query) {
    // Benchmark inserts arrive in large batches; logging each one adds noticeable
    // console I/O overhead without helping correctness.
    return query.type != CommandType::INSERT;
}

/**
 * Handles communication with a single connected client [cite: 25-30, 90-91].
 */
void handle_client(int client_socket) {
    char buffer[4096];
    std::string pending;
    
    while (true) {
        int read_bytes = read(client_socket, buffer, sizeof(buffer));
        if (read_bytes <= 0) break;

        pending.append(buffer, read_bytes);

        size_t pos = std::string::npos;
        while ((pos = pending.find(';')) != std::string::npos) {
            std::string sql = pending.substr(0, pos + 1);
            pending.erase(0, pos + 1);
            ParsedQuery query = SQLParser::parse(sql);
            if (shouldLogQuery(query)) {
                std::cout << "Received Query: " << formatQueryForLog(sql) << '\n';
            }

            if (query.type == CommandType::CREATE) {
                if (g_storageEngine.createTable(query)) {
                    send_result(client_socket, "OK\nEND\n");
                } else {
                    send_result(client_socket, "ERROR: Failed to create table schema.\nEND\n");
                }
            } 
            else if (query.type == CommandType::INSERT) {
                if (g_storageEngine.insertRow(query)) {
                    send_result(client_socket, "OK\nEND\n");
                } else {
                    send_result(client_socket, "ERROR: Insertion failed.\nEND\n");
                }
            } 
            else if (query.type == CommandType::SELECT) {
                if (!executeSelect(query, server_send_row, &client_socket)) {
                    send_result(client_socket, "ERROR: Column or table not found.\nEND\n");
                } else {
                    send_result(client_socket, "OK\nEND\n");
                }
            }
            else {
                send_result(client_socket, "ERROR: Unrecognized or unsupported SQL command.\nEND\n");
            }
        }
    }

    close(client_socket);
    std::cout << "Client connection closed.\n";
}

/**
 * Main Server Entry Point [cite: 24, 89-91].
 */
int main() {
    // Perform fault tolerance recovery before accepting connections 
    // g_storageEngine.recoverFromWAL();
    g_storageEngine.warmUpIndexes();

    int server_fd;
    struct sockaddr_in address;
    int opt = 1;
    int addrlen = sizeof(address);

    if ((server_fd = socket(AF_INET, SOCK_STREAM, 0)) == 0) {
        perror("Socket failed");
        exit(EXIT_FAILURE);
    }

    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt))) {
        perror("setsockopt");
        exit(EXIT_FAILURE);
    }

    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;
    address.sin_port = htons(9000); // [cite: 7, 123]

    if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        perror("Bind failed");
        exit(EXIT_FAILURE);
    }

    if (listen(server_fd, 10) < 0) {
        perror("Listen");
        exit(EXIT_FAILURE);
    }

    std::cout << "FlexQL Server started on port 9000...\n";
    std::cout << "Waiting for clients...\n";

    while (true) {
        int new_socket = accept(server_fd, (struct sockaddr *)&address, (socklen_t*)&addrlen);
        if (new_socket < 0) {
            perror("Accept");
            continue;
        }

        std::cout << "New client connected!\n";
        // Multithreaded server handling multiple simultaneous clients [cite: 30, 90-91]
        std::thread(handle_client, new_socket).detach();
    }

    return 0;
}
