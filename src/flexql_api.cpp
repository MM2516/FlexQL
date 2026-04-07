#include "../include/flexql.h"
#include <netdb.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

struct FlexQL {
    int sock;
};

// The C API reports server errors by allocating a message string that callers
// release through flexql_free().
static int set_error_message(char **errmsg, const char *message) {
    if (errmsg) {
        *errmsg = strdup(message);
    }
    return FLEXQL_ERROR;
}

static void send_abort_signal(int sock) {
    static const char kAbortMessage[] = "ABORT\n";
    send(sock, kAbortMessage, sizeof(kAbortMessage) - 1, MSG_NOSIGNAL);
}

// Server row packets encode each column name/value as [length]:[payload].
static bool parse_length_prefixed_token(const std::string &text, size_t &pos, std::string &out) {
    size_t colon = text.find(':', pos);
    if (colon == std::string::npos || colon == pos) return false;

    // Validate that length part consists only of digits
    for (size_t i = pos; i < colon; ++i) {
        if (text[i] < '0' || text[i] > '9') return false;
    }

    size_t len = 0;
    try {
        len = std::stoul(text.substr(pos, colon - pos));
    } catch (...) { return false; }

    size_t start = colon + 1;
    if (start + len > text.size()) return false;

    out.assign(text, start, len);
    pos = start + len;
    return true;
}

// Parses a single "ROW <count> ..." server packet into callback-friendly data.
static bool parse_row_payload(const std::string &payload, std::vector<std::string> &values, std::vector<std::string> &columnNames) {
    values.clear();
    columnNames.clear();
    if (payload.empty()) return false;

    size_t countEnd = payload.find(' ');
    if (countEnd == std::string::npos || countEnd == 0) return false;

    int columnCount = 0;
    try {
        columnCount = std::stoi(payload.substr(0, countEnd));
    } catch (...) { return false; }

    size_t pos = countEnd + 1;
    for (int i = 0; i < columnCount; ++i) {
        std::string name, value;
        if (!parse_length_prefixed_token(payload, pos, name)) return false;
        if (!parse_length_prefixed_token(payload, pos, value)) return false;
        columnNames.push_back(name);
        values.push_back(value);
    }
    return true;
}

int flexql_open(const char *host, int port, FlexQL **outDb) {
    if (!host || !outDb || port <= 0 || port > 65535) {
        return FLEXQL_ERROR;
    }
    *outDb = nullptr;

    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *results = nullptr;
    std::string portString = std::to_string(port);
    if (getaddrinfo(host, portString.c_str(), &hints, &results) != 0) {
        return FLEXQL_ERROR;
    }

    int sock = -1;
    for (struct addrinfo *rp = results; rp != nullptr; rp = rp->ai_next) {
        sock = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (sock < 0) {
            continue;
        }

        if (connect(sock, rp->ai_addr, rp->ai_addrlen) == 0) {
            break;
        }

        close(sock);
        sock = -1;
    }

    freeaddrinfo(results);
    if (sock < 0) return FLEXQL_ERROR;

    *outDb = (FlexQL*)malloc(sizeof(FlexQL));
    if (!*outDb) {
        close(sock);
        return FLEXQL_ERROR;
    }
    (*outDb)->sock = sock;
    return FLEXQL_OK;
}

int flexql_exec(FlexQL *db, const char *sql, int (*callback)(void*, int, char**, char**), void *arg, char **errmsg) {
    if (errmsg) {
        *errmsg = nullptr;
    }
    if (!db) {
        return set_error_message(errmsg, "ERROR: Invalid database handle.");
    }
    if (!sql) {
        return set_error_message(errmsg, "ERROR: SQL statement is NULL.");
    }

    // Send SQL command to server
    if (send(db->sock, sql, strlen(sql), 0) < 0) {
        return set_error_message(errmsg, "ERROR: Failed to send SQL to server.");
    }

    std::string pending;
    char buffer[4096];
    bool done = false;
    bool hasError = false;
    std::string errorText;
    bool callbackAborted = false;

    // Receive and process response until "END" is encountered
    while (!done) {
        int valread = read(db->sock, buffer, sizeof(buffer) - 1);
        if (valread <= 0) {
            break;
        }
        buffer[valread] = '\0';
        pending.append(buffer, valread);

        size_t newlinePos;
        while ((newlinePos = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, newlinePos);
            pending.erase(0, newlinePos + 1);

            if (line == "END") {
                done = true;
                break;
            }
            if (line.rfind("ERROR:", 0) == 0) {
                hasError = true;
                errorText = line;
                continue;
            }
            // If row data starts with "ROW ", parse it and trigger callback
            if (!callbackAborted && callback && line.rfind("ROW ", 0) == 0) {
                std::vector<std::string> values, columnNames;
                if (!parse_row_payload(line.substr(4), values, columnNames)) {
                    return set_error_message(errmsg, "ERROR: Malformed row response from server.");
                }

                std::vector<char*> argv, col;
                for (size_t i = 0; i < values.size(); ++i) {
                    argv.push_back(const_cast<char*>(values[i].c_str()));
                    col.push_back(const_cast<char*>(columnNames[i].c_str()));
                }

                if (callback(arg, (int)argv.size(), argv.data(), col.data()) == 1) {
                    callbackAborted = true;
                    send_abort_signal(db->sock);
                }
            }
        }
    }

    if (hasError) {
        return set_error_message(errmsg, errorText.c_str());
    }
    if (!done) {
        return set_error_message(errmsg, "ERROR: Connection closed before response completed.");
    }
    return FLEXQL_OK;
}

int flexql_close(FlexQL *db) {
    if (!db) {
        return FLEXQL_ERROR;
    }

    close(db->sock);
    free(db);
    return FLEXQL_OK;
}

void flexql_free(void *ptr) {
    if (ptr) free(ptr);
}
