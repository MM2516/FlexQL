#ifndef FLEXQL_H
#define FLEXQL_H

#ifdef __cplusplus
extern "C" {
#endif

#define FLEXQL_OK 0
#define FLEXQL_ERROR 1

// Opaque client connection handle managed by the API implementation.
typedef struct FlexQL FlexQL;

/**
 * Establishes a connection to the FlexQL server.
 * Returns FLEXQL_OK on success.
 */
int flexql_open(const char *host, int port, FlexQL **db);

/**
 * Closes connection and releases resources.
 */
int flexql_close(FlexQL *db);

/**
 * Executes an SQL statement.
 * If results exist, invokes the callback for each row.
 */
int flexql_exec(
    FlexQL *db, 
    const char *sql, 
    int (*callback)(void*, int, char**, char**), 
    void *arg, 
    char **errmsg
);

/**
 * Frees memory allocated by the API, such as error messages.
 */
void flexql_free(void *ptr);

#ifdef __cplusplus
}
#endif

#endif // FLEXQL_H
