/* pread, pwrite and fsync are POSIX; request them explicitly because the
 * build uses strict ISO C11 (CMAKE_C_EXTENSIONS OFF). */
#define _POSIX_C_SOURCE 200809L

#include "pager.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

ws_status ws_pager_open(ws_pager *p, const char *path, int create) {
    if (p == NULL || path == NULL) {
        return WS_ERR_ARG;
    }
    int flags = create ? (O_RDWR | O_CREAT | O_TRUNC) : O_RDWR;
    int fd = open(path, flags, 0644);
    if (fd < 0) {
        return WS_ERR_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return WS_ERR_IO;
    }
    if (st.st_size % WS_PAGE_SIZE != 0 || st.st_size / WS_PAGE_SIZE > UINT32_MAX) {
        close(fd);
        return WS_ERR_FORMAT;
    }
    p->fd = fd;
    p->page_count = (uint32_t)(st.st_size / WS_PAGE_SIZE);
    p->reads = 0;
    p->writes = 0;
    return WS_OK;
}

ws_status ws_pager_close(ws_pager *p) {
    if (p == NULL || p->fd < 0) {
        return WS_ERR_ARG;
    }
    int rc = close(p->fd);
    p->fd = -1;
    return rc == 0 ? WS_OK : WS_ERR_IO;
}

static off_t page_offset(ws_page_id id) {
    return (off_t)id * (off_t)WS_PAGE_SIZE;
}

ws_status ws_pager_read(ws_pager *p, ws_page_id id, uint8_t *buf) {
    if (id >= p->page_count) {
        return WS_ERR_ARG;
    }
    size_t done = 0;
    while (done < WS_PAGE_SIZE) {
        ssize_t n = pread(p->fd, buf + done, WS_PAGE_SIZE - done, page_offset(id) + (off_t)done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            return WS_ERR_IO;
        }
        if (n == 0) {
            /* Allocated but not yet written: the page lies past the end of file. */
            memset(buf + done, 0, WS_PAGE_SIZE - done);
            break;
        }
        done += (size_t)n;
    }
    p->reads++;
    return WS_OK;
}

ws_status ws_pager_write(ws_pager *p, ws_page_id id, const uint8_t *buf) {
    if (id >= p->page_count) {
        return WS_ERR_ARG;
    }
    size_t done = 0;
    while (done < WS_PAGE_SIZE) {
        ssize_t n = pwrite(p->fd, buf + done, WS_PAGE_SIZE - done, page_offset(id) + (off_t)done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return WS_ERR_IO;
        }
        done += (size_t)n;
    }
    p->writes++;
    return WS_OK;
}

ws_status ws_pager_alloc(ws_pager *p, ws_page_id *id) {
    if (p->page_count == UINT32_MAX) {
        return WS_ERR_LIMIT;
    }
    *id = p->page_count++;
    return WS_OK;
}

ws_status ws_pager_sync(ws_pager *p) {
    return fsync(p->fd) == 0 ? WS_OK : WS_ERR_IO;
}
