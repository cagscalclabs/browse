#include "http.h"

#include <stdio.h>
#include <string.h>

static char lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static bool equals_ci(const char *a, const char *b)
{
    while (*a && lower(*a) == *b)
    {
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool starts_with_ci(const char *s, const char *prefix)
{
    while (*prefix)
    {
        if (lower(*s++) != *prefix++)
        {
            return false;
        }
    }
    return true;
}

static bool contains_ci(const char *s, const char *needle)
{
    for (; *s; s++)
    {
        if (starts_with_ci(s, needle))
        {
            return true;
        }
    }
    return false;
}

static void reset_headers(struct http_resp *r)
{
    r->ctype = HTTP_CT_HTML;
    r->chunked = false;
    r->has_length = false;
    r->encoded = false;
    r->conn_close = false;
    r->remaining = 0;
    r->has_range = false;
    r->range_total_known = false;
    r->range_start = 0;
    r->range_end = 0;
    r->range_total = 0;
    r->ctype_name[0] = '\0';
    r->etag[0] = '\0';
    r->last_modified[0] = '\0';
    r->location[0] = '\0';
}

static const char *parse_u32(const char *p, uint32_t *out, bool *ok)
{
    uint32_t n = 0;
    int digits = 0;

    while (*p >= '0' && *p <= '9')
    {
        if (n > 0x19999998u)
        {
            *ok = false;
        }
        n = n * 10u + (uint32_t)(*p++ - '0');
        digits++;
    }
    if (!digits)
    {
        *ok = false;
    }
    *out = n;
    return p;
}

/* Content-Range value: bytes START-END/TOTAL, where TOTAL may be "*"
 * (unknown) and the whole range may be "*" (only sent with 416). */
static void parse_content_range(struct http_resp *r, const char *v)
{
    bool ok = true;
    uint32_t start, end, total = 0;
    bool total_known = false;

    if (!starts_with_ci(v, "bytes"))
    {
        return;
    }
    v += 5;
    while (*v == ' ')
    {
        v++;
    }
    if (*v == '*')
    {
        return;     /* unsatisfied-range form, only sent with 416 */
    }
    v = parse_u32(v, &start, &ok);
    if (*v++ != '-')
    {
        return;
    }
    v = parse_u32(v, &end, &ok);
    if (*v++ != '/')
    {
        return;
    }
    if (*v != '*')
    {
        v = parse_u32(v, &total, &ok);
        total_known = true;
    }
    if (!ok || end < start || (total_known && end >= total))
    {
        return;
    }
    r->has_range = true;
    r->range_start = start;
    r->range_end = end;
    r->range_total = total;
    r->range_total_known = total_known;
}

void http_begin(struct http_resp *r)
{
    memset(r, 0, sizeof(*r));
    r->state = HTTP_ST_STATUS;
    reset_headers(r);
}

static void handle_status(struct http_resp *r)
{
    const char *p = r->line;
    unsigned status = 0;
    int digits = 0;

    if (!starts_with_ci(p, "http/"))
    {
        r->state = HTTP_ST_ERROR;
        return;
    }
    while (*p && *p != ' ')
    {
        p++;
    }
    while (*p == ' ')
    {
        p++;
    }
    while (*p >= '0' && *p <= '9' && digits < 3)
    {
        status = status * 10u + (unsigned)(*p++ - '0');
        digits++;
    }
    if (digits != 3)
    {
        r->state = HTTP_ST_ERROR;
        return;
    }
    r->status = (uint16_t)status;
    reset_headers(r);
    /* HTTP/1.0 closes after each response unless it says keep-alive. */
    r->conn_close = starts_with_ci(r->line, "http/1.0");
    r->state = HTTP_ST_HEADER;
}

static void handle_header(struct http_resp *r, char *name, const char *value)
{
    if (equals_ci(name, "content-length"))
    {
        uint32_t n = 0;

        while (*value >= '0' && *value <= '9')
        {
            n = n * 10u + (uint32_t)(*value++ - '0');
        }
        r->has_length = true;
        r->remaining = n;
    }
    else if (equals_ci(name, "transfer-encoding"))
    {
        if (contains_ci(value, "chunked"))
        {
            r->chunked = true;
        }
    }
    else if (equals_ci(name, "content-type"))
    {
        snprintf(r->ctype_name, sizeof(r->ctype_name), "%s", value);
        if (starts_with_ci(value, "text/html") ||
            starts_with_ci(value, "application/xhtml"))
        {
            r->ctype = HTTP_CT_HTML;
        }
        else if (starts_with_ci(value, "text/"))
        {
            r->ctype = HTTP_CT_TEXT;
        }
        else
        {
            r->ctype = HTTP_CT_OTHER;
        }
    }
    else if (equals_ci(name, "content-encoding"))
    {
        if (!equals_ci(value, "identity"))
        {
            r->encoded = true;
        }
    }
    else if (equals_ci(name, "location"))
    {
        snprintf(r->location, sizeof(r->location), "%s", value);
    }
    else if (equals_ci(name, "connection"))
    {
        if (contains_ci(value, "close"))
        {
            r->conn_close = true;
        }
        else if (contains_ci(value, "keep-alive"))
        {
            r->conn_close = false;
        }
    }
    else if (equals_ci(name, "content-range"))
    {
        parse_content_range(r, value);
    }
    else if (equals_ci(name, "etag"))
    {
        /* Too long to repeat in If-Range: drop it rather than truncate. */
        if (strlen(value) < sizeof(r->etag))
        {
            strcpy(r->etag, value);
        }
    }
    else if (equals_ci(name, "last-modified"))
    {
        if (strlen(value) < sizeof(r->last_modified))
        {
            strcpy(r->last_modified, value);
        }
    }
}

/* Returns true when this line ended the header block. */
static bool handle_line(struct http_resp *r)
{
    char *line = r->line;

    switch (r->state)
    {
    case HTTP_ST_STATUS:
        if (line[0])
        {
            handle_status(r);
        }
        return false;

    case HTTP_ST_HEADER:
        if (line[0] == '\0')
        {
            if (r->status >= 100 && r->status < 200)
            {
                /* Interim response (100 Continue): the real one follows. */
                r->state = HTTP_ST_STATUS;
                return false;
            }
            r->headers_done = true;
            if (r->status == 204 || r->status == 304)
            {
                r->state = HTTP_ST_DONE;
            }
            else if (r->chunked)
            {
                r->has_length = false;
                r->state = HTTP_ST_CHUNK_SIZE;
            }
            else if (r->has_length && r->remaining == 0)
            {
                r->state = HTTP_ST_DONE;
            }
            else
            {
                r->state = HTTP_ST_BODY;
            }
            return true;
        }
        else
        {
            char *colon = strchr(line, ':');
            char *end;
            const char *value;

            if (!colon)
            {
                return false;
            }
            *colon = '\0';
            value = colon + 1;
            while (*value == ' ' || *value == '\t')
            {
                value++;
            }
            end = line + strlen(line);
            while (end > line && (end[-1] == ' ' || end[-1] == '\t'))
            {
                *--end = '\0';
            }
            handle_header(r, line, value);
        }
        return false;

    case HTTP_ST_CHUNK_SIZE:
    {
        uint32_t size = 0;
        int digits = 0;
        const char *p = line;

        for (;; p++)
        {
            char c = lower(*p);
            uint8_t v;

            if (c >= '0' && c <= '9')
            {
                v = (uint8_t)(c - '0');
            }
            else if (c >= 'a' && c <= 'f')
            {
                v = (uint8_t)(c - 'a' + 10);
            }
            else
            {
                break;
            }
            if (size > 0x0FFFFFu)
            {
                r->state = HTTP_ST_ERROR;
                return false;
            }
            size = (size << 4) | v;
            digits++;
        }
        if (digits == 0)
        {
            r->state = HTTP_ST_ERROR;
            return false;
        }
        if (size == 0)
        {
            r->state = HTTP_ST_TRAILER;
        }
        else
        {
            r->remaining = size;
            r->state = HTTP_ST_CHUNK_DATA;
        }
        return false;
    }

    case HTTP_ST_TRAILER:
        if (line[0] == '\0')
        {
            r->state = HTTP_ST_DONE;
        }
        return false;

    default:
        return false;
    }
}

size_t http_feed(struct http_resp *r, const uint8_t *data, size_t len,
                 http_body_fn body, void *ctx)
{
    size_t i = 0;

    while (i < len)
    {
        switch (r->state)
        {
        case HTTP_ST_STATUS:
        case HTTP_ST_HEADER:
        case HTTP_ST_CHUNK_SIZE:
        case HTTP_ST_TRAILER:
        {
            char c = (char)data[i++];

            if (c == '\n')
            {
                r->line[r->line_len] = '\0';
                r->line_len = 0;
                if (handle_line(r))
                {
                    return i;
                }
            }
            else if (c != '\r' && r->line_len + 1u < sizeof(r->line))
            {
                r->line[r->line_len++] = c;
            }
            break;
        }

        case HTTP_ST_BODY:
        {
            size_t n = len - i;

            if (r->has_length && n > r->remaining)
            {
                n = (size_t)r->remaining;
            }
            if (body && n)
            {
                body(ctx, data + i, n);
            }
            i += n;
            if (r->has_length)
            {
                r->remaining -= (uint32_t)n;
                if (r->remaining == 0)
                {
                    r->state = HTTP_ST_DONE;
                }
            }
            break;
        }

        case HTTP_ST_CHUNK_DATA:
        {
            size_t n = len - i;

            if (n > r->remaining)
            {
                n = (size_t)r->remaining;
            }
            if (body && n)
            {
                body(ctx, data + i, n);
            }
            i += n;
            r->remaining -= (uint32_t)n;
            if (r->remaining == 0)
            {
                r->state = HTTP_ST_CHUNK_CRLF;
            }
            break;
        }

        case HTTP_ST_CHUNK_CRLF:
            if (data[i++] == '\n')
            {
                r->state = HTTP_ST_CHUNK_SIZE;
            }
            break;

        default:
            /* Done or broken: anything further is discarded. */
            return len;
        }
    }
    return i;
}
