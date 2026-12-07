#include "wavestore/status.h"

const char *ws_status_str(ws_status st) {
    switch (st) {
    case WS_OK:
        return "ok";
    case WS_ERR_ARG:
        return "invalid argument";
    case WS_ERR_NOMEM:
        return "out of memory";
    case WS_ERR_IO:
        return "I/O error";
    case WS_ERR_CORRUPT:
        return "corrupt data";
    case WS_ERR_FORMAT:
        return "not a WaveStore file or unsupported version";
    case WS_ERR_POOL_FULL:
        return "all buffer-pool frames are pinned";
    case WS_ERR_NOT_FOUND:
        return "not found";
    case WS_ERR_EXISTS:
        return "already exists";
    case WS_ERR_LIMIT:
        return "capacity limit reached";
    case WS_ERR_BUFFER:
        return "output buffer too small";
    }
    return "unknown status";
}
