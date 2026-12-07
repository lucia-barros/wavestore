/*
 * status.h - error codes shared by every WaveStore module.
 *
 * Every function that can fail returns a ws_status. WS_OK is zero; every
 * error is negative, so callers can write `if (st != WS_OK)` or `if (st < 0)`.
 */
#ifndef WAVESTORE_STATUS_H
#define WAVESTORE_STATUS_H

typedef enum ws_status {
    WS_OK = 0,
    WS_ERR_ARG = -1,       /* invalid argument (NULL pointer, bad range, ...) */
    WS_ERR_NOMEM = -2,     /* allocation failed */
    WS_ERR_IO = -3,        /* open/read/write/fsync on the database file failed */
    WS_ERR_CORRUPT = -4,   /* on-disk data failed a validity or checksum check */
    WS_ERR_FORMAT = -5,    /* file is not a WaveStore database or has another version */
    WS_ERR_POOL_FULL = -6, /* every buffer-pool frame is pinned */
    WS_ERR_NOT_FOUND = -7, /* unknown series name or id */
    WS_ERR_EXISTS = -8,    /* a series with that name already exists */
    WS_ERR_LIMIT = -9,     /* a documented capacity limit was reached */
    WS_ERR_BUFFER = -10    /* caller-provided output buffer is too small */
} ws_status;

/* Returns a static, human-readable description of a status code. */
const char *ws_status_str(ws_status st);

#endif /* WAVESTORE_STATUS_H */
