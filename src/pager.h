/*
 * pager.h - the file manager: reads and writes whole pages of one file.
 *
 * The pager knows nothing about caching or page contents. It turns a page id
 * into a byte offset (id * WS_PAGE_SIZE), performs exactly one pread/pwrite
 * per call and counts them, which is what the I/O cost model measures.
 */
#ifndef WAVESTORE_PAGER_H
#define WAVESTORE_PAGER_H

#include <stdint.h>

#include "page.h"

typedef struct ws_pager {
    int fd;
    uint32_t page_count; /* pages allocated so far, including unwritten ones */
    uint64_t reads;      /* number of page reads issued to the file */
    uint64_t writes;     /* number of page writes issued to the file */
} ws_pager;

/*
 * Opens `path`. With create != 0 the file is created, or truncated if it
 * exists; otherwise it must exist and its size must be a whole number of
 * pages (WS_ERR_FORMAT if not). Returns WS_ERR_IO if the OS call fails.
 */
ws_status ws_pager_open(ws_pager *p, const char *path, int create);

/* Closes the file descriptor. Does not fsync; call ws_pager_sync first. */
ws_status ws_pager_close(ws_pager *p);

/* Reads page `id` (< page_count) into buf[WS_PAGE_SIZE]. A page that was
 * allocated but never written reads as zeros. */
ws_status ws_pager_read(ws_pager *p, ws_page_id id, uint8_t *buf);

/* Writes buf[WS_PAGE_SIZE] to page `id` (< page_count). */
ws_status ws_pager_write(ws_pager *p, ws_page_id id, const uint8_t *buf);

/* Reserves the next page id at the end of the file. The file grows on the
 * first write to that page. Fails with WS_ERR_LIMIT at 2^32 - 1 pages. */
ws_status ws_pager_alloc(ws_pager *p, ws_page_id *id);

/* Forces written pages to stable storage (fsync). */
ws_status ws_pager_sync(ws_pager *p);

#endif /* WAVESTORE_PAGER_H */
