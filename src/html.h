#ifndef HTML_H
#define HTML_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ------------------------------------------------------------------------
 * Content buffer
 *
 * The parser never keeps the HTML. It turns it straight into a compact
 * stream that the layout engine (page.c) wraps and draws:
 *
 *   0x20..0x7E   visible text (whitespace already collapsed, entities and
 *                UTF-8 already folded to ASCII)
 *   CB_LINE      block boundary: the next text starts on a new line
 *   CB_PARA      block boundary with margin: one blank line before the
 *                next text (merges with an adjacent CB_LINE/CB_PARA, like
 *                CSS margin collapsing)
 *   CB_BR        hard line break (<br>, or a newline inside <pre>)
 *   CB_HR        horizontal rule
 *   CB_STYLE s   switch the text style to s (enum html_style, optionally
 *                OR'd with ST_PRE)
 *   CB_LINK href 0x00
 *                a link starts here; its target follows as raw bytes up to
 *                a NUL. Written right before the link's first visible
 *                character, so empty links (icons) never appear.
 *   CB_LINK_END  the link's text ends here
 * --------------------------------------------------------------------- */
#define CB_LINE     0x01
#define CB_PARA     0x02
#define CB_BR       0x03
#define CB_HR       0x04
#define CB_STYLE    0x05
#define CB_LINK     0x06
#define CB_LINK_END 0x07

enum html_style
{
    ST_TEXT = 0,
    ST_HEADING,
    ST_LINK,
    ST_CODE,
    ST_QUOTE,
    ST_EMPH,
    ST_COUNT,
};
/* Preformatted: leading spaces on a line are kept. */
#define ST_PRE   0x80
#define ST_MASK  0x7F

struct content
{
    char *buf;
    size_t len;
    size_t cap;
    size_t initial;
    size_t max;
    bool full;              /* hit max (or the heap): further text is dropped */
};

bool content_init(struct content *cb, size_t initial, size_t max);
void content_reset(struct content *cb);     /* empty it and shrink back */
void content_free(struct content *cb);
/* Refresh the buffer pointer. On the calculator the buffer is a RAM AppVar
 * whose address moves when other variables change; call this after anything
 * that may have run lwIP before touching cb->buf. The parser calls it
 * itself in html_feed/html_end/html_message. */
void content_sync(struct content *cb);

/* ------------------------------------------------------------------------
 * Streaming HTML parser
 *
 * Every tag falls into one of three categories:
 *
 *   RENDER  text-level tags whose content we draw (p, h1-h6, span, a, li,
 *           pre, ...). br and hr are RENDER tags with no content.
 *   ENTER   grouping tags (html, body, div, article, table, ...). We step
 *           into them and render their children; the tag itself only
 *           contributes its block/inline spacing.
 *   IGNORE  things we can't show (script, style, svg, video, img, input,
 *           ...). Their whole content is skipped.
 *
 * Unknown tags are treated as inline ENTER, so custom elements still show
 * their text. The only attribute ever read is href on <a>; all others are
 * skipped.
 *
 * Each tag also carries a display id (inline, line, para) that decides the
 * spacing around it.
 * --------------------------------------------------------------------- */
#define HTML_NAME_MAX    11
#define HTML_ENT_MAX     10
#define HTML_STYLE_DEPTH 8
#define HTML_TITLE_MAX   48
#define HTML_HREF_MAX    192

struct html_parser
{
    struct content *cb;
    uint8_t state;
    bool plain;             /* text/plain: no markup, whitespace kept */

    /* tag being read */
    bool closing;
    bool selfclose;
    char quote;
    uint8_t name_len;
    bool name_long;
    char name[HTML_NAME_MAX + 1];

    /* attributes: only <a href> is kept */
    bool tag_is_a;
    bool attr_capture;      /* the value being read is the href */
    uint8_t attr_len;
    char attr_name[6];
    uint8_t href_len;
    bool href_long;         /* didn't fit: the link is dropped */
    char href[HTML_HREF_MAX];
    bool link_pending;      /* <a href> open, record not written yet */
    bool in_link;           /* record written, CB_LINK_END due */

    /* entity being read */
    uint8_t ent_len;
    char ent[HTML_ENT_MAX + 1];

    /* comment / declaration */
    uint8_t dashes;

    /* skipping the content of an IGNORE tag until its closing tag */
    char skip_name[HTML_NAME_MAX + 1];
    uint8_t skip_len;
    uint8_t skip_idx;

    /* text output */
    bool pending_space;
    bool last_text;         /* last thing emitted was visible text */
    bool pre_fresh;         /* just entered <pre>: drop one leading newline */
    uint8_t pre_depth;
    size_t last_break_pos;  /* offset of the last CB_LINE/CB_PARA, for merging */
    size_t last_style_pos;  /* offset of the last CB_STYLE, for overwriting */
    uint8_t cur_style;

    /* UTF-8 decoder */
    uint8_t utf_need;
    uint32_t utf_cp;

    /* style stack: which tag set which style */
    uint8_t style_depth;
    uint8_t style_tag[HTML_STYLE_DEPTH];
    uint8_t style_val[HTML_STYLE_DEPTH];

    /* <title> goes to the status bar, not the content buffer */
    bool in_title;
    bool title_changed;
    uint8_t title_len;
    char title[HTML_TITLE_MAX];
};

void html_begin(struct html_parser *p, struct content *cb, bool plain);
void html_feed(struct html_parser *p, const uint8_t *data, size_t len);
void html_end(struct html_parser *p);

/* Append a status/error paragraph (shown in the quote style). */
void html_message(struct html_parser *p, const char *msg);

/* Number of entries in the tag table and a way to read them (host tests). */
size_t html_tag_count(void);
const char *html_tag_name(size_t i);

#endif /* HTML_H */
