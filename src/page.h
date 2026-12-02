#ifndef PAGE_H
#define PAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "html.h"
#include "wire.h"

/* Layout and drawing of the content buffer.
 *
 * Layout runs incrementally: each call to page_layout_step() wraps a slice
 * of newly arrived content into screen lines, so the page appears while it
 * is still downloading. Lines only record where they start in the content
 * buffer (5 bytes each); the text itself is read from the buffer when a line
 * is drawn. */

#define PAGE_LINE_H     10
#define PAGE_ROWS       ((UI_BODY_H) / PAGE_LINE_H)
#define PAGE_SCROLL_W   3

enum page_line_kind
{
    PL_TEXT = 0,
    PL_BLANK,
    PL_HR,
};

struct page_line
{
    size_t off;         /* first content byte; ends where the next line starts */
    uint8_t style;      /* style in effect at off */
    uint8_t kind;
};

struct page
{
    struct content cb;
    struct html_parser html;

    struct page_line *lines;
    size_t nlines;
    size_t lcap;
    size_t lcap_initial;
    bool lines_full;        /* line table couldn't grow */

    /* layout cursor */
    size_t scan;            /* next content byte to lay out */
    uint8_t style;          /* style at scan */
    uint8_t gap;            /* pending blank-line margin: 0 none, 1 line, 2 para */
    bool any_text;          /* a line has been produced */
    bool open;              /* a line is being filled */
    size_t open_off;
    uint8_t open_style;
    int width;              /* px used on the open line */
    size_t brk_off;         /* where the open line may wrap (after a space), 0 = none */
    uint8_t brk_style;
    int brk_width;          /* px before that space */

    /* view */
    size_t top;             /* first visible line */
    size_t dirty_from;      /* first line needing a repaint, or PAGE_CLEAN */
    bool repaint_all;

    /* selected link: offset of its CB_LINK byte and of its end */
    size_t sel_off;         /* PAGE_CLEAN = none */
    size_t sel_end;
};

#define PAGE_CLEAN ((size_t)-1)

bool page_init(struct page *pg, size_t initial, size_t max);
void page_free(struct page *pg);

/* Empty the page (keeps its buffers, shrunk back to their initial size)
 * and restart the parser. */
void page_reset(struct page *pg);

/* Lay out up to `budget` content bytes. Returns true if anything changed. */
bool page_layout_step(struct page *pg, uint16_t budget);

/* The page can't take more content (buffer at max or out of heap). */
bool page_full(const struct page *pg);

size_t page_total_lines(const struct page *pg);
bool page_needs_paint(const struct page *pg);
void page_paint(struct page *pg);
void page_invalidate(struct page *pg);
void page_scroll(struct page *pg, long delta);

/* Links. Selection moves among the links visible on screen: dir > 0 picks
 * the next one after the current selection, dir < 0 the previous. Returns
 * false when there's no link that way on screen. */
bool page_link_step(struct page *pg, int dir);
bool page_link_selected(const struct page *pg);
void page_link_clear(struct page *pg);
/* Copy the selected link's href (as written in the page). */
bool page_link_href(const struct page *pg, char *buf, size_t len);

#endif /* PAGE_H */
