/* browse: a text-mode web browser for the TI-84 Plus CE on lwIP-CE.
 *
 * Fetches a page over HTTP or HTTPS (TLS 1.3), streams it through a small
 * HTML tokenizer into a compact content buffer, and lays that out and draws
 * it while it is still downloading. See README.md for the tag model. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <fileioc.h>
#include <graphx.h>
#include <lwip.h>

#include "html.h"
#include "http.h"
#include "page.h"
#include "url.h"
#include "wire.h"

#ifndef BROWSE_HOME
#define BROWSE_HOME "http://info.cern.ch/"
#endif
#ifndef BROWSE_PAGE_INITIAL
#define BROWSE_PAGE_INITIAL 4096u
#endif
#ifndef BROWSE_PAGE_MAX
#define BROWSE_PAGE_MAX 61440u
#endif

#define BROWSE_VERSION          "0.1"
#define BROWSE_USER_AGENT       "browse/" BROWSE_VERSION " (TI-84 Plus CE; lwIP-CE)"
#define BROWSE_CONNECT_TIMEOUT_MS 45000u
#define BROWSE_RX_TMP           256
#define BROWSE_READS_PER_TICK   4
#define BROWSE_LAYOUT_BUDGET    384
#define BROWSE_PAINT_MS         120u
#define BROWSE_PROGRESS_MS      300u
#define BROWSE_MAX_REDIRECTS    5
/* Pages are requested in pieces of this size (HTTP Range), so that even a
 * server sending 16 KiB TLS records sends small ones, and text shows up as
 * each piece arrives. */
#ifndef BROWSE_RANGE_SIZE
#define BROWSE_RANGE_SIZE       4096u
#endif
#define BROWSE_HISTORY          4
/* A connection left open after a page (HTTP keep-alive) is reused by the
 * next page on the same scheme, host and port. An open TLS connection holds
 * ~20 KB of lwIP heap, so it is dropped after this long unused. */
#ifndef BROWSE_KEEPALIVE_MS
#define BROWSE_KEEPALIVE_MS     20000u
#endif
#define BROWSE_CONFIG_APPVAR    "BROWSCFG"
#define BROWSE_CONFIG_VERSION   2u
#define BROWSE_SITES            5   /* recently loaded pages, kept in BROWSCFG */

enum net_phase
{
    NET_IDLE = 0,
    NET_SERVICES,       /* waiting for DHCP + DNS */
    NET_CONNECTING,     /* DNS lookup, TCP connect, TLS handshake */
    NET_RECEIVING,      /* request sent */
    NET_KEPT,           /* page done, connection kept open for the next one */
};

struct browse_state
{
    struct ui *ui;          /* lives in main()'s frame */
    struct page page;
    struct http_resp http;
    struct url url;

    struct lwip_socket *sock;
    uint8_t phase;
    bool need_send;         /* socket connected: send the request */
    bool closed;            /* peer closed or reset */
    bool sock_error;
    bool services_failed;
    bool headers_handled;
    bool status_changed;
    lwip_status_t sock_status;
    bool reused;            /* this request went out on a kept connection */
    uint32_t kept_since;    /* when the connection went idle (NET_KEPT) */
    bool kept_tls;          /* what the kept connection is connected to */
    uint16_t kept_port;
    char kept_host[URL_HOST_MAX];
    lwip_error_t err;
    uint8_t redirects;
    uint32_t body_bytes;    /* page bytes received, all pieces */
    uint32_t last_progress_ms;

    /* Range fetching */
    bool use_range;         /* still requesting pieces */
    bool reconnect_tried;   /* one reconnect allowed per piece */
    bool discard_body;      /* current reply's body isn't page content */
    uint32_t offset;        /* next page byte to request */
    uint32_t piece_bytes;   /* body bytes in the current reply */
    uint32_t doc_total;     /* page size from Content-Range, 0 = unknown */
    char validator[HTTP_VALIDATOR_MAX];     /* If-Range value */

    /* Back history (Del) */
    struct url history[BROWSE_HISTORY];
    uint8_t hist_count;
    bool has_page;          /* a page has been opened this session */

    /* Recently loaded pages live in BROWSCFG (Vars on the URL screen);
     * only the count is kept here. */
    uint8_t site_count;
    uint8_t site_recall;    /* next entry Vars puts in the address */

    char input[URL_MAX];
    uint16_t input_len;
    uint8_t input_mode;
    bool input_upper_once;

    /* The HTTP request, built and handed to lwIP (which copies it) inside
     * send_request(). Outside that call it is scratch space: two URL_MAX
     * strings for messages, links, the URL screen and the site list. */
    char req[576];
    uint8_t rx[BROWSE_RX_TMP];
};

#define SCRATCH_A(st)   ((st)->req)
#define SCRATCH_B(st)   ((st)->req + URL_MAX)
typedef char scratch_fits[(sizeof(((struct browse_state *)0)->req) >= 2u * URL_MAX) ? 1 : -1];

/* BROWSCFG layout. Version 1 was the header and url only; version 2 adds
 * the site list (most recent first). It is read and written in place by
 * offset, so no copy of it is held in memory. */
#define CFG_OFF_VERSION 4u
#define CFG_OFF_URL     5u
#define CFG_OFF_COUNT   (CFG_OFF_URL + URL_MAX)
#define CFG_OFF_SITES   (CFG_OFF_COUNT + 1u)
#define CFG_SIZE        (CFG_OFF_SITES + BROWSE_SITES * URL_MAX)
#define CFG_SITE(i)     (CFG_OFF_SITES + (size_t)(i) * URL_MAX)

/* ========================================================================
 * Saved URL and recent sites
 * ===================================================================== */

static bool cfg_header_ok(uint8_t h, uint8_t *version)
{
    char hdr[5];

    if (ti_Read(hdr, sizeof(hdr), 1, h) != 1 || memcmp(hdr, "BRWS", 4) != 0 ||
        (hdr[4] != 1 && hdr[4] != BROWSE_CONFIG_VERSION))
    {
        return false;
    }
    *version = (uint8_t)hdr[4];
    return true;
}

static bool cfg_write_at(uint8_t h, size_t off, const void *data, size_t len)
{
    return ti_Seek((int)off, SEEK_SET, h) != EOF && ti_Write(data, len, 1, h) == 1;
}

static bool cfg_read_at(uint8_t h, size_t off, void *data, size_t len)
{
    return ti_Seek((int)off, SEEK_SET, h) != EOF && ti_Read(data, len, 1, h) == 1;
}

/* Grow the AppVar to CFG_SIZE. The new bytes are copied from flash at
 * address 0: their value doesn't matter, only entries below the count are
 * ever read. */
static bool cfg_extend(uint8_t h)
{
    size_t size = ti_GetSize(h);

    if (ti_Seek(0, SEEK_END, h) == EOF)
    {
        return false;
    }
    while (size < CFG_SIZE)
    {
        size_t n = CFG_SIZE - size;

        if (n > 256u)
        {
            n = 256u;
        }
        if (ti_Write((const void *)0, n, 1, h) != 1)
        {
            return false;
        }
        size += n;
    }
    return true;
}

/* Open BROWSCFG for writing: in RAM, version 2, full size. Creates it, or
 * upgrades a version 1 file. Returns 0 if that isn't possible. */
static uint8_t cfg_open_write(void)
{
    static const char hdr[5] = { 'B', 'R', 'W', 'S', BROWSE_CONFIG_VERSION };
    const uint8_t zero = 0;
    uint8_t version;
    uint8_t h = ti_Open(BROWSE_CONFIG_APPVAR, "r+");

    if (h)
    {
        ti_SetArchiveStatus(false, h);
        if (cfg_header_ok(h, &version))
        {
            if (version == BROWSE_CONFIG_VERSION && ti_GetSize(h) >= CFG_SIZE)
            {
                return h;
            }
            if (cfg_extend(h) && cfg_write_at(h, 0, hdr, sizeof(hdr)) &&
                cfg_write_at(h, CFG_OFF_COUNT, &zero, 1))
            {
                return h;
            }
        }
        ti_Close(h);
    }
    h = ti_Open(BROWSE_CONFIG_APPVAR, "w");
    if (!h)
    {
        return 0;
    }
    if (ti_Write(hdr, sizeof(hdr), 1, h) == 1 && cfg_extend(h) &&
        cfg_write_at(h, CFG_OFF_URL, &zero, 1) &&
        cfg_write_at(h, CFG_OFF_COUNT, &zero, 1))
    {
        return h;
    }
    ti_Close(h);
    (void)ti_Delete(BROWSE_CONFIG_APPVAR);
    return 0;
}

static void config_load(struct browse_state *st)
{
    char *url = SCRATCH_A(st);
    uint8_t version;
    uint8_t count;
    uint8_t h = ti_Open(BROWSE_CONFIG_APPVAR, "r");

    if (!h)
    {
        return;
    }
    if (cfg_header_ok(h, &version) && cfg_read_at(h, CFG_OFF_URL, url, URL_MAX))
    {
        url[URL_MAX - 1] = '\0';
        if (url[0])
        {
            snprintf(st->input, sizeof(st->input), "%s", url);
        }
        if (version == BROWSE_CONFIG_VERSION && ti_GetSize(h) >= CFG_SIZE &&
            cfg_read_at(h, CFG_OFF_COUNT, &count, 1))
        {
            st->site_count = count < BROWSE_SITES ? count : BROWSE_SITES;
        }
    }
    ti_Close(h);
}

/* Save the address and archive the file. */
static void config_save(struct browse_state *st)
{
    uint8_t h = cfg_open_write();

    if (!h)
    {
        return;
    }
    (void)cfg_write_at(h, CFG_OFF_URL, st->input, URL_MAX);
    (void)cfg_write_at(h, CFG_OFF_COUNT, &st->site_count, 1);
    ti_SetArchiveStatus(true, h);
    ti_Close(h);
}

/* Recent site i into buf (URL_MAX bytes). */
static bool site_get(uint8_t i, char *buf)
{
    uint8_t h = ti_Open(BROWSE_CONFIG_APPVAR, "r");
    bool ok;

    if (!h)
    {
        return false;
    }
    ok = cfg_read_at(h, CFG_SITE(i), buf, URL_MAX);
    ti_Close(h);
    buf[URL_MAX - 1] = '\0';
    return ok && buf[0];
}

/* Move the open page's URL to the front of the site list, adding it if new
 * and dropping the oldest once the list is full. The file is left in RAM;
 * the next config_save() archives it. */
static void site_remember(struct browse_state *st)
{
    char *url = SCRATCH_A(st);
    char *entry = SCRATCH_B(st);
    uint8_t h = cfg_open_write();
    uint8_t count;
    uint8_t at;
    uint8_t i;

    if (!h)
    {
        return;
    }
    if (!cfg_read_at(h, CFG_OFF_COUNT, &count, 1) || count > BROWSE_SITES)
    {
        count = 0;
    }
    url_format(&st->url, url, URL_MAX);
    for (at = 0; at < count; at++)
    {
        if (cfg_read_at(h, CFG_SITE(at), entry, URL_MAX) &&
            strncmp(entry, url, URL_MAX) == 0)
        {
            break;
        }
    }
    if (at == count)
    {
        if (count < BROWSE_SITES)
        {
            count++;
        }
        at = (uint8_t)(count - 1u);
    }
    for (i = at; i > 0; i--)
    {
        if (!cfg_read_at(h, CFG_SITE(i - 1u), entry, URL_MAX) ||
            !cfg_write_at(h, CFG_SITE(i), entry, URL_MAX))
        {
            ti_Close(h);
            return;
        }
    }
    if (cfg_write_at(h, CFG_SITE(0), url, URL_MAX) &&
        cfg_write_at(h, CFG_OFF_COUNT, &count, 1))
    {
        st->site_count = count;
    }
    ti_Close(h);
}

/* ========================================================================
 * Status bar
 * ===================================================================== */

static void bar_state(struct browse_state *st, const char *text, uint8_t color)
{
    snprintf(st->ui->bar.state, sizeof(st->ui->bar.state), "%s", text ? text : "");
    st->ui->bar.state_color = color;
    ui_bar_draw(st->ui);
}

static void fmt_size(char *buf, size_t len, uint32_t bytes)
{
    if (bytes < 1024u)
    {
        snprintf(buf, len, "%luB", (unsigned long)bytes);
    }
    else
    {
        snprintf(buf, len, "%lu.%luK", (unsigned long)(bytes / 1024u),
                 (unsigned long)((bytes % 1024u) * 10u / 1024u));
    }
}

/* ========================================================================
 * Networking
 *
 * Same shape as irce/discord-ce: create the socket, ask its netif for
 * DHCP + DNS (+ SNTP, which TLS certificate checks want), wait for DHCP and
 * DNS, connect, and react to socket events. The difference is that the
 * main loop never blocks: the page keeps scrolling and drawing while the
 * network part advances one step per pass.
 * ===================================================================== */

static void service_cb(struct netif *netif,
                       const lwip_netif_service_event_t *ev,
                       void *arg)
{
    struct browse_state *st = (struct browse_state *)arg;

    (void)netif;
    if (!st || !ev)
    {
        return;
    }
    /* SNTP is best effort; only DHCP and DNS are required. */
    if (ev->status == LWIP_NETIF_SERVICE_FAILED &&
        (ev->service_id == LWIP_SOCKET_SVC_DHCP ||
         ev->service_id == LWIP_SOCKET_SVC_DNS))
    {
        st->services_failed = true;
    }
}

static void on_event(struct lwip_socket *sock,
                     lwip_socket_event_type_t type,
                     const void *ev_data,
                     void *arg)
{
    struct browse_state *st = (struct browse_state *)arg;

    if (type == LWIP_SOCKET_EV_STATE_CHANGE)
    {
        const lwip_socket_state_data_t *s = (const lwip_socket_state_data_t *)ev_data;

        if (!s)
        {
            return;
        }
        st->sock_status = s->current;
        st->status_changed = true;
        if (s->current == LWIP_STATUS_CONNECTED)
        {
            st->need_send = true;
        }
        else if (s->current == LWIP_STATUS_CLOSED ||
                 s->current == LWIP_STATUS_RESET)
        {
            st->closed = true;
        }
        return;
    }
    if (type == LWIP_SOCKET_EV_ERROR)
    {
        const lwip_socket_error_data_t *e = (const lwip_socket_error_data_t *)ev_data;

        st->err = e ? e->err : lwip_socket_last_error(sock);
        st->sock_error = true;
    }
}

/* hard: abort (RST) instead of a graceful close. */
static void net_close(struct browse_state *st, bool hard)
{
    struct lwip_socket *sock = st->sock;

    if (!sock)
    {
        return;
    }
    st->sock = NULL;
    st->phase = NET_IDLE;
    if (hard)
    {
        (void)lwip_socket_abort(sock);
    }
    else if (lwip_socket_is_active(sock))
    {
        uint32_t start = lwip_now_ms();

        (void)lwip_socket_close(sock);
        while (lwip_socket_is_active(sock) &&
               (uint32_t)(lwip_now_ms() - start) < 500u)
        {
            lwip_service_events();
        }
    }
    (void)lwip_socket_destroy(sock);
}

/* Stop with an explanation on the page. */
static void net_fail(struct browse_state *st, const char *msg, lwip_error_t err)
{
    if (err != LWIP_OK)
    {
        /* msg may be in scratch A. */
        char *buf = SCRATCH_B(st);

        snprintf(buf, URL_MAX, "%s (lwIP error %u)", msg, (unsigned)err);
        msg = buf;
    }
    net_close(st, true);
    html_end(&st->page.html);
    html_message(&st->page.html, msg);
    bar_state(st, "error", UI_COL_ERROR);
}

/* Ready for the next reply (new socket, or the next request on this one). */
static void response_begin(struct browse_state *st)
{
    http_begin(&st->http);
    st->headers_handled = false;
    st->discard_body = false;
    st->piece_bytes = 0;
}

static bool net_open(struct browse_state *st)
{
    lwip_error_t err;

    response_begin(st);
    st->reused = false;
    st->need_send = false;
    st->closed = false;
    st->sock_error = false;
    st->services_failed = false;
    st->status_changed = false;
    st->sock_status = LWIP_STATUS_INIT;
    st->err = LWIP_OK;
    st->last_progress_ms = 0;
    st->ui->bar.use_tls = st->url.tls;
    st->ui->bar.show_badge = true;

    st->sock = lwip_socket_create(st->url.tls ? LWIP_SOCKET_ALTCP_TLS : LWIP_SOCKET_TCP,
                                  LWIP_NETIF_EXT, NULL, BROWSE_CONNECT_TIMEOUT_MS);
    if (!st->sock)
    {
        net_fail(st, "Out of memory: couldn't open a socket.", LWIP_OK);
        return false;
    }
    lwip_socket_on_event(st->sock, LWIP_SOCKET_EVENTF_ALL, on_event, st);

    err = lwip_netif_request_services(lwip_socket_get_netif(st->sock),
                                      LWIP_SOCKET_SVC_DHCP |
                                      LWIP_SOCKET_SVC_DNS  |
                                      LWIP_SOCKET_SVC_SNTP,
                                      BROWSE_CONNECT_TIMEOUT_MS,
                                      service_cb, st);
    if (err != LWIP_OK)
    {
        net_fail(st, "Network services unavailable.", err);
        return false;
    }
    st->phase = NET_SERVICES;
    bar_state(st, "network", UI_COL_DIM);
    return true;
}

/* A socket is open and a page is loading on it (not just kept idle). */
static bool net_busy(const struct browse_state *st)
{
    return st->sock && st->phase != NET_KEPT;
}

/* Abort a page that is loading; a kept idle connection stays. */
static void net_stop_loading(struct browse_state *st)
{
    if (net_busy(st))
    {
        net_close(st, true);
    }
}

/* Start fetching st->url: on the kept connection if it goes to the same
 * place and is still up, otherwise on a new one. */
static void net_start(struct browse_state *st)
{
    if (st->sock && st->phase == NET_KEPT && !st->closed && !st->sock_error &&
        lwip_socket_is_active(st->sock) &&
        st->kept_tls == st->url.tls && st->kept_port == st->url.port &&
        strcmp(st->kept_host, st->url.host) == 0)
    {
        response_begin(st);
        st->reused = true;
        st->need_send = true;           /* NET_CONNECTING sends it */
        st->last_progress_ms = 0;
        st->phase = NET_CONNECTING;
        st->ui->bar.use_tls = st->url.tls;
        st->ui->bar.show_badge = true;
        return;
    }
    net_close(st, true);
    (void)net_open(st);
}

/* Drop a kept connection once the server closes it, sends something
 * unasked, or it has sat unused for BROWSE_KEEPALIVE_MS. */
static void net_kept_check(struct browse_state *st)
{
    if (!st->sock || st->phase != NET_KEPT)
    {
        return;
    }
    if (st->closed || st->sock_error || lwip_socket_available(st->sock) ||
        (uint32_t)(lwip_now_ms() - st->kept_since) >= BROWSE_KEEPALIVE_MS)
    {
        net_close(st, true);
    }
}

static bool send_request(struct browse_state *st)
{
    char hostport[URL_HOST_MAX + 7];
    char range[112] = "";
    lwip_error_t err;
    int n;

    if (st->use_range)
    {
        int k = snprintf(range, sizeof(range), "Range: bytes=%lu-%lu\r\n",
                         (unsigned long)st->offset,
                         (unsigned long)(st->offset + BROWSE_RANGE_SIZE - 1u));

        /* If the page changed since the first piece, If-Range makes the
         * server send the whole new page (200) instead of a piece of it. */
        if (st->offset && st->validator[0] && k > 0)
        {
            snprintf(range + k, sizeof(range) - (size_t)k, "If-Range: %s\r\n",
                     st->validator);
        }
    }

    if (st->url.port == (st->url.tls ? 443u : 80u))
    {
        snprintf(hostport, sizeof(hostport), "%s", st->url.host);
    }
    else
    {
        snprintf(hostport, sizeof(hostport), "%s:%u", st->url.host,
                 (unsigned)st->url.port);
    }
    n = snprintf(st->req, sizeof(st->req),
                 "GET %s HTTP/1.1\r\n"
                 "Host: %s\r\n"
                 "User-Agent: " BROWSE_USER_AGENT "\r\n"
                 "Accept: text/html,text/plain;q=0.9,*/*;q=0.1\r\n"
                 "Accept-Encoding: identity\r\n"
                 "%s"
                 "Connection: keep-alive\r\n"
                 "\r\n",
                 st->url.path, hostport, range);
    if (n < 0 || (size_t)n >= sizeof(st->req))
    {
        net_fail(st, "That URL is too long.", LWIP_OK);
        return false;
    }
    err = lwip_socket_write(st->sock, (const uint8_t *)st->req, (size_t)n);
    if (err != LWIP_OK)
    {
        net_fail(st, "Couldn't send the request.", err);
        return false;
    }
    return true;
}

static void on_body(void *ctx, const uint8_t *data, size_t len)
{
    struct browse_state *st = (struct browse_state *)ctx;

    if (st->discard_body)
    {
        return;
    }
    st->piece_bytes += (uint32_t)len;
    st->body_bytes += (uint32_t)len;
    html_feed(&st->page.html, data, len);
}

/* Drop the connection and open a new one; the next request continues at
 * st->offset. The page and parser keep their state. */
static void reconnect(struct browse_state *st)
{
    net_close(st, true);
    (void)net_open(st);
}

/* Restart the fetch from scratch without Range. */
static void refetch_whole(struct browse_state *st)
{
    page_reset(&st->page);
    st->use_range = false;
    st->offset = 0;
    st->body_bytes = 0;
    st->doc_total = 0;
    reconnect(st);
}

static void finish(struct browse_state *st, bool truncated);
static void history_push(struct browse_state *st, const struct url *u);

/* Point st->url at ref, resolved against it. The result goes through a
 * short-lived copy so st->url is untouched if ref can't be opened. With
 * remember, the current page goes on the back history first. */
static bool go_to(struct browse_state *st, const char *ref, bool remember)
{
    struct url *next = (struct url *)mem_request(sizeof(*next));
    bool ok = next && url_resolve(&st->url, ref, next);

    if (ok)
    {
        if (remember)
        {
            history_push(st, &st->url);
        }
        st->url = *next;
    }
    if (next)
    {
        mem_release(next);
    }
    return ok;
}

/* Returns false if the socket was closed or replaced (redirect, error). */
static bool on_headers(struct browse_state *st)
{
    struct http_resp *h = &st->http;

    if (st->offset > 0)
    {
        /* A later piece. */
        if (h->status == 206)
        {
            if (!h->has_range || h->range_start != st->offset)
            {
                net_fail(st, "The server sent the wrong part of the page.", LWIP_OK);
                return false;
            }
            return true;
        }
        if (h->status == 416)
        {
            /* Asked past the end (page size was a multiple of the piece
             * size and unknown): the page is complete. */
            st->discard_body = true;
            return true;
        }
        if (h->status != 200)
        {
            char *msg = SCRATCH_A(st);

            snprintf(msg, URL_MAX, "The server stopped sending the page (HTTP %u).",
                     (unsigned)h->status);
            net_fail(st, msg, LWIP_OK);
            return false;
        }
        /* 200: the page changed since the first piece (If-Range), or the
         * server stopped honouring ranges. This reply is the whole page:
         * start over with it. */
        page_reset(&st->page);
        st->use_range = false;
        st->offset = 0;
        st->body_bytes = 0;
        st->piece_bytes = 0;
        st->doc_total = 0;
    }

    if (h->status >= 300 && h->status < 400 && h->location[0])
    {
        if (st->redirects >= BROWSE_MAX_REDIRECTS)
        {
            net_fail(st, "Too many redirects.", LWIP_OK);
            return false;
        }
        if (!go_to(st, h->location, false))
        {
            char *msg = SCRATCH_A(st);

            snprintf(msg, URL_MAX, "Redirected somewhere browse can't open: %s",
                     h->location);
            net_fail(st, msg, LWIP_OK);
            return false;
        }
        st->redirects++;
        net_close(st, true);
        snprintf(st->ui->bar.title, sizeof(st->ui->bar.title), "%s", st->url.host);
        (void)net_open(st);
        return false;
    }
    if (h->encoded)
    {
        net_fail(st, "The server sent a compressed page, which browse can't read.",
                 LWIP_OK);
        return false;
    }
    if (h->ctype == HTTP_CT_OTHER)
    {
        char *msg = SCRATCH_A(st);

        snprintf(msg, URL_MAX, "browse only shows HTML and text (this is %s).",
                 h->ctype_name);
        net_fail(st, msg, LWIP_OK);
        return false;
    }
    if (h->status == 416 && st->use_range)
    {
        /* Can't serve even the first piece (an empty page, or a server
         * confused by Range): ask again without it. */
        refetch_whole(st);
        return false;
    }

    if (h->status == 206 && st->use_range)
    {
        if (!h->has_range || h->range_start != 0)
        {
            refetch_whole(st);
            return false;
        }
        st->doc_total = h->range_total_known ? h->range_total : 0;
        /* If-Range needs a strong ETag, or else the date. */
        if (h->etag[0] && !(h->etag[0] == 'W' && h->etag[1] == '/'))
        {
            snprintf(st->validator, sizeof(st->validator), "%s", h->etag);
        }
        else
        {
            snprintf(st->validator, sizeof(st->validator), "%s", h->last_modified);
        }
    }
    else
    {
        /* 200, or an error page: the whole page comes in this reply. */
        st->use_range = false;
    }

    if (h->ctype == HTTP_CT_TEXT)
    {
        html_begin(&st->page.html, &st->page.cb, true);
    }
    return true;
}

/* The current reply is complete: ask for the next piece, or finish. */
static void piece_done(struct browse_state *st)
{
    struct http_resp *h = &st->http;
    bool more;

    if (!st->use_range || h->status != 206)
    {
        finish(st, false);
        return;
    }
    st->offset = h->range_end + 1u;
    st->reconnect_tried = false;
    if (st->doc_total)
    {
        more = st->offset < st->doc_total;
    }
    else
    {
        more = h->range_end - h->range_start + 1u >= BROWSE_RANGE_SIZE;
    }
    if (!more)
    {
        finish(st, false);
        return;
    }
    if (page_full(&st->page))
    {
        finish(st, true);
        return;
    }
    if (h->conn_close || st->closed || st->sock_error)
    {
        reconnect(st);
        return;
    }
    response_begin(st);
    (void)send_request(st);
}

static bool feed(struct browse_state *st, const uint8_t *data, size_t len)
{
    size_t off = 0;

    while (off < len)
    {
        size_t used = http_feed(&st->http, data + off, len - off, on_body, st);

        off += used;
        if (st->http.state == HTTP_ST_ERROR)
        {
            net_fail(st, "The server's reply wasn't HTTP.", LWIP_OK);
            return false;
        }
        if (st->http.headers_done && !st->headers_handled)
        {
            st->headers_handled = true;
            if (!on_headers(st))
            {
                return false;
            }
        }
        if (used == 0)
        {
            break;
        }
    }
    return true;
}

static void finish(struct browse_state *st, bool truncated)
{
    char size[12];
    char state[20];
    uint8_t color = UI_COL_DIM;

    html_end(&st->page.html);
    if (!truncated && st->sock && st->http.state == HTTP_ST_DONE &&
        !st->http.conn_close && !st->closed && !st->sock_error)
    {
        /* The reply ended cleanly and the server keeps the connection:
         * hold it for the next page on this host. */
        st->phase = NET_KEPT;
        st->kept_since = lwip_now_ms();
        st->kept_tls = st->url.tls;
        st->kept_port = st->url.port;
        snprintf(st->kept_host, sizeof(st->kept_host), "%s", st->url.host);
    }
    else
    {
        net_close(st, truncated);
    }
    fmt_size(size, sizeof(size), st->body_bytes);
    if (truncated)
    {
        /* The buffer is full, so this can't go on the page itself. */
        snprintf(state, sizeof(state), "cut at %s", size);
        color = UI_COL_YELLOW;
    }
    else if (st->http.status >= 400 && st->http.status != 416)
    {
        snprintf(state, sizeof(state), "HTTP %u", (unsigned)st->http.status);
        color = UI_COL_ERROR;
    }
    else
    {
        snprintf(state, sizeof(state), "%s", size);
    }
    if (st->http.status < 400 || st->http.status == 416)
    {
        site_remember(st);
    }
    bar_state(st, state, color);
}

static void receive(struct browse_state *st)
{
    uint8_t reads;

    for (reads = 0; reads < BROWSE_READS_PER_TICK; reads++)
    {
        size_t got;

        if (!lwip_socket_available(st->sock))
        {
            break;
        }
        got = lwip_socket_read(st->sock, st->rx, sizeof(st->rx));
        if (!got)
        {
            break;
        }
        if (!feed(st, st->rx, got))
        {
            return;
        }
        if (page_full(&st->page))
        {
            finish(st, true);
            return;
        }
        if (st->http.state == HTTP_ST_DONE)
        {
            piece_done(st);
            return;
        }
    }

    if (lwip_socket_available(st->sock))
    {
        return;     /* more to read next pass */
    }
    if (st->closed || st->sock_error)
    {
        if (st->headers_handled && st->http.state == HTTP_ST_BODY &&
            !st->http.has_length && !st->sock_error)
        {
            finish(st, false);      /* body delimited by the close */
        }
        else if (!st->headers_handled && (st->offset > 0 || st->reused) &&
                 !st->reconnect_tried)
        {
            /* A kept-alive connection closed just as we asked for the next
             * piece or page: try once more on a fresh one. */
            st->reconnect_tried = true;
            reconnect(st);
        }
        else if (!st->headers_handled)
        {
            net_fail(st, "The server closed the connection without replying.",
                     st->sock_error ? st->err : LWIP_OK);
        }
        else
        {
            net_fail(st, "The connection dropped before the page finished.",
                     st->sock_error ? st->err : LWIP_OK);
        }
        return;
    }

    if (st->headers_handled &&
        (uint32_t)(lwip_now_ms() - st->last_progress_ms) >= BROWSE_PROGRESS_MS)
    {
        char size[12];

        st->last_progress_ms = lwip_now_ms();
        fmt_size(size, sizeof(size), st->body_bytes);
        if (st->doc_total)
        {
            char total[12];
            char both[20];

            fmt_size(total, sizeof(total), st->doc_total);
            snprintf(both, sizeof(both), "%s/%s", size, total);
            bar_state(st, both, UI_COL_GREEN);
        }
        else
        {
            bar_state(st, size, UI_COL_GREEN);
        }
    }
}

static void net_pump(struct browse_state *st)
{
    lwip_error_t err;

    if (!st->sock)
    {
        return;
    }
    if (st->status_changed)
    {
        st->status_changed = false;
        if (!st->headers_handled)
        {
            bar_state(st, ui_socket_status_name(st->sock_status), UI_COL_DIM);
        }
    }

    switch (st->phase)
    {
    case NET_SERVICES:
        if (st->services_failed)
        {
            net_fail(st, "Network setup failed (DHCP or DNS).", LWIP_ERR_SERVICES);
            return;
        }
        if (st->sock_error)
        {
            net_fail(st, "Network error.", st->err);
            return;
        }
        if (!lwip_are_services_ready(lwip_socket_get_netif(st->sock),
                                     LWIP_SOCKET_SVC_DHCP | LWIP_SOCKET_SVC_DNS))
        {
            return;
        }
        err = lwip_socket_connect(st->sock, st->url.host, st->url.port);
        if (err != LWIP_OK)
        {
            net_fail(st, "Couldn't start the connection.", err);
            return;
        }
        st->phase = NET_CONNECTING;
        return;

    case NET_CONNECTING:
        if (st->need_send && st->reused && (st->closed || st->sock_error))
        {
            /* The kept connection died before we could use it. */
            st->reconnect_tried = true;
            reconnect(st);
            return;
        }
        if (st->need_send)
        {
            st->need_send = false;
            if (!send_request(st))
            {
                return;
            }
            st->phase = NET_RECEIVING;
            bar_state(st, "sent", UI_COL_DIM);
        }
        else if (st->sock_error || st->closed)
        {
            net_fail(st, st->url.tls ? "Couldn't connect (DNS, TCP or TLS failed)."
                                     : "Couldn't connect (DNS or TCP failed).",
                     st->err);
        }
        return;

    case NET_RECEIVING:
        receive(st);
        return;

    case NET_KEPT:
        net_kept_check(st);
        return;

    default:
        return;
    }
}

/* ========================================================================
 * Page view
 * ===================================================================== */

enum page_view_result
{
    PV_URL_SCREEN = 0,  /* back to the URL screen */
    PV_FOLLOW,          /* st->url changed (link or back): open it */
};

/* Remember u for Del (back); the oldest entry drops off when full. */
static void history_push(struct browse_state *st, const struct url *u)
{
    if (st->hist_count == BROWSE_HISTORY)
    {
        memmove(&st->history[0], &st->history[1],
                (BROWSE_HISTORY - 1u) * sizeof(st->history[0]));
        st->hist_count--;
    }
    st->history[st->hist_count++] = *u;
}

static uint8_t page_view(struct browse_state *st)
{
    uint32_t last_paint = 0;

    page_reset(&st->page);
    st->has_page = true;
    st->redirects = 0;
    st->use_range = true;
    st->reconnect_tried = false;
    st->offset = 0;
    st->body_bytes = 0;
    st->doc_total = 0;
    st->validator[0] = '\0';
    snprintf(st->ui->bar.title, sizeof(st->ui->bar.title), "%s", st->url.host);
    st->ui->bar.state[0] = '\0';
    ui_bar_draw(st->ui);
    page_paint(&st->page);
    net_start(st);

    for (;;)
    {
        uint8_t key;
        uint32_t now;

        lwip_service_events();
        key = os_GetCSC();

        net_pump(st);
        /* lwIP may have moved variables; nothing below runs it again
         * before the next pass. */
        content_sync(&st->page.cb);
        (void)page_layout_step(&st->page, BROWSE_LAYOUT_BUDGET);

        if (st->page.html.title_changed)
        {
            st->page.html.title_changed = false;
            if (st->page.html.title[0])
            {
                snprintf(st->ui->bar.title, sizeof(st->ui->bar.title), "%s", st->page.html.title);
                ui_bar_draw(st->ui);
            }
        }

        /* While loading, repaint at most every BROWSE_PAINT_MS so the
         * network and parser get most of the time. */
        now = lwip_now_ms();
        if (page_needs_paint(&st->page) &&
            (!net_busy(st) || st->page.repaint_all ||
             (uint32_t)(now - last_paint) >= BROWSE_PAINT_MS))
        {
            page_paint(&st->page);
            ui_draw_mem_stats(st->ui);
            last_paint = now;
        }

        if (ui_mem_stats_tick(st->ui, key))
        {
            page_invalidate(&st->page);
        }

        switch (key)
        {
        case sk_Clear:
            if (net_busy(st))
            {
                net_close(st, true);
                html_end(&st->page.html);
                bar_state(st, "stopped", UI_COL_YELLOW);
                break;
            }
            if (page_link_selected(&st->page))
            {
                page_link_clear(&st->page);
                break;
            }
            return PV_URL_SCREEN;
        case sk_Enter:
            if (page_link_selected(&st->page))
            {
                char *href = SCRATCH_B(st);

                if (page_link_href(&st->page, href, HTML_HREF_MAX) &&
                    go_to(st, href, true))
                {
                    net_stop_loading(st);
                    return PV_FOLLOW;
                }
                bar_state(st, "can't open link", UI_COL_ERROR);
                break;
            }
            net_stop_loading(st);
            return PV_URL_SCREEN;
        case sk_Del:
            if (st->hist_count)
            {
                st->url = st->history[--st->hist_count];
                net_stop_loading(st);
                return PV_FOLLOW;
            }
            break;
        case sk_Yequ:
            /* No earlier link on screen: go up a screen to find one. */
            if (!page_link_step(&st->page, -1))
            {
                page_scroll(&st->page, -(long)(PAGE_ROWS - 1));
            }
            break;
        case sk_Graph:
            if (!page_link_step(&st->page, 1))
            {
                page_scroll(&st->page, PAGE_ROWS - 1);
            }
            break;
        case sk_Down:
            page_scroll(&st->page, 1);
            ui_draw_mem_stats(st->ui);
            break;
        case sk_Up:
            page_scroll(&st->page, -1);
            ui_draw_mem_stats(st->ui);
            break;
        case sk_Right:
            page_scroll(&st->page, PAGE_ROWS - 1);
            break;
        case sk_Left:
            page_scroll(&st->page, -(long)(PAGE_ROWS - 1));
            break;
        default:
            break;
        }
    }
}

/* ========================================================================
 * URL screen
 * ===================================================================== */

static const char *input_mode_name(const struct browse_state *st)
{
    if (st->input_upper_once)
    {
        return "Abc";
    }
    switch (st->input_mode)
    {
    case UI_INPUT_UPPER:   return "ABC";
    case UI_INPUT_NUMERIC: return "123";
    default:               return "abc";
    }
}

static void url_screen_draw(struct browse_state *st, const char *error)
{
    char *shown = SCRATCH_A(st);
    char mode[24];

    ui_clear(st->ui);
    ui_line_color(st->ui, "Go to:", UI_COL_DIM);
    snprintf(shown, 2u * URL_MAX, "%s_", st->input);
    ui_line_wrapped(st->ui, shown, UI_COL_TEXT);
    ui_line(st->ui, "");
    if (error && error[0])
    {
        ui_line_color(st->ui, error, UI_COL_ERROR);
        ui_line(st->ui, "");
    }
    snprintf(mode, sizeof(mode), "typing: %s", input_mode_name(st));
    ui_line_color(st->ui, mode, UI_COL_SYSTEM);
    ui_line_color(st->ui, "enter: go   clear: erase, then quit", UI_COL_DIM);
    ui_line_color(st->ui, st->site_count ? "vars: recent sites"
                                           : "vars: recent sites (none yet)",
                            UI_COL_DIM);
    ui_line_color(st->ui, "alpha: abc/ABC/123   x,t,0,n: one capital", UI_COL_DIM);
    ui_line_color(st->ui, "y= https://  window http://  zoom www.", UI_COL_DIM);
    ui_line_color(st->ui, "trace .com  graph /", UI_COL_DIM);
    ui_line(st->ui, "");
    ui_line_color(st->ui, "On a page:", UI_COL_DIM);
    ui_line_color(st->ui, "up/down: line   left/right: screen", UI_COL_DIM);
    ui_line_color(st->ui, "y= / graph: previous / next link", UI_COL_DIM);
    ui_line_color(st->ui, "enter: open link (none: new URL)", UI_COL_DIM);
    ui_line_color(st->ui, "del: back   clear: stop, unselect, exit", UI_COL_DIM);
    ui_line_color(st->ui, "stat: memory use", UI_COL_DIM);
    ui_draw_mem_stats(st->ui);
}

static void input_append(struct browse_state *st, const char *text)
{
    while (*text && st->input_len + 1u < sizeof(st->input))
    {
        st->input[st->input_len++] = *text++;
    }
    st->input[st->input_len] = '\0';
}

/* Returns true with st->url set to go, false to quit. */
static bool url_screen(struct browse_state *st)
{
    const char *error = NULL;
    bool redraw = true;

    st->input_len = (uint16_t)strlen(st->input);
    st->site_recall = 0;
    snprintf(st->ui->bar.title, sizeof(st->ui->bar.title), "browse " BROWSE_VERSION);
    st->ui->bar.state[0] = '\0';
    st->ui->bar.show_badge = false;

    for (;;)
    {
        uint8_t key;

        if (redraw)
        {
            url_screen_draw(st, error);
            redraw = false;
        }
        lwip_service_events();
        net_kept_check(st);
        key = os_GetCSC();
        if (ui_mem_stats_tick(st->ui, key))
        {
            redraw = true;
        }
        if (!key)
        {
            continue;
        }
        if (key != sk_Vars && st->ui->bar.state[0])
        {
            st->ui->bar.state[0] = '\0';     /* "recent n/m" is stale once edited */
            redraw = true;
        }

        switch (key)
        {
        case sk_Clear:
            if (st->input_len)
            {
                st->input_len = 0;
                st->input[0] = '\0';
                error = NULL;
                redraw = true;
                break;
            }
            return false;
        case sk_Enter:
        {
            struct url *typed;

            if (!st->input_len)
            {
                break;
            }
            /* Parse into a short-lived copy so a bad address leaves st->url
             * (and the way back) as it was. */
            typed = (struct url *)mem_request(sizeof(*typed));
            if (!typed)
            {
                error = "Out of memory.";
                redraw = true;
                break;
            }
            if (!url_parse(st->input, typed))
            {
                mem_release(typed);
                error = "Not an http:// or https:// address.";
                redraw = true;
                break;
            }
            /* Typing a new address still leaves a way back with Del. */
            if (st->has_page)
            {
                history_push(st, &st->url);
            }
            st->url = *typed;
            mem_release(typed);
            config_save(st);
            return true;
        }
        case sk_Alpha:
            st->input_mode = (uint8_t)((st->input_mode + 1u) % 3u);
            st->input_upper_once = false;
            redraw = true;
            break;
        case sk_GraphVar:
            st->input_upper_once = true;
            redraw = true;
            break;
        case sk_Vars:
            /* Cycle the recent sites into the address, newest first. */
            if (st->site_count)
            {
                if (st->site_recall >= st->site_count)
                {
                    st->site_recall = 0;
                }
                if (!site_get(st->site_recall, st->input))
                {
                    st->input[0] = '\0';
                }
                st->input_len = (uint16_t)strlen(st->input);
                snprintf(st->ui->bar.state, sizeof(st->ui->bar.state), "recent %u/%u",
                         (unsigned)st->site_recall + 1u,
                         (unsigned)st->site_count);
                st->ui->bar.state_color = UI_COL_DIM;
                st->site_recall = (uint8_t)((st->site_recall + 1u) % st->site_count);
                error = NULL;
                redraw = true;
            }
            break;
        case sk_Del:
            if (st->input_len)
            {
                st->input[--st->input_len] = '\0';
                redraw = true;
            }
            break;
        case sk_Yequ:   input_append(st, "https://"); redraw = true; break;
        case sk_Window: input_append(st, "http://");  redraw = true; break;
        case sk_Zoom:   input_append(st, "www.");     redraw = true; break;
        case sk_Trace:  input_append(st, ".com");     redraw = true; break;
        case sk_Graph:  input_append(st, "/");        redraw = true; break;
        default:
        {
            uint8_t mode = st->input_upper_once ? (uint8_t)UI_INPUT_UPPER
                                                : st->input_mode;
            char c = key_to_char(key, mode);

            if (c)
            {
                char s[2] = { c, '\0' };

                st->input_upper_once = false;
                input_append(st, s);
                error = NULL;
                redraw = true;
            }
            break;
        }
        }
    }
}

/* ========================================================================
 * main
 * ===================================================================== */

int main(void)
{
    struct ui ui_state;
    struct ui *ui = &ui_state;
    struct browse_state *st;

    memset(ui, 0, sizeof(*ui));

    ui_gfx_start(ui);
    snprintf(ui->bar.title, sizeof(ui->bar.title), "browse " BROWSE_VERSION);
    ui_show(ui, "Starting lwIP...", NULL);
    if (!lwip_start())
    {
        char e[24];

        /* last_error 3: the heap is under lwIP's 24 KB TLS floor. */
        snprintf(e, sizeof(e), "start error %u/%u", (unsigned)lwip_get_start_errno(),
                 (unsigned)lwip_start_last_error());
        ui_show_and_wait(ui, "lwIP failed to start", e);
        ui_gfx_stop(ui);
        return 1;
    }
    ui->stack_running = true;

    st = (struct browse_state *)mem_request(sizeof(*st));
    if (!st)
    {
        ui_show_and_wait(ui, "Out of memory", NULL);
        return ui_finish(ui, 1);
    }
    memset(st, 0, sizeof(*st));
    st->ui = ui;
    if (!page_init(&st->page, BROWSE_PAGE_INITIAL, BROWSE_PAGE_MAX))
    {
        ui_show_and_wait(ui, "Out of memory", "(page buffer)");
        mem_release(st);
        return ui_finish(ui, 1);
    }
    snprintf(st->input, sizeof(st->input), "%s", BROWSE_HOME);
    config_load(st);

    ui_show(ui, "Bringing the network up...",
                      "Connect an Ethernet adapter or bridge.");
    if (!lwip_network_up())
    {
        switch (lwip_start_last_error())
        {
        case 1:  ui_show_and_wait(ui, "Network failed", "start init"); break;
        case 2:  ui_show_and_wait(ui, "Network failed", "start usb");  break;
        default: ui_show_and_wait(ui, "Network failed", "start");      break;
        }
        page_free(&st->page);
        mem_release(st);
        return ui_finish(ui, 1);
    }

    while (url_screen(st))
    {
        /* Links and Del change st->url and come back here to open it. */
        while (page_view(st) == PV_FOLLOW)
        {
        }
        /* Come back to the URL screen on the page that was open, which
         * may differ from what was typed after redirects. */
        url_format(&st->url, st->input, sizeof(st->input));
        config_save(st);    /* keep the site list if the calculator resets */
    }

    net_close(st, true);    /* a kept connection */
    config_save(st);
    page_free(&st->page);
    mem_release(st);
    return ui_finish(ui, 0);
}
