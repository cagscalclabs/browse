#ifndef URL_H
#define URL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define URL_HOST_MAX 64
#define URL_PATH_MAX 192
#define URL_MAX      (8 + URL_HOST_MAX + 6 + URL_PATH_MAX)

struct url
{
    bool tls;                   /* https */
    uint16_t port;
    char host[URL_HOST_MAX];    /* lowercase */
    char path[URL_PATH_MAX];    /* always starts with '/'; query kept, fragment dropped */
};

/* "example.com", "http://host:8080/a?b", "https://host/". A missing scheme
 * means http. Other schemes are rejected. */
bool url_parse(const char *text, struct url *out);

/* Resolve a Location header (absolute, scheme-relative, absolute-path or
 * relative) against base. */
bool url_resolve(const struct url *base, const char *ref, struct url *out);

/* scheme://host[:port]/path; the port is omitted when it is the default. */
void url_format(const struct url *u, char *buf, size_t len);

#endif /* URL_H */
