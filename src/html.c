#include "html.h"

#include <string.h>

#include "mem_shim.h"

/* ========================================================================
 * Content buffer
 * ===================================================================== */

#ifdef BROWSE_HOST_TEST

/* Host tests: a plain heap buffer. */
static char *store_create(size_t size, size_t *got)
{
    char *b = (char *)buf_alloc(size);

    *got = b ? size : 0;
    return b;
}

static char *store_grow(struct content *cb, size_t ncap, size_t *got)
{
    char *b = (char *)buf_resize(cb->buf, ncap);

    *got = b ? ncap : cb->cap;
    return b ? b : cb->buf;
}

static void store_delete(struct content *cb)
{
    if (cb->buf)
    {
        buf_free(cb->buf);
    }
}

void content_sync(struct content *cb)
{
    (void)cb;
}

#else

/* Calculator: a RAM AppVar, so the page lives in user memory and not in
 * the toolchain heap that lwIP (and TLS) allocate from. The two regions
 * don't overlap. The parser and layout write and read it through a direct
 * data pointer, which goes stale whenever any variable stored before ours
 * is created, resized or deleted (lwIP's log can do that). content_sync()
 * looks it up again; it runs at the start of every call that touches the
 * buffer after lwIP has had a chance to run. */
#include <fileioc.h>
#include <stdio.h>
#include <ti/vars.h> /* os_MemChk */

#define CB_APPVAR   "BRWSPAGE"
#define CB_CHUNK    256u
/* Stop growing while this much RAM is still free. Running user RAM dry
 * makes OS routines throw ERR: Memory (killing the program), and lwIP needs
 * room for its own appvars (log, PCAP) and its swap block. */
#define CB_RAM_KEEP (12u * 1024u)

/* Growing the AppVar copies CB_CHUNK bytes from here each step. Their
 * value doesn't matter (the space is written before cb->len covers it), so
 * read them from flash at address 0 instead of keeping a fill buffer. */
#define CB_FILL     ((const void *)0)

static char *store_ptr(uint8_t h)
{
    ti_Rewind(h);
    return (char *)ti_GetDataPtr(h);
}

/* Append `want` bytes to the AppVar; ti_Write grows it and keeps what is
 * already there. Returns the new size. */
static size_t store_append(uint8_t h, size_t want)
{
    if (ti_Seek(0, SEEK_END, h) != EOF)
    {
        while (want)
        {
            size_t n = want < CB_CHUNK ? want : CB_CHUNK;
            void *free_start;

            if (os_MemChk(&free_start) < CB_RAM_KEEP + n ||
                ti_Write(CB_FILL, n, 1, h) != 1)
            {
                break;
            }
            want -= n;
        }
    }
    return ti_GetSize(h);
}

static char *store_create(size_t size, size_t *got)
{
    uint8_t h;
    char *b;

    (void)ti_Delete(CB_APPVAR);
    h = ti_Open(CB_APPVAR, "w");
    *got = 0;
    if (!h)
    {
        return NULL;
    }
    *got = store_append(h, size);
    b = store_ptr(h);
    ti_Close(h);
    if (*got < size)
    {
        (void)ti_Delete(CB_APPVAR);
        *got = 0;
        return NULL;
    }
    return b;
}

static char *store_grow(struct content *cb, size_t ncap, size_t *got)
{
    uint8_t h = ti_Open(CB_APPVAR, "r+");
    char *b;

    if (!h)
    {
        *got = cb->cap;
        return cb->buf;
    }
    *got = store_append(h, ncap - cb->cap);
    b = store_ptr(h);
    ti_Close(h);
    return b;
}

static void store_delete(struct content *cb)
{
    (void)cb;
    (void)ti_Delete(CB_APPVAR);
}

void content_sync(struct content *cb)
{
    uint8_t h;

    if (!cb->buf)
    {
        return;
    }
    h = ti_Open(CB_APPVAR, "r+");
    if (h)
    {
        cb->buf = store_ptr(h);
        ti_Close(h);
        return;
    }
    /* Someone deleted it: start an empty one and take nothing more. */
    cb->buf = store_create(cb->initial, &cb->cap);
    cb->len = 0;
    cb->full = true;
}

#endif

bool content_init(struct content *cb, size_t initial, size_t max)
{
    cb->buf = store_create(initial, &cb->cap);
    cb->len = 0;
    cb->initial = initial;
    cb->max = max < initial ? initial : max;
    cb->full = false;
    return cb->buf != NULL;
}

void content_reset(struct content *cb)
{
    cb->len = 0;
    cb->full = false;
    if (cb->buf && cb->cap > cb->initial)
    {
        /* Shrink back by starting over: the old contents aren't needed. */
        store_delete(cb);
        cb->buf = store_create(cb->initial, &cb->cap);
    }
    else
    {
        content_sync(cb);
    }
}

void content_free(struct content *cb)
{
    if (cb->buf)
    {
        store_delete(cb);
    }
    cb->buf = NULL;
    cb->len = 0;
    cb->cap = 0;
}

/* Append one byte, doubling the buffer (up to max) when it is full. */
static bool cb_put(struct content *cb, char c)
{
    if (cb->full || !cb->buf)
    {
        return false;
    }
    if (cb->len == cb->cap)
    {
        size_t ncap = cb->cap * 2u;
        size_t got;

        if (ncap > cb->max)
        {
            ncap = cb->max;
        }
        if (ncap > cb->cap)
        {
            cb->buf = store_grow(cb, ncap, &got);
            cb->cap = got;
        }
        if (cb->len == cb->cap)
        {
            cb->full = true;
            return false;
        }
    }
    cb->buf[cb->len++] = c;
    return true;
}

/* ========================================================================
 * Tag table
 *
 * Must stay sorted by name (strcmp order): lookups are a binary search.
 * `make host-test` checks the order.
 * ===================================================================== */

enum tag_category
{
    CAT_RENDER = 0,
    CAT_ENTER,
    CAT_IGNORE,
};

/* Display id: the spacing a tag puts around itself. */
enum tag_display
{
    D_INLINE = 0,   /* flows with the surrounding text */
    D_LINE,         /* starts and ends on its own line */
    D_PARA,         /* own line plus a blank line of margin */
};

#define F_VOID   0x01   /* never has content or a closing tag */
#define F_BR     0x02
#define F_HR     0x04
#define F_PRE    0x08   /* keep whitespace inside */
#define F_BULLET 0x10   /* list item marker */
#define F_TITLE  0x20   /* text goes to the status bar */
#define F_CELL   0x40   /* table cell: keep a space between neighbours */
#define F_ANCHOR 0x80   /* <a>: its href becomes a link record */

#define ST_NONE  0xFF   /* tag doesn't change the text style */

struct tag_def
{
    char name[HTML_NAME_MAX];
    uint8_t cat;
    uint8_t disp;
    uint8_t style;
    uint8_t flags;
};

#define R(n, d, s, f) { n, CAT_RENDER, d, s, f }
#define E(n, d, f)    { n, CAT_ENTER, d, ST_NONE, f }
#define I(n, f)       { n, CAT_IGNORE, D_INLINE, ST_NONE, f }

static const struct tag_def tags[] = {
    R("a",          D_INLINE, ST_LINK,    F_ANCHOR),
    R("abbr",       D_INLINE, ST_NONE,    0),
    E("address",    D_LINE,   0),
    I("area",       F_VOID),
    E("article",    D_LINE,   0),
    E("aside",      D_LINE,   0),
    I("audio",      0),
    R("b",          D_INLINE, ST_EMPH,    0),
    I("base",       F_VOID),
    R("bdi",        D_INLINE, ST_NONE,    0),
    R("bdo",        D_INLINE, ST_NONE,    0),
    R("big",        D_INLINE, ST_NONE,    0),
    R("blockquote", D_PARA,   ST_QUOTE,   0),
    E("body",       D_LINE,   0),
    R("br",         D_INLINE, ST_NONE,    F_VOID | F_BR),
    I("button",     0),
    I("canvas",     0),
    R("caption",    D_LINE,   ST_NONE,    0),
    E("center",     D_LINE,   0),
    R("cite",       D_INLINE, ST_EMPH,    0),
    R("code",       D_INLINE, ST_CODE,    0),
    I("col",        F_VOID),
    I("colgroup",   F_VOID),
    R("data",       D_INLINE, ST_NONE,    0),
    I("datalist",   0),
    R("dd",         D_LINE,   ST_NONE,    0),
    R("del",        D_INLINE, ST_NONE,    0),
    E("details",    D_LINE,   0),
    R("dfn",        D_INLINE, ST_EMPH,    0),
    I("dialog",     0),
    E("div",        D_LINE,   0),
    E("dl",         D_PARA,   0),
    R("dt",         D_LINE,   ST_EMPH,    0),
    R("em",         D_INLINE, ST_EMPH,    0),
    I("embed",      F_VOID),
    E("fieldset",   D_LINE,   0),
    R("figcaption", D_LINE,   ST_NONE,    0),
    E("figure",     D_PARA,   0),
    R("font",       D_INLINE, ST_NONE,    0),
    E("footer",     D_LINE,   0),
    E("form",       D_LINE,   0),
    I("frame",      F_VOID),
    I("frameset",   0),
    R("h1",         D_PARA,   ST_HEADING, 0),
    R("h2",         D_PARA,   ST_HEADING, 0),
    R("h3",         D_PARA,   ST_HEADING, 0),
    R("h4",         D_PARA,   ST_HEADING, 0),
    R("h5",         D_PARA,   ST_HEADING, 0),
    R("h6",         D_PARA,   ST_HEADING, 0),
    E("head",       D_INLINE, 0),
    E("header",     D_LINE,   0),
    E("hgroup",     D_LINE,   0),
    R("hr",         D_INLINE, ST_NONE,    F_VOID | F_HR),
    E("html",       D_INLINE, 0),
    R("i",          D_INLINE, ST_EMPH,    0),
    I("iframe",     0),
    I("img",        F_VOID),
    I("input",      F_VOID),
    R("ins",        D_INLINE, ST_NONE,    0),
    R("kbd",        D_INLINE, ST_CODE,    0),
    R("label",      D_INLINE, ST_NONE,    0),
    R("legend",     D_LINE,   ST_NONE,    0),
    R("li",         D_LINE,   ST_NONE,    F_BULLET),
    I("link",       F_VOID),
    E("main",       D_LINE,   0),
    I("map",        0),
    R("mark",       D_INLINE, ST_EMPH,    0),
    I("math",       0),
    E("menu",       D_PARA,   0),
    I("meta",       F_VOID),
    I("meter",      0),
    E("nav",        D_LINE,   0),
    E("noscript",   D_LINE,   0),
    I("object",     0),
    E("ol",         D_PARA,   0),
    I("option",     0),
    R("p",          D_PARA,   ST_NONE,    0),
    I("param",      F_VOID),
    E("picture",    D_INLINE, 0),
    R("pre",        D_PARA,   ST_CODE,    F_PRE),
    I("progress",   0),
    R("q",          D_INLINE, ST_NONE,    0),
    I("rp",         0),
    I("rt",         0),
    R("s",          D_INLINE, ST_NONE,    0),
    R("samp",       D_INLINE, ST_CODE,    0),
    I("script",     0),
    E("section",    D_LINE,   0),
    I("select",     0),
    R("small",      D_INLINE, ST_NONE,    0),
    I("source",     F_VOID),
    R("span",       D_INLINE, ST_NONE,    0),
    R("strike",     D_INLINE, ST_NONE,    0),
    R("strong",     D_INLINE, ST_EMPH,    0),
    I("style",      0),
    R("sub",        D_INLINE, ST_NONE,    0),
    R("summary",    D_LINE,   ST_NONE,    0),
    R("sup",        D_INLINE, ST_NONE,    0),
    I("svg",        0),
    E("table",      D_LINE,   0),
    E("tbody",      D_INLINE, 0),
    R("td",         D_INLINE, ST_NONE,    F_CELL),
    I("template",   0),
    I("textarea",   0),
    E("tfoot",      D_INLINE, 0),
    R("th",         D_INLINE, ST_EMPH,    F_CELL),
    E("thead",      D_INLINE, 0),
    R("time",       D_INLINE, ST_NONE,    0),
    R("title",      D_INLINE, ST_NONE,    F_TITLE),
    E("tr",         D_LINE,   0),
    I("track",      F_VOID),
    R("tt",         D_INLINE, ST_CODE,    0),
    R("u",          D_INLINE, ST_NONE,    0),
    E("ul",         D_PARA,   0),
    R("var",        D_INLINE, ST_EMPH,    0),
    I("video",      0),
    I("wbr",        F_VOID),
};

#define TAG_COUNT (sizeof(tags) / sizeof(tags[0]))

size_t html_tag_count(void)
{
    return TAG_COUNT;
}

const char *html_tag_name(size_t i)
{
    return i < TAG_COUNT ? tags[i].name : NULL;
}

static int tag_find(const char *name)
{
    int lo = 0;
    int hi = (int)TAG_COUNT - 1;

    while (lo <= hi)
    {
        int mid = (lo + hi) / 2;
        int c = strcmp(name, tags[mid].name);

        if (c == 0)
        {
            return mid;
        }
        if (c < 0)
        {
            hi = mid - 1;
        }
        else
        {
            lo = mid + 1;
        }
    }
    return -1;
}

/* ========================================================================
 * Character helpers
 * ===================================================================== */

static char lower(uint8_t c)
{
    return (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
}

static bool is_alpha(uint8_t c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool is_alnum(uint8_t c)
{
    return is_alpha(c) || (c >= '0' && c <= '9');
}

static bool is_space(uint8_t c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

/* Latin-1 Supplement letters U+00C0..U+00FF folded to plain ASCII. */
static const char latin1_fold[65] =
    "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPs"
    "aaaaaaaceeeeiiiidnooooo/ouuuuypy";

/* The calculator font is ASCII only: fold a code point to something it can
 * draw. */
static const char *fold(uint32_t cp, char *one)
{
    if (cp < 0x80)
    {
        if (cp < 0x20 || cp == 0x7F)
        {
            return "";
        }
        one[0] = (char)cp;
        one[1] = '\0';
        return one;
    }
    if (cp >= 0xC0 && cp <= 0xFF)
    {
        one[0] = latin1_fold[cp - 0xC0];
        one[1] = '\0';
        return one;
    }
    switch (cp)
    {
    case 0xA9:   return "(c)";
    case 0xAE:   return "(R)";
    case 0x2122: return "TM";
    case 0xAB: case 0xBB: case 0x201C: case 0x201D: case 0x201E: case 0x2033:
        return "\"";
    case 0x2018: case 0x2019: case 0x201A: case 0x2032:
        return "'";
    case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014:
    case 0x2015: case 0x2212:
        return "-";
    case 0xB7: case 0x2022: case 0x25CF:
        return "*";
    case 0x2026: return "...";
    case 0xB0:   return "o";
    case 0x2190: return "<-";
    case 0x2192: return "->";
    case 0x2002: case 0x2003: case 0x2004: case 0x2005: case 0x2006:
    case 0x2007: case 0x2008: case 0x2009: case 0x200A:
        return " ";
    case 0xAD: case 0x200B: case 0x200C: case 0x200D: case 0x2060: case 0xFEFF:
        return "";
    default:
        return "?";
    }
}

struct entity
{
    char name[7];
    uint16_t cp;
};

static const struct entity entities[] = {
    { "amp", '&' },       { "lt", '<' },         { "gt", '>' },
    { "quot", '"' },      { "apos", '\'' },      { "nbsp", 0xA0 },
    { "copy", 0xA9 },     { "reg", 0xAE },       { "trade", 0x2122 },
    { "hellip", 0x2026 }, { "mdash", 0x2014 },   { "ndash", 0x2013 },
    { "lsquo", 0x2018 },  { "rsquo", 0x2019 },   { "ldquo", 0x201C },
    { "rdquo", 0x201D },  { "bull", 0x2022 },    { "middot", 0xB7 },
    { "laquo", 0xAB },    { "raquo", 0xBB },     { "times", 0xD7 },
    { "rarr", 0x2192 },   { "larr", 0x2190 },    { "deg", 0xB0 },
    { "shy", 0xAD },      { "ensp", 0x2002 },    { "emsp", 0x2003 },
    { "thinsp", 0x2009 }, { "eacute", 0xE9 },    { "auml", 0xE4 },
    { "ouml", 0xF6 },     { "uuml", 0xFC },
};

/* ========================================================================
 * Output
 * ===================================================================== */

enum parser_state
{
    HS_TEXT = 0,
    HS_TAG_OPEN,        /* after '<' */
    HS_CLOSE_START,     /* after "</" */
    HS_TAG_NAME,
    HS_ATTRS,           /* inside a tag, between attributes */
    HS_ATTR_NAME,
    HS_ATTR_EQ,         /* after a name: '=' or the next attribute */
    HS_ATTR_VALUE_START,
    HS_ATTR_UNQ,        /* unquoted value */
    HS_ATTR_QUOTE,      /* quoted value */
    HS_BANG,            /* after "<!" */
    HS_COMMENT,
    HS_BOGUS,           /* doctype, <?...>, malformed: skip to '>' */
    HS_ENTITY,          /* after '&' */
    HS_SKIP,            /* IGNORE content: looking for "</name" */
    HS_SKIP_END,        /* matched "</name": check the name really ended */
};

#define NO_POS ((size_t)-1)
#define MESSAGE_TAG 0xFF

static void put(struct html_parser *p, char c)
{
    (void)cb_put(p->cb, c);
}

/* A code that isn't text and isn't mergeable (BR, HR). */
static void put_code(struct html_parser *p, char code)
{
    put(p, code);
    p->pending_space = false;
    p->last_text = false;
}

static void emit_break(struct html_parser *p, uint8_t disp)
{
    struct content *cb = p->cb;
    char code = disp == D_PARA ? CB_PARA : CB_LINE;

    p->pending_space = false;
    p->last_text = false;
    if (cb->len && p->last_break_pos == cb->len - 1)
    {
        /* Back-to-back boundaries collapse into the larger one. */
        if (code == CB_PARA)
        {
            cb->buf[cb->len - 1] = CB_PARA;
        }
        return;
    }
    if (cb_put(cb, code))
    {
        p->last_break_pos = cb->len - 1;
    }
}

static void apply_style(struct html_parser *p)
{
    struct content *cb = p->cb;
    uint8_t s = p->style_depth ? p->style_val[p->style_depth - 1] : ST_TEXT;

    if (p->pre_depth)
    {
        s |= ST_PRE;
    }
    if (s == p->cur_style)
    {
        return;
    }
    p->cur_style = s;
    if (cb->len >= 2 && p->last_style_pos == cb->len - 2)
    {
        /* Nothing was drawn in the previous style: just replace it. */
        cb->buf[cb->len - 1] = (char)s;
        return;
    }
    if (cb_put(cb, CB_STYLE) && cb_put(cb, (char)s))
    {
        p->last_style_pos = cb->len - 2;
    }
}

static void push_style(struct html_parser *p, uint8_t tag, uint8_t style)
{
    if (p->style_depth >= HTML_STYLE_DEPTH)
    {
        return;
    }
    p->style_tag[p->style_depth] = tag;
    p->style_val[p->style_depth] = style;
    p->style_depth++;
    apply_style(p);
}

static void pop_style(struct html_parser *p, uint8_t tag)
{
    uint8_t i;

    /* Close the nearest matching tag, dropping anything left open inside
     * it (<p><b>text</p>). */
    for (i = p->style_depth; i > 0; i--)
    {
        if (p->style_tag[i - 1] == tag)
        {
            p->style_depth = (uint8_t)(i - 1);
            apply_style(p);
            return;
        }
    }
}

static void out_char(struct html_parser *p, char c)
{
    if (p->in_title)
    {
        if (p->pending_space)
        {
            p->pending_space = false;
            if (p->title_len && p->title_len + 1u < sizeof(p->title))
            {
                p->title[p->title_len++] = ' ';
            }
        }
        if (p->title_len + 1u < sizeof(p->title))
        {
            p->title[p->title_len++] = c;
        }
        p->title[p->title_len] = '\0';
        return;
    }
    if (p->pending_space)
    {
        p->pending_space = false;
        if (p->last_text)
        {
            put(p, ' ');
        }
    }
    if (p->link_pending)
    {
        /* First visible character of a link: write its record now, so the
         * space before the link isn't part of it. */
        uint8_t i;

        p->link_pending = false;
        p->in_link = true;
        put(p, CB_LINK);
        for (i = 0; i < p->href_len; i++)
        {
            put(p, p->href[i]);
        }
        put(p, '\0');
    }
    put(p, c);
    p->last_text = true;
}

static void link_close(struct html_parser *p)
{
    if (p->in_link)
    {
        put(p, CB_LINK_END);
    }
    p->in_link = false;
    p->link_pending = false;
}

static char lower_ascii(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

/* Only http(s) and relative targets are links; fragments ("#top"),
 * javascript:, mailto: and the like are shown as plain text. */
static bool href_followable(const char *h)
{
    const char *s = h;

    if (!*h || *h == '#')
    {
        return false;
    }
    while ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
           (*s >= '0' && *s <= '9') || *s == '+' || *s == '-' || *s == '.')
    {
        s++;
    }
    if (*s == ':' && s > h)
    {
        size_t n = (size_t)(s - h);
        char scheme[6];
        size_t i;

        if (n > 5)
        {
            return false;
        }
        for (i = 0; i < n; i++)
        {
            scheme[i] = lower_ascii(h[i]);
        }
        scheme[n] = '\0';
        return strcmp(scheme, "http") == 0 || strcmp(scheme, "https") == 0;
    }
    return true;
}

/* End of an attribute value: if it was the href, tidy it up. */
static void attr_value_end(struct html_parser *p)
{
    char *r, *w;

    if (!p->attr_capture)
    {
        return;
    }
    p->attr_capture = false;
    p->href[p->href_len] = '\0';
    /* &amp; is the one entity that turns up in URLs. Trim spaces. */
    for (r = w = p->href; *r; )
    {
        if (strncmp(r, "&amp;", 5) == 0)
        {
            *w++ = '&';
            r += 5;
        }
        else if (*r == ' ' || *r == '\t' || *r == '\n' || *r == '\r')
        {
            r++;
        }
        else
        {
            *w++ = *r++;
        }
    }
    *w = '\0';
    p->href_len = (uint8_t)(w - p->href);
    if (p->href_long)
    {
        p->href_len = 0;
    }
}

static void attr_value_begin(struct html_parser *p)
{
    p->attr_name[p->attr_len] = '\0';
    p->attr_capture = p->tag_is_a && strcmp(p->attr_name, "href") == 0;
    if (p->attr_capture)
    {
        p->href_len = 0;
        p->href_long = false;
    }
}

static void attr_value_char(struct html_parser *p, uint8_t b)
{
    if (!p->attr_capture)
    {
        return;
    }
    if (p->href_len + 1u < sizeof(p->href))
    {
        p->href[p->href_len++] = (char)b;
    }
    else
    {
        p->href_long = true;
    }
}

static void text_cp(struct html_parser *p, uint32_t cp)
{
    char one[2];
    const char *s;

    if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\f')
    {
        if (p->pre_depth && !p->in_title)
        {
            uint8_t n = cp == '\t' ? 4u : 1u;

            if (cp == '\r')
            {
                return;
            }
            if (cp == '\n')
            {
                if (p->pre_fresh)
                {
                    p->pre_fresh = false;
                    return;
                }
                put_code(p, CB_BR);
                return;
            }
            p->pre_fresh = false;
            p->pending_space = false;
            while (n--)
            {
                put(p, ' ');
            }
            p->last_text = true;
            return;
        }
        p->pending_space = true;
        return;
    }

    p->pre_fresh = false;
    if (cp == 0xA0)
    {
        out_char(p, ' ');   /* non-breaking space: never collapsed */
        return;
    }
    for (s = fold(cp, one); *s; s++)
    {
        out_char(p, *s);
    }
}

static void text_byte(struct html_parser *p, uint8_t b)
{
    if (p->utf_need)
    {
        if ((b & 0xC0) == 0x80)
        {
            p->utf_cp = (p->utf_cp << 6) | (uint32_t)(b & 0x3F);
            if (--p->utf_need == 0)
            {
                text_cp(p, p->utf_cp);
            }
            return;
        }
        p->utf_need = 0;
        text_cp(p, '?');
    }
    if (b < 0x80)
    {
        text_cp(p, b);
    }
    else if ((b & 0xE0) == 0xC0)
    {
        p->utf_cp = b & 0x1Fu;
        p->utf_need = 1;
    }
    else if ((b & 0xF0) == 0xE0)
    {
        p->utf_cp = b & 0x0Fu;
        p->utf_need = 2;
    }
    else if ((b & 0xF8) == 0xF0)
    {
        p->utf_cp = b & 0x07u;
        p->utf_need = 3;
    }
    else
    {
        text_cp(p, '?');
    }
}

static void utf_flush(struct html_parser *p)
{
    if (p->utf_need)
    {
        p->utf_need = 0;
        text_cp(p, '?');
    }
}

/* ========================================================================
 * Entities
 * ===================================================================== */

static bool decode_entity(struct html_parser *p)
{
    const char *s = p->ent;
    size_t i;

    p->ent[p->ent_len] = '\0';
    if (s[0] == '#')
    {
        uint32_t cp = 0;
        bool hex = s[1] == 'x' || s[1] == 'X';

        s += hex ? 2 : 1;
        if (!*s)
        {
            return false;
        }
        for (; *s; s++)
        {
            char c = lower((uint8_t)*s);
            uint32_t v;

            if (c >= '0' && c <= '9')
            {
                v = (uint32_t)(c - '0');
            }
            else if (hex && c >= 'a' && c <= 'f')
            {
                v = (uint32_t)(c - 'a' + 10);
            }
            else
            {
                return false;
            }
            cp = cp * (hex ? 16u : 10u) + v;
            if (cp > 0x10FFFFu)
            {
                return false;
            }
        }
        text_cp(p, cp ? cp : '?');
        return true;
    }
    for (i = 0; i < sizeof(entities) / sizeof(entities[0]); i++)
    {
        if (strcmp(s, entities[i].name) == 0)
        {
            text_cp(p, entities[i].cp);
            return true;
        }
    }
    return false;
}

static void entity_raw(struct html_parser *p, bool semicolon)
{
    uint8_t i;

    text_cp(p, '&');
    for (i = 0; i < p->ent_len; i++)
    {
        text_cp(p, (uint8_t)p->ent[i]);
    }
    if (semicolon)
    {
        text_cp(p, ';');
    }
}

/* ========================================================================
 * Tags
 * ===================================================================== */

static void tag_open(struct html_parser *p, const struct tag_def *t, uint8_t idx)
{
    if (t->cat == CAT_IGNORE)
    {
        if (!(t->flags & F_VOID) && !p->selfclose)
        {
            memcpy(p->skip_name, p->name, p->name_len + 1u);
            p->skip_len = p->name_len;
            p->skip_idx = 0;
            p->state = HS_SKIP;
        }
        return;
    }

    /* RENDER and ENTER */
    if (t->flags & F_BR)
    {
        put_code(p, CB_BR);
        return;
    }
    if (t->flags & F_HR)
    {
        put_code(p, CB_HR);
        return;
    }
    if (t->flags & F_TITLE)
    {
        p->in_title = true;
        p->title_len = 0;
        p->title[0] = '\0';
        return;
    }
    if (t->disp != D_INLINE)
    {
        emit_break(p, t->disp);
    }
    if (t->flags & F_CELL && p->last_text)
    {
        p->pending_space = true;
    }
    if (t->flags & F_PRE)
    {
        p->pre_depth++;
        p->pre_fresh = true;
    }
    if (t->flags & F_ANCHOR)
    {
        /* <a> can't nest: a new one ends any that was left open. */
        link_close(p);
        pop_style(p, idx);
    }
    if (t->style != ST_NONE)
    {
        push_style(p, idx, t->style);
    }
    else if (t->flags & F_PRE)
    {
        apply_style(p);
    }
    if (t->flags & F_ANCHOR)
    {
        p->href[p->href_len] = '\0';
        if (p->href_len && href_followable(p->href))
        {
            p->link_pending = true;
        }
    }
    if (t->flags & F_BULLET)
    {
        out_char(p, '*');
        p->pending_space = true;
    }
}

static void tag_close(struct html_parser *p, const struct tag_def *t, uint8_t idx)
{
    if (t->cat == CAT_IGNORE || t->flags & (F_BR | F_HR))
    {
        return;
    }
    if (t->flags & F_TITLE)
    {
        if (p->in_title)
        {
            p->in_title = false;
            p->pending_space = false;
            p->title_changed = true;
        }
        return;
    }
    if (t->flags & F_ANCHOR)
    {
        link_close(p);
    }
    if (t->flags & F_PRE && p->pre_depth)
    {
        p->pre_depth--;
        p->pre_fresh = false;
    }
    if (t->style != ST_NONE)
    {
        pop_style(p, idx);
    }
    else if (t->flags & F_PRE)
    {
        apply_style(p);
    }
    if (t->disp != D_INLINE)
    {
        emit_break(p, t->disp);
    }
}

static void finish_tag(struct html_parser *p)
{
    int idx;

    p->state = HS_TEXT;
    p->name[p->name_len] = '\0';
    idx = p->name_long ? -1 : tag_find(p->name);
    if (idx < 0)
    {
        return;     /* unknown: inline ENTER, nothing to do */
    }
    if (p->closing)
    {
        tag_close(p, &tags[idx], (uint8_t)idx);
    }
    else
    {
        tag_open(p, &tags[idx], (uint8_t)idx);
    }
}

/* ========================================================================
 * Tokenizer
 * ===================================================================== */

static void step(struct html_parser *p, uint8_t b)
{
again:
    switch (p->state)
    {
    case HS_TEXT:
        if (!p->plain && (b == '<' || b == '&'))
        {
            utf_flush(p);
            if (b == '<')
            {
                p->state = HS_TAG_OPEN;
            }
            else
            {
                p->ent_len = 0;
                p->state = HS_ENTITY;
            }
            return;
        }
        text_byte(p, b);
        return;

    case HS_TAG_OPEN:
        p->closing = false;
        p->selfclose = false;
        p->name_len = 0;
        p->name_long = false;
        if (is_alpha(b))
        {
            p->name[p->name_len++] = lower(b);
            p->state = HS_TAG_NAME;
        }
        else if (b == '/')
        {
            p->closing = true;
            p->state = HS_CLOSE_START;
        }
        else if (b == '!')
        {
            p->dashes = 0;
            p->state = HS_BANG;
        }
        else if (b == '?')
        {
            p->state = HS_BOGUS;
        }
        else
        {
            /* A lone '<' is just text ("a < b"). */
            p->state = HS_TEXT;
            text_cp(p, '<');
            goto again;
        }
        return;

    case HS_CLOSE_START:
        if (is_alpha(b))
        {
            p->name[p->name_len++] = lower(b);
            p->state = HS_TAG_NAME;
        }
        else
        {
            p->state = b == '>' ? HS_TEXT : HS_BOGUS;
        }
        return;

    case HS_TAG_NAME:
        if (is_alnum(b) || b == '-' || b == ':')
        {
            if (p->name_len < HTML_NAME_MAX)
            {
                p->name[p->name_len++] = lower(b);
            }
            else
            {
                p->name_long = true;
            }
            return;
        }
        p->tag_is_a = !p->closing && !p->name_long &&
                      p->name_len == 1 && p->name[0] == 'a';
        if (p->tag_is_a)
        {
            p->href_len = 0;
            p->href_long = false;
        }
        p->attr_capture = false;
        p->state = HS_ATTRS;
        goto again;

    /* Attributes are parsed properly (so a quoted '>' can't end the tag),
     * but only an <a>'s href value is kept. */
    case HS_ATTRS:
        if (b == '>')
        {
            finish_tag(p);
        }
        else if (b == '/')
        {
            p->selfclose = true;
        }
        else if (!is_space(b))
        {
            p->selfclose = false;
            p->attr_len = 0;
            p->state = HS_ATTR_NAME;
            goto again;
        }
        return;

    case HS_ATTR_NAME:
        if (b == '=')
        {
            p->state = HS_ATTR_VALUE_START;
        }
        else if (is_space(b))
        {
            p->state = HS_ATTR_EQ;
        }
        else if (b == '>' || b == '/')
        {
            p->state = HS_ATTRS;
            goto again;
        }
        else if (p->attr_len + 1u < sizeof(p->attr_name))
        {
            p->attr_name[p->attr_len++] = lower(b);
        }
        else
        {
            p->attr_name[0] = '\0';     /* too long to be "href" */
            p->attr_len = (uint8_t)(sizeof(p->attr_name) - 1u);
        }
        return;

    case HS_ATTR_EQ:
        if (b == '=')
        {
            p->state = HS_ATTR_VALUE_START;
        }
        else if (!is_space(b))
        {
            p->state = HS_ATTRS;    /* valueless attribute; next one */
            goto again;
        }
        return;

    case HS_ATTR_VALUE_START:
        if (is_space(b))
        {
            return;
        }
        if (b == '>')
        {
            finish_tag(p);
            return;
        }
        attr_value_begin(p);
        if (b == '"' || b == '\'')
        {
            p->quote = (char)b;
            p->state = HS_ATTR_QUOTE;
        }
        else
        {
            attr_value_char(p, b);
            p->state = HS_ATTR_UNQ;
        }
        return;

    case HS_ATTR_UNQ:
        if (is_space(b) || b == '>')
        {
            attr_value_end(p);
            p->state = HS_ATTRS;
            goto again;
        }
        attr_value_char(p, b);
        return;

    case HS_ATTR_QUOTE:
        if (b == (uint8_t)p->quote)
        {
            attr_value_end(p);
            p->state = HS_ATTRS;
        }
        else
        {
            attr_value_char(p, b);
        }
        return;

    case HS_BANG:
        if (b == '-')
        {
            if (++p->dashes == 2)
            {
                p->dashes = 0;
                p->state = HS_COMMENT;
            }
            return;
        }
        p->state = b == '>' ? HS_TEXT : HS_BOGUS;
        return;

    case HS_COMMENT:
        if (b == '-')
        {
            if (p->dashes < 2)
            {
                p->dashes++;
            }
        }
        else if (b == '>' && p->dashes >= 2)
        {
            p->state = HS_TEXT;
        }
        else
        {
            p->dashes = 0;
        }
        return;

    case HS_BOGUS:
        if (b == '>')
        {
            p->state = HS_TEXT;
        }
        return;

    case HS_ENTITY:
        if (b == ';')
        {
            p->state = HS_TEXT;
            if (!decode_entity(p))
            {
                entity_raw(p, true);
            }
            return;
        }
        if ((is_alnum(b) || (b == '#' && p->ent_len == 0)) &&
            p->ent_len < HTML_ENT_MAX)
        {
            p->ent[p->ent_len++] = (char)b;
            return;
        }
        /* No semicolon: accept a known name anyway ("&nbsp "), otherwise
         * it was just an ampersand. */
        p->state = HS_TEXT;
        if (!p->ent_len || !decode_entity(p))
        {
            entity_raw(p, false);
        }
        goto again;

    case HS_SKIP:
    {
        char want = p->skip_idx == 0 ? '<'
                  : p->skip_idx == 1 ? '/'
                  : p->skip_name[p->skip_idx - 2];

        if (lower(b) == want)
        {
            if (++p->skip_idx == p->skip_len + 2u)
            {
                p->state = HS_SKIP_END;
            }
        }
        else
        {
            p->skip_idx = b == '<' ? 1u : 0u;
        }
        return;
    }

    case HS_SKIP_END:
        if (b == '>')
        {
            p->state = HS_TEXT;
        }
        else if (is_space(b) || b == '/')
        {
            p->state = HS_BOGUS;
        }
        else
        {
            /* "</scripts": not our closing tag after all. */
            p->state = HS_SKIP;
            p->skip_idx = 0;
            goto again;
        }
        return;

    default:
        p->state = HS_TEXT;
        return;
    }
}

/* ========================================================================
 * Public API
 * ===================================================================== */

void html_begin(struct html_parser *p, struct content *cb, bool plain)
{
    memset(p, 0, sizeof(*p));
    p->cb = cb;
    p->plain = plain;
    p->state = HS_TEXT;
    p->last_break_pos = NO_POS;
    p->last_style_pos = NO_POS;
    p->cur_style = ST_TEXT;
    if (plain)
    {
        p->pre_depth = 1;
        apply_style(p);
    }
}

void html_feed(struct html_parser *p, const uint8_t *data, size_t len)
{
    size_t i;

    content_sync(p->cb);

    for (i = 0; i < len && !p->cb->full; i++)
    {
        step(p, data[i]);
    }
}

void html_end(struct html_parser *p)
{
    content_sync(p->cb);
    if (p->state == HS_ENTITY)
    {
        p->state = HS_TEXT;
        if (!p->ent_len || !decode_entity(p))
        {
            entity_raw(p, false);
        }
    }
    utf_flush(p);
    link_close(p);
    if (p->in_title)
    {
        p->in_title = false;
        p->title_changed = true;
    }
    p->state = HS_TEXT;
}

void html_message(struct html_parser *p, const char *msg)
{
    bool in_title = p->in_title;
    uint8_t pre = p->pre_depth;

    content_sync(p->cb);
    p->in_title = false;
    p->pre_depth = 0;
    link_close(p);
    emit_break(p, D_PARA);
    push_style(p, MESSAGE_TAG, ST_QUOTE);
    while (*msg)
    {
        text_cp(p, (uint8_t)*msg++);
    }
    pop_style(p, MESSAGE_TAG);
    emit_break(p, D_PARA);
    p->pre_depth = pre;
    apply_style(p);
    p->in_title = in_title;
}
