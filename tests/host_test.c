/* Host-side tests for the platform-neutral parts of the browser:
 * the HTML tokenizer/content buffer, the HTTP response reader, and URLs.
 *
 *   make host-test
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "html.h"
#include "http.h"
#include "url.h"

static int failures;

static void check_str(const char *what, const char *got, const char *want)
{
    if (strcmp(got, want) != 0)
    {
        printf("FAIL %s\n  got:  %s\n  want: %s\n", what, got, want);
        failures++;
    }
}

static void check_int(const char *what, long got, long want)
{
    if (got != want)
    {
        printf("FAIL %s: got %ld want %ld\n", what, got, want);
        failures++;
    }
}

/* Render the content buffer as readable text: codes in braces. */
static void dump(const struct content *cb, char *out, size_t cap)
{
    size_t i, n = 0;

    out[0] = '\0';
    for (i = 0; i < cb->len && n + 8 < cap; i++)
    {
        unsigned char c = (unsigned char)cb->buf[i];

        switch (c)
        {
        case CB_LINE: n += (size_t)snprintf(out + n, cap - n, "{L}"); break;
        case CB_PARA: n += (size_t)snprintf(out + n, cap - n, "{P}"); break;
        case CB_BR:   n += (size_t)snprintf(out + n, cap - n, "{BR}"); break;
        case CB_HR:   n += (size_t)snprintf(out + n, cap - n, "{HR}"); break;
        case CB_LINK_END: n += (size_t)snprintf(out + n, cap - n, "{/A}"); break;
        case CB_LINK:
        {
            size_t start = ++i;
            while (i < cb->len && cb->buf[i]) i++;
            n += (size_t)snprintf(out + n, cap - n, "{A:%.*s}", (int)(i - start), cb->buf + start);
            break;
        }
        case CB_STYLE:
        {
            unsigned s = i + 1 < cb->len ? (unsigned char)cb->buf[++i] : 0;
            n += (size_t)snprintf(out + n, cap - n, "{s%u%s}", s & ST_MASK,
                                  (s & ST_PRE) ? "p" : "");
            break;
        }
        default:
            out[n++] = (char)c;
            out[n] = '\0';
            break;
        }
    }
}

/* Parse html whole and byte-by-byte; both must give `want`. */
static void html_case(const char *name, const char *html, const char *want,
                      const char *want_title)
{
    char got[2048];
    int pass;

    for (pass = 0; pass < 2; pass++)
    {
        struct content cb;
        struct html_parser p;
        char label[96];
        size_t len = strlen(html);

        content_init(&cb, 16, 4096);
        html_begin(&p, &cb, false);
        if (pass == 0)
        {
            html_feed(&p, (const uint8_t *)html, len);
        }
        else
        {
            size_t i;
            for (i = 0; i < len; i++)
            {
                html_feed(&p, (const uint8_t *)html + i, 1);
            }
        }
        html_end(&p);
        dump(&cb, got, sizeof(got));
        snprintf(label, sizeof(label), "html %s (%s)", name,
                 pass ? "bytewise" : "whole");
        check_str(label, got, want);
        if (want_title)
        {
            snprintf(label, sizeof(label), "html %s title", name);
            check_str(label, p.title, want_title);
        }
        content_free(&cb);
    }
}

static void test_html(void)
{
    size_t i;

    for (i = 1; i < html_tag_count(); i++)
    {
        if (strcmp(html_tag_name(i - 1), html_tag_name(i)) >= 0)
        {
            printf("FAIL tag table not sorted at %s / %s\n",
                   html_tag_name(i - 1), html_tag_name(i));
            failures++;
        }
    }

    html_case("document",
              "<!DOCTYPE html><html><head><title> Hi \n there </title>"
              "<meta charset=utf-8><style>p { color: red }</style></head>"
              "<body><h1>Head</h1><p>Hello <b>world</b>!</p></body></html>",
              "{P}{s1}Head{s0}{P}Hello{s5} world{s0}!{P}",
              "Hi there");

    html_case("script skipped",
              "<p>a</p><script>if (a<b) x='</div>';</script ><p>b</p>",
              "{P}a{P}b{P}", NULL);

    html_case("entities",
              "&amp; &lt;b&gt; &copy; &#65;&#x42; &bogus; AT&T x&nbsp;&nbsp;y",
              "& <b> (c) AB &bogus; AT&T x  y", NULL);

    html_case("utf8",
              "caf\xc3\xa9 \xe2\x80\x94 \xe2\x80\x9cq\xe2\x80\x9d \xe4\xb8\xad",
              "cafe - \"q\" ?", NULL);

    html_case("pre",
              "<p>x</p><pre>\n  a\n\tb</pre>after",
              "{P}x{P}{s3p}  a{BR}    b{s0}{P}after", NULL);

    html_case("attributes ignored",
              "<a href=\"x>y\" title='z > w' data-x=1>link</a> <img src=a.png alt=\"pic\">end",
              "{s2}{A:x>y}link{/A}{s0} end", NULL);

    html_case("link in text",
              "<p>see <a href=\"/a?x=1&amp;y=2\">this page</a> now</p>",
              "{P}see{s2} {A:/a?x=1&y=2}this page{/A}{s0} now{P}", NULL);

    html_case("icon-only link dropped",
              "<a href=\"x\"><img src=i.png></a>text",
              "{s0}text", NULL);

    html_case("non-http links are plain text",
              "<a href=\"#top\">top</a>|<a href=\"javascript:x()\">js</a>|"
              "<a href=mailto:a@b>m</a>|<a>none</a>",
              "{s2}top{s0}|{s2}js{s0}|{s2}m{s0}|{s2}none{s0}", NULL);

    html_case("unquoted, valueless, uppercase",
              "<a download href=/f.txt>f</a> <A TITLE=x HREF='HTTP://X.COM/'>x</A>",
              "{s2}{A:/f.txt}f{/A}{s2} {A:HTTP://X.COM/}x{/A}{s0}", NULL);

    html_case("href only on a",
              "<link href=\"x\"><div href=y>t</div>",
              "{L}t{L}", NULL);

    html_case("unclosed a ends at next a",
              "<a href=1>one<a href=2>two</a>",
              "{s2}{A:1}one{/A}{s2}{A:2}two{/A}{s0}", NULL);

    html_case("comments and declarations",
              "x<!-- <p>no</p> -- -->y<!DOCTYPE html>z<?xml v?>w",
              "xyzw", NULL);

    html_case("whitespace collapse",
              "  one \n\t two   <span> three </span>  four  ",
              "one two three four", NULL);

    html_case("lists br hr",
              "<ul><li>one</li><li>two<br>2b</li></ul><hr/>tail",
              "{P}* one{L}* two{BR}2b{P}{HR}tail", NULL);

    html_case("tree-enter blocks",
              "<div>a</div><div><section>b</section></div>c",
              "{L}a{L}b{L}c", NULL);

    html_case("unknown tags pass text",
              "<my-widget>text</my-widget> <x>more</x>",
              "text more", NULL);

    html_case("ignored containers",
              "<svg/>A<svg><text>no</text></svg>B<video><p>no</p></video>C"
              "<select><option>no</select>D",
              "ABCD", NULL);

    html_case("not a closing tag",
              "<script>a</scripts>b</script>c",
              "c", NULL);

    html_case("stray lt",
              "a < b and 1<2",
              "a < b and 1<2", NULL);

    html_case("table cells",
              "<table><tr><th>K</th><td>V</td></tr><tr><td>1</td><td>2</td></tr></table>",
              "{L}{s5}K{s0} V{L}1 2{L}", NULL);

    html_case("unclosed inline inside block",
              "<p><b>bold<p>next",
              "{P}{s5}bold{P}next", NULL);
}

static void test_plain(void)
{
    struct content cb;
    struct html_parser p;
    char got[256];
    const char *text = "a <b>\n  indented\n";

    content_init(&cb, 16, 1024);
    html_begin(&p, &cb, true);
    html_feed(&p, (const uint8_t *)text, strlen(text));
    html_end(&p);
    dump(&cb, got, sizeof(got));
    check_str("text/plain", got, "{s0p}a <b>{BR}  indented{BR}");
    content_free(&cb);
}

static void test_full(void)
{
    struct content cb;
    struct html_parser p;
    const char *html = "<p>aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa</p>";

    content_init(&cb, 8, 20);
    html_begin(&p, &cb, false);
    html_feed(&p, (const uint8_t *)html, strlen(html));
    check_int("content buffer stops at max", (long)cb.len, 20);
    check_int("content buffer reports full", cb.full, 1);
    content_free(&cb);
}

/* ---------------------------------------------------------------------- */

static char body_out[1024];
static size_t body_len;

static void body_cb(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    memcpy(body_out + body_len, data, len);
    body_len += len;
    body_out[body_len] = '\0';
}

static void http_case(const char *name, const char *resp, int bytewise,
                      const char *want_body, int want_status, int want_state)
{
    struct http_resp r;
    size_t len = strlen(resp), off = 0;
    char label[96];

    http_begin(&r);
    body_len = 0;
    body_out[0] = '\0';
    while (off < len)
    {
        size_t n = bytewise ? 1 : len - off;
        size_t used = 0;

        while (used < n)
        {
            used += http_feed(&r, (const uint8_t *)resp + off + used,
                              n - used, body_cb, NULL);
        }
        off += n;
    }
    snprintf(label, sizeof(label), "http %s body", name);
    check_str(label, body_out, want_body);
    snprintf(label, sizeof(label), "http %s status", name);
    check_int(label, r.status, want_status);
    snprintf(label, sizeof(label), "http %s state", name);
    check_int(label, r.state, want_state);
}

static void test_http(void)
{
    struct http_resp r;
    const char *redirect =
        "HTTP/1.1 301 Moved Permanently\r\nLocation: https://example.com/x\r\n"
        "Content-Length: 0\r\n\r\n";
    const char *split = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi";
    size_t used;
    int b;

    for (b = 0; b < 2; b++)
    {
        http_case("content-length",
                  "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                  "Content-Length: 5\r\n\r\nhelloEXTRA",
                  b, "hello", 200, HTTP_ST_DONE);
        http_case("chunked",
                  "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                  "5\r\nhello\r\n7;ext=1\r\n, world\r\n0\r\nX-T: 1\r\n\r\n",
                  b, "hello, world", 200, HTTP_ST_DONE);
        http_case("until close",
                  "HTTP/1.0 404 Not Found\r\n\r\nnope",
                  b, "nope", 404, HTTP_ST_BODY);
        http_case("100 continue",
                  "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\n"
                  "Content-Length: 2\r\n\r\nok",
                  b, "ok", 200, HTTP_ST_DONE);
        http_case("garbage", "SSH-2.0-OpenSSH\r\n", b, "", 0, HTTP_ST_ERROR);
    }

    http_begin(&r);
    http_feed(&r, (const uint8_t *)redirect, strlen(redirect), body_cb, NULL);
    check_str("http location", r.location, "https://example.com/x");
    check_int("http redirect done", r.state, HTTP_ST_DONE);

    /* The reader must stop at the end of the headers. */
    http_begin(&r);
    used = http_feed(&r, (const uint8_t *)split, strlen(split), NULL, NULL);
    check_int("http stops after headers", (long)used, (long)strlen(split) - 2);
    check_int("http headers_done", r.headers_done, 1);

    http_begin(&r);
    http_feed(&r, (const uint8_t *)"HTTP/1.1 200 OK\r\nContent-Type: image/png\r\n"
                                    "Content-Encoding: gzip\r\n\r\n", 66, NULL, NULL);
    check_int("http ctype other", r.ctype, HTTP_CT_OTHER);
    check_int("http encoded", r.encoded, 1);

    /* Range replies */
    for (b = 0; b < 2; b++)
    {
        http_case("206 piece",
                  "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 4096-4099/4100\r\n"
                  "Content-Length: 4\r\nETag: \"abc\"\r\n\r\nwxyz",
                  b, "wxyz", 206, HTTP_ST_DONE);
    }
    {
        const char *p206 =
            "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 0-4095/10000\r\n"
            "ETag: \"v1\"\r\nLast-Modified: Wed, 05 Feb 2014 16:00:31 GMT\r\n"
            "Content-Length: 4096\r\n\r\n";
        http_begin(&r);
        http_feed(&r, (const uint8_t *)p206, strlen(p206), NULL, NULL);
        check_int("range has", r.has_range, 1);
        check_int("range start", (long)r.range_start, 0);
        check_int("range end", (long)r.range_end, 4095);
        check_int("range total", (long)r.range_total, 10000);
        check_int("range total known", r.range_total_known, 1);
        check_str("etag", r.etag, "\"v1\"");
        check_str("last-modified", r.last_modified, "Wed, 05 Feb 2014 16:00:31 GMT");
        check_int("1.1 keeps alive", r.conn_close, 0);
    }
    {
        const char *unk = "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 10-19/*\r\n"
                          "Connection: close\r\n\r\n";
        http_begin(&r);
        http_feed(&r, (const uint8_t *)unk, strlen(unk), NULL, NULL);
        check_int("range unknown total", r.range_total_known, 0);
        check_int("range unknown end", (long)r.range_end, 19);
        check_int("connection close", r.conn_close, 1);
    }
    {
        const char *bad = "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 50-10/100\r\n\r\n";
        const char *h10 = "HTTP/1.0 200 OK\r\n\r\n";
        const char *h10ka = "HTTP/1.0 200 OK\r\nConnection: keep-alive\r\n\r\n";

        http_begin(&r);
        http_feed(&r, (const uint8_t *)bad, strlen(bad), NULL, NULL);
        check_int("range end before start rejected", r.has_range, 0);
        http_begin(&r);
        http_feed(&r, (const uint8_t *)h10, strlen(h10), NULL, NULL);
        check_int("1.0 closes", r.conn_close, 1);
        http_begin(&r);
        http_feed(&r, (const uint8_t *)h10ka, strlen(h10ka), NULL, NULL);
        check_int("1.0 keep-alive", r.conn_close, 0);
    }
}

/* ---------------------------------------------------------------------- */

static void url_case(const char *in, const char *want)
{
    struct url u;
    char buf[URL_MAX];
    char label[128];

    snprintf(label, sizeof(label), "url_parse(%s)", in);
    if (!url_parse(in, &u))
    {
        check_str(label, "(rejected)", want);
        return;
    }
    url_format(&u, buf, sizeof(buf));
    check_str(label, buf, want);
}

static void resolve_case(const char *base, const char *ref, const char *want)
{
    struct url b, out;
    char buf[URL_MAX];
    char label[160];

    url_parse(base, &b);
    snprintf(label, sizeof(label), "url_resolve(%s, %s)", base, ref);
    if (!url_resolve(&b, ref, &out))
    {
        check_str(label, "(rejected)", want);
        return;
    }
    url_format(&out, buf, sizeof(buf));
    check_str(label, buf, want);
}

static void test_url(void)
{
    struct url u;

    url_case("example.com", "http://example.com/");
    url_case("HTTPS://Example.COM", "https://example.com/");
    url_case("http://host:8080/a/b?q=1#frag", "http://host:8080/a/b?q=1");
    url_case("https://host:443/x", "https://host/x");
    url_case("host?x", "http://host/?x");
    url_case("http://host/a b", "http://host/a%20b");
    url_case("ftp://host/", "(rejected)");
    url_case("http://", "(rejected)");
    url_case("http://host:99999/", "(rejected)");
    url_case("http://bad_host/", "(rejected)");

    url_parse("https://h.org:8443/", &u);
    check_int("url tls", u.tls, 1);
    check_int("url port", u.port, 8443);

    resolve_case("http://a.com/dir/page", "https://b.com/", "https://b.com/");
    resolve_case("https://a.com/dir/page", "//c.com/x", "https://c.com/x");
    resolve_case("http://a.com/dir/page", "/root", "http://a.com/root");
    resolve_case("http://a.com/dir/page?q", "other", "http://a.com/dir/other");
    resolve_case("http://a.com/dir/page?q", "?z", "http://a.com/dir/page?z");
    resolve_case("http://a.com:81/dir/", "x", "http://a.com:81/dir/x");
    resolve_case("http://a.com/", "mailto:x@y.z", "(rejected)");
    resolve_case("http://a.com/", "javascript:void(0)", "(rejected)");
    resolve_case("http://a.com/d/", "page.html#sec", "http://a.com/d/page.html");
}

int main(void)
{
    test_html();
    test_plain();
    test_full();
    test_http();
    test_url();
    if (failures)
    {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("all host tests passed\n");
    return 0;
}
