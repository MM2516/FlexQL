#ifndef FLEXQL_H
#define FLEXQL_H

#ifdef __cplusplus
extern "C" {
#endif

// Error Codes [cite: 214-217]
#define FLEXQL_OK 0
#define FLEXQL_ERROR 1

// Opaque structure for the database handle [cite: 113, 114]
typedef struct FlexQL FlexQL;

// Required Client APIs [cite: 101-111]

/**
 * Establishes a connection to the FlexQL server [cite: 117-120].
 * Returns FLEXQL_OK on success[cite: 126].
 */
int flexql_open(const char *host, int port, FlexQL **db);

/**
 * Closes connection and releases resources [cite: 128-131].
 */
int flexql_close(FlexQL *db);

/**
 * Executes an SQL statement[cite: 140, 152].
 * If results exist, invokes the callback for each row[cite: 154].
 */
int flexql_exec(
    FlexQL *db, 
    const char *sql, 
    int (*callback)(void*, int, char**, char**), 
    void *arg, 
    char **errmsg
);

/**
 * Frees memory allocated by the API (like error messages) [cite: 206-209].
 */
void flexql_free(void *ptr);

#ifdef __cplusplus
}
#endif

#endif // FLEXQL_H