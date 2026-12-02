#include "url.h"

#include <stdio.h>
#include <string.h>

static char lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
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

/* Write a path (or query) into u->path from byte n on, dropping the
 * fragment and percent-encoding spaces. At n == 0 a leading '/' is added
 * if missing. */
static bool path_from(struct url *u, size_t n, const char *p)
{
    if (n == 0 && *p != '/')
    {
        u->path[n++] = '/';
    }
    while (*p && *p != '#')
    {
        char c = *p++;

        if (c == ' ')
        {
            if (n + 3 >= sizeof(u->path))
            {
                return false;
            }
            u->path[n++] = '%';
            u->path[n++] = '2';
            u->path[n++] = '0';
            continue;
        }
        if ((unsigned char)c < 0x21 || (unsigned char)c > 0x7E)
        {
            continue;
        }
        if (n + 1 >= sizeof(u->path))
        {
            return false;
        }
        u->path[n++] = c;
    }
    u->path[n] = '\0';
    return true;
}

static bool parse_authority(const char *p, struct url *u);

bool url_parse(const char *text, struct url *u)
{
    const char *p = text;

    while (*p == ' ')
    {
        p++;
    }
    u->tls = false;
    u->port = 80;
    if (starts_with_ci(p, "https://"))
    {
        u->tls = true;
        u->port = 443;
        p += 8;
    }
    else if (starts_with_ci(p, "http://"))
    {
        p += 7;
    }
    else if (strstr(p, "://"))
    {
        return false;
    }
    return parse_authority(p, u);
}

/* host[:port][/path], with u->tls and the default u->port already set. */
static bool parse_authority(const char *p, struct url *u)
{
    const char *host;
    size_t host_len;
    size_t i;

    host = p;
    while (*p && *p != '/' && *p != ':' && *p != '?' && *p != '#')
    {
        p++;
    }
    host_len = (size_t)(p - host);
    if (host_len == 0 || host_len >= sizeof(u->host))
    {
        return false;
    }
    for (i = 0; i < host_len; i++)
    {
        char c = lower(host[i]);

        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '.'))
        {
            return false;
        }
        u->host[i] = c;
    }
    u->host[host_len] = '\0';

    if (*p == ':')
    {
        unsigned long port = 0;

        p++;
        if (*p < '0' || *p > '9')
        {
            return false;
        }
        while (*p >= '0' && *p <= '9')
        {
            port = port * 10u + (unsigned long)(*p++ - '0');
            if (port > 65535u)
            {
                return false;
            }
        }
        if (port == 0)
        {
            return false;
        }
        u->port = (uint16_t)port;
    }
    return path_from(u, 0, p);
}

bool url_resolve(const struct url *base, const char *ref, struct url *out)
{
    const char *q;
    size_t dir_len;

    while (*ref == ' ')
    {
        ref++;
    }
    if (starts_with_ci(ref, "http://") || starts_with_ci(ref, "https://"))
    {
        return url_parse(ref, out);
    }
    /* Any other scheme (mailto:, javascript:, ftp:, ...) can't be opened.
     * A scheme is letters/digits/+-. before a ':' that comes before any
     * '/', '?' or '#'. */
    {
        const char *s = ref;

        while ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
               (*s >= '0' && *s <= '9') || *s == '+' || *s == '-' || *s == '.')
        {
            s++;
        }
        if (*s == ':' && s > ref)
        {
            return false;
        }
    }
    if (ref[0] == '/' && ref[1] == '/')
    {
        /* Scheme-relative: the base's scheme, a new host. */
        out->tls = base->tls;
        out->port = base->tls ? 443u : 80u;
        return parse_authority(ref + 2, out);
    }

    *out = *base;
    if (ref[0] == '\0' || ref[0] == '#')
    {
        return true;
    }
    if (ref[0] == '/')
    {
        return path_from(out, 0, ref);
    }

    /* Query-only references replace the query; everything else replaces
     * the last path segment. */
    q = strchr(base->path, '?');
    dir_len = q ? (size_t)(q - base->path) : strlen(base->path);
    if (ref[0] != '?')
    {
        while (dir_len > 0 && base->path[dir_len - 1] != '/')
        {
            dir_len--;
        }
    }
    /* out->path already holds the base path: keep its first dir_len bytes
     * and write ref after them. */
    return path_from(out, dir_len, ref);
}

void url_format(const struct url *u, char *buf, size_t len)
{
    bool default_port = u->port == (u->tls ? 443u : 80u);

    if (default_port)
    {
        snprintf(buf, len, "%s://%s%s", u->tls ? "https" : "http",
                 u->host, u->path);
    }
    else
    {
        snprintf(buf, len, "%s://%s:%u%s", u->tls ? "https" : "http",
                 u->host, (unsigned)u->port, u->path);
    }
}
