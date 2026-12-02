#ifndef HTTP_H
#define HTTP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "url.h"

/* Streaming HTTP/1.1 response reader. Bytes are fed as they arrive; the
 * header block is parsed line by line and the body is handed to a callback
 * with any chunked transfer coding removed. Nothing is buffered beyond one
 * header line. */

#define HTTP_LINE_MAX 256

enum http_state
{
    HTTP_ST_STATUS = 0,
    HTTP_ST_HEADER,
    HTTP_ST_BODY,           /* identity body (length-bounded or until close) */
    HTTP_ST_CHUNK_SIZE,
    HTTP_ST_CHUNK_DATA,
    HTTP_ST_CHUNK_CRLF,
    HTTP_ST_TRAILER,
    HTTP_ST_DONE,
    HTTP_ST_ERROR,
};

enum http_ctype
{
    HTTP_CT_HTML = 0,       /* text/html, application/xhtml+xml, or unset */
    HTTP_CT_TEXT,           /* any other text/... */
    HTTP_CT_OTHER,
};

#define HTTP_VALIDATOR_MAX 48

struct http_resp
{
    uint8_t state;
    bool headers_done;      /* true once the blank line ending the headers was seen */
    uint16_t status;
    uint8_t ctype;
    bool chunked;
    bool has_length;
    bool encoded;           /* Content-Encoding other than identity */
    bool conn_close;        /* server will close after this response */
    uint32_t remaining;     /* bytes left in the body or the current chunk */

    /* Content-Range: bytes start-end/total (206 replies) */
    bool has_range;
    bool range_total_known; /* false when the total is given as "*" */
    uint32_t range_start;
    uint32_t range_end;     /* inclusive */
    uint32_t range_total;

    char ctype_name[24];
    char etag[HTTP_VALIDATOR_MAX];
    char last_modified[HTTP_VALIDATOR_MAX];
    char location[URL_MAX];
    uint16_t line_len;
    char line[HTTP_LINE_MAX];
};

typedef void (*http_body_fn)(void *ctx, const uint8_t *data, size_t len);

void http_begin(struct http_resp *r);

/* Consume bytes. Returns how many were used: the call stops right after the
 * header block ends so the caller can inspect status and headers before any
 * body bytes are delivered; feed the rest in a further call. */
size_t http_feed(struct http_resp *r, const uint8_t *data, size_t len,
                 http_body_fn body, void *ctx);

#endif /* HTTP_H */
