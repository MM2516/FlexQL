#include <iostream>
#include <thread>
#include <cerrno>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cstring>
#include <string>

#include "../../include/parser/parser.hpp"
#include "../include/storage/storage.hpp"

// The storage engine is shared by request handlers and the SELECT executor.
StorageEngine g_storageEngine;

// SELECT execution lives in a separate translation unit to keep the server
// request loop focused on protocol handling.
bool executeSelect(const ParsedQuery& query, int (*callback)(void*, int, char**, char**), void* arg);

thread_local bool g_clientAbortedQuery = false;
thread_local std::string g_controlBuffer;

static bool consumeAbortSignal(int client_socket) {
    char control[256];
    while (true) {
        ssize_t bytes = recv(client_socket, control, sizeof(control), MSG_DONTWAIT);
        if (bytes <= 0) {
            if (bytes < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return false;
            }
            return false;
        }

        g_controlBuffer.append(control, static_cast<size_t>(bytes));
        if (g_controlBuffer.find("ABORT\n") != std::string::npos) {
            g_controlBuffer.clear();
            return true;
        }

        if (g_controlBuffer.size() > 64) {
            g_controlBuffer.erase(0, g_controlBuffer.size() - 64);
        }
    }
}

int server_send_row(void* arg, int colCount, char** vals, char** cols) {
    int client_socket = *static_cast<int*>(arg);
    if (consumeAbortSignal(client_socket)) {
        g_clientAbortedQuery = true;
        return 1;
    }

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
    if (send(client_socket, row_payload.c_str(), row_payload.length(), MSG_NOSIGNAL) < 0) {
        g_clientAbortedQuery = true;
        return 1;
    }
    return consumeAbortSignal(client_socket) ? (g_clientAbortedQuery = true, 1) : 0;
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

void handle_client(int client_socket) {
    constexpr size_t READ_BUFFER_SIZE = 1024 * 1024;
    std::vector<char> buffer(READ_BUFFER_SIZE);
    std::string pending;
    pending.reserve(READ_BUFFER_SIZE);
    
    while (true) {
        int read_bytes = read(client_socket, buffer.data(), buffer.size());
        if (read_bytes <= 0) break;

        pending.append(buffer.data(), read_bytes);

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
                g_clientAbortedQuery = false;
                g_controlBuffer.clear();
                if (!executeSelect(query, server_send_row, &client_socket)) {
                    if (g_clientAbortedQuery) {
                        send_result(client_socket, "OK\nEND\n");
                        continue;
                    }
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

int main() {
    // recoverFromWAL() runs in the storage engine constructor; warmUpIndexes()
    // rebuilds in-memory primary-key maps for existing table files.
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
    address.sin_port = htons(9000); 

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

        int socketOpt = 1;
        int socketBufferSize = 4 * 1024 * 1024;
        setsockopt(new_socket, IPPROTO_TCP, TCP_NODELAY, &socketOpt, sizeof(socketOpt));
        setsockopt(new_socket, SOL_SOCKET, SO_RCVBUF, &socketBufferSize, sizeof(socketBufferSize));
        setsockopt(new_socket, SOL_SOCKET, SO_SNDBUF, &socketBufferSize, sizeof(socketBufferSize));

        std::cout << "New client connected!\n";
        // Multithreaded server handling multiple simultaneous clients
        std::thread(handle_client, new_socket).detach();
    }

    return 0;
}
