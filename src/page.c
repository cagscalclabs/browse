#include "page.h"

#include <string.h>

#include "mem_shim.h"

#define LINES_INITIAL   128u

#define TEXT_X          UI_PAD
#define SCROLL_X        (UI_W - PAGE_SCROLL_W - 1)
#define TEXT_MAX_W      (SCROLL_X - 3 - TEXT_X)
#define VIEW_H          (PAGE_ROWS * PAGE_LINE_H)

static const uint8_t style_color[ST_COUNT] = {
    UI_COL_TEXT,    /* ST_TEXT */
    UI_COL_YELLOW,  /* ST_HEADING */
    UI_COL_GREEN,   /* ST_LINK */
    UI_COL_SYSTEM,  /* ST_CODE */
    UI_COL_DIM,     /* ST_QUOTE */
    0xFF,           /* ST_EMPH: white, brighter than body text */
};

static uint8_t color_of(uint8_t style)
{
    style &= ST_MASK;
    return style < ST_COUNT ? style_color[style] : UI_COL_TEXT;
}

/* ========================================================================
 * Setup
 * ===================================================================== */

bool page_init(struct page *pg, size_t initial, size_t max)
{
    memset(pg, 0, sizeof(*pg));
    if (!content_init(&pg->cb, initial, max))
    {
        return false;
    }
    pg->lcap_initial = LINES_INITIAL;
    pg->lines = (struct page_line *)buf_alloc(LINES_INITIAL * sizeof(struct page_line));
    if (!pg->lines)
    {
        content_free(&pg->cb);
        return false;
    }
    pg->lcap = LINES_INITIAL;
    page_reset(pg);
    return true;
}

void page_free(struct page *pg)
{
    content_free(&pg->cb);
    if (pg->lines)
    {
        buf_free(pg->lines);
        pg->lines = NULL;
    }
}

void page_reset(struct page *pg)
{
    content_reset(&pg->cb);
    if (pg->lcap > pg->lcap_initial)
    {
        struct page_line *nl = (struct page_line *)buf_resize(
            pg->lines, pg->lcap_initial * sizeof(struct page_line));

        if (nl)
        {
            pg->lines = nl;
            pg->lcap = pg->lcap_initial;
        }
    }
    pg->nlines = 0;
    pg->lines_full = false;
    pg->scan = 0;
    pg->style = ST_TEXT;
    pg->gap = 0;
    pg->any_text = false;
    pg->open = false;
    pg->width = 0;
    pg->brk_off = 0;
    pg->top = 0;
    pg->dirty_from = PAGE_CLEAN;
    pg->repaint_all = true;
    pg->sel_off = PAGE_CLEAN;
    pg->sel_end = 0;
    html_begin(&pg->html, &pg->cb, false);
}

bool page_full(const struct page *pg)
{
    return pg->cb.full || pg->lines_full;
}

size_t page_total_lines(const struct page *pg)
{
    return pg->nlines + (pg->open ? 1u : 0u);
}

bool page_needs_paint(const struct page *pg)
{
    return pg->repaint_all || pg->dirty_from != PAGE_CLEAN;
}

void page_invalidate(struct page *pg)
{
    pg->repaint_all = true;
}

/* ========================================================================
 * Layout
 * ===================================================================== */

static bool push_line(struct page *pg, size_t off, uint8_t style, uint8_t kind)
{
    if (pg->lines_full)
    {
        return false;
    }
    if (pg->nlines == pg->lcap)
    {
        size_t ncap = pg->lcap * 2u;
        struct page_line *nl = (struct page_line *)buf_resize(
            pg->lines, ncap * sizeof(struct page_line));

        if (!nl)
        {
            pg->lines_full = true;
            return false;
        }
        pg->lines = nl;
        pg->lcap = ncap;
    }
    pg->lines[pg->nlines].off = off;
    pg->lines[pg->nlines].style = style;
    pg->lines[pg->nlines].kind = kind;
    pg->nlines++;
    return true;
}

static void open_line(struct page *pg, size_t off, uint8_t style, int width)
{
    pg->open = true;
    pg->open_off = off;
    pg->open_style = style;
    pg->width = width;
    pg->brk_off = 0;
}

/* First text after a boundary: apply the pending margin, then open a line. */
static void start_line(struct page *pg, size_t off)
{
    if (pg->any_text && pg->gap >= 2)
    {
        (void)push_line(pg, off, pg->style, PL_BLANK);
    }
    pg->gap = 0;
    pg->any_text = true;
    open_line(pg, off, pg->style, 0);
}

static void commit_line(struct page *pg)
{
    (void)push_line(pg, pg->open_off, pg->open_style, PL_TEXT);
    pg->open = false;
}

bool page_layout_step(struct page *pg, uint16_t budget)
{
    const char *b = pg->cb.buf;
    size_t len = pg->cb.len;
    size_t first = pg->nlines;      /* index of the open line, if any */
    size_t start = pg->scan;
    int space_w = (int)gfx_GetCharWidth(' ');

    while (pg->scan < len && budget && !pg->lines_full)
    {
        uint8_t c = (uint8_t)b[pg->scan];

        budget--;
        switch (c)
        {
        case CB_STYLE:
            if (pg->scan + 1 >= len)
            {
                goto out;   /* style byte not here yet */
            }
            pg->style = (uint8_t)b[pg->scan + 1];
            pg->scan += 2;
            continue;

        case CB_LINK:
        {
            /* Zero-width: skip the href record once it's all here. */
            const char *z = (const char *)memchr(b + pg->scan + 1, '\0',
                                                 len - pg->scan - 1);

            if (!z)
            {
                goto out;
            }
            pg->scan = (size_t)(z - b) + 1;
            continue;
        }

        case CB_LINE:
        case CB_PARA:
        {
            uint8_t gap = c == CB_PARA ? 2u : 1u;

            if (pg->open)
            {
                commit_line(pg);
            }
            if (gap > pg->gap)
            {
                pg->gap = gap;
            }
            pg->scan++;
            continue;
        }

        case CB_BR:
            if (pg->open)
            {
                commit_line(pg);
            }
            else if (pg->any_text)
            {
                (void)push_line(pg, pg->scan, pg->style, PL_BLANK);
            }
            pg->gap = 0;
            pg->scan++;
            continue;

        case CB_HR:
            if (pg->open)
            {
                commit_line(pg);
            }
            (void)push_line(pg, pg->scan, pg->style, PL_HR);
            pg->any_text = true;
            pg->gap = 0;
            pg->scan++;
            continue;

        case ' ':
            if (!pg->open)
            {
                if (!(pg->style & ST_PRE))
                {
                    pg->scan++;     /* no leading spaces outside <pre> */
                    continue;
                }
                start_line(pg, pg->scan);
            }
            pg->brk_off = pg->scan + 1;
            pg->brk_width = pg->width;
            pg->brk_style = pg->style;
            pg->width += space_w;
            pg->scan++;
            continue;

        default:
        {
            int cw;

            if (c < 0x20)
            {
                pg->scan++;
                continue;
            }
            if (!pg->open)
            {
                start_line(pg, pg->scan);
            }
            cw = (int)gfx_GetCharWidth((char)c);
            if (pg->width + cw > TEXT_MAX_W && pg->width > 0)
            {
                if (pg->brk_off > pg->open_off)
                {
                    /* Wrap after the last space; the word in progress moves
                     * down with what's been measured of it. */
                    size_t next = pg->brk_off;
                    uint8_t st = pg->brk_style;
                    int rest = pg->width - pg->brk_width - space_w;

                    commit_line(pg);
                    open_line(pg, next, st, rest);
                }
                else
                {
                    /* One word wider than the screen: cut it. */
                    commit_line(pg);
                    open_line(pg, pg->scan, pg->style, 0);
                }
            }
            pg->width += cw;
            pg->scan++;
            continue;
        }
        }
    }
out:
    if (pg->scan == start)
    {
        return false;
    }
    if (first < pg->dirty_from)
    {
        pg->dirty_from = first;
    }
    return true;
}

/* ========================================================================
 * Drawing
 * ===================================================================== */

static size_t link_end(const struct page *pg, size_t off);

static bool get_line(const struct page *pg, size_t idx, size_t *off,
                     size_t *end, uint8_t *style, uint8_t *kind)
{
    if (idx < pg->nlines)
    {
        *off = pg->lines[idx].off;
        *style = pg->lines[idx].style;
        *kind = pg->lines[idx].kind;
        if (idx + 1 < pg->nlines)
        {
            *end = pg->lines[idx + 1].off;
        }
        else
        {
            *end = pg->open ? pg->open_off : pg->scan;
        }
        return true;
    }
    if (idx == pg->nlines && pg->open)
    {
        *off = pg->open_off;
        *end = pg->scan;
        *style = pg->open_style;
        *kind = PL_TEXT;
        return true;
    }
    return false;
}

static void draw_row(const struct page *pg, uint8_t row)
{
    uint8_t y = (uint8_t)(UI_BODY_TOP + row * PAGE_LINE_H);
    size_t off, end, i;
    uint8_t style, kind;
    int x = TEXT_X;
    bool started = false;
    bool hl = false;

    gfx_SetColor(UI_COL_BG);
    gfx_FillRectangle_NoClip(0, y, SCROLL_X, PAGE_LINE_H);

    if (!get_line(pg, pg->top + row, &off, &end, &style, &kind))
    {
        return;
    }
    if (kind == PL_HR)
    {
        gfx_SetColor(UI_COL_SEP);
        gfx_HorizLine_NoClip(TEXT_X, y + PAGE_LINE_H / 2, TEXT_MAX_W);
        return;
    }
    if (kind != PL_TEXT)
    {
        return;
    }

    gfx_SetTextBGColor(UI_COL_BG);
    gfx_SetTextTransparentColor(UI_COL_TRANS);
    gfx_SetTextFGColor(color_of(style));
    gfx_SetTextXY(x, y + 1);
    for (i = off; i < end; i++)
    {
        uint8_t c = (uint8_t)pg->cb.buf[i];
        bool sel;
        int cw;

        if (c == CB_STYLE)
        {
            if (i + 1 < end)
            {
                style = (uint8_t)pg->cb.buf[++i];
                if (!hl)
                {
                    gfx_SetTextFGColor(color_of(style));
                }
            }
            continue;
        }
        if (c == CB_LINK)
        {
            /* skip the href; the loop's i++ steps over its NUL */
            i++;
            while (i < end && pg->cb.buf[i])
            {
                i++;
            }
            continue;
        }
        if (c < 0x20)
        {
            continue;
        }
        if (c == ' ' && !started && !(style & ST_PRE))
        {
            continue;
        }
        cw = (int)gfx_GetCharWidth((char)c);
        if (x + cw > TEXT_X + TEXT_MAX_W)
        {
            break;
        }

        /* The selected link is drawn inverted. */
        sel = pg->sel_off != PAGE_CLEAN && i > pg->sel_off && i < pg->sel_end;
        if (sel != hl)
        {
            hl = sel;
            gfx_SetTextBGColor(hl ? UI_COL_GREEN : UI_COL_BG);
            gfx_SetTextFGColor(hl ? UI_COL_BG : color_of(style));
        }
        started = true;
        gfx_PrintChar((char)c);
        x += cw;
    }
    if (hl)
    {
        gfx_SetTextBGColor(UI_COL_BG);
    }
}

/* ========================================================================
 * Links
 * ===================================================================== */

/* Content range drawn on screen: [*from, *to). */
static void visible_range(const struct page *pg, size_t *from, size_t *to)
{
    size_t last = pg->top + PAGE_ROWS;      /* first line below the screen */
    size_t end;
    uint8_t st, kind;

    if (!get_line(pg, pg->top, from, &end, &st, &kind))
    {
        *from = *to = pg->scan;
        return;
    }
    if (last < pg->nlines)
    {
        *to = pg->lines[last].off;
    }
    else if (last == pg->nlines && pg->open)
    {
        *to = pg->open_off;
    }
    else
    {
        *to = pg->scan;
    }
}

/* First CB_LINK at or after i, before to. Walks from a line start, so
 * every byte is a code, text, or href text (never 0x05/0x06). */
static size_t link_at_or_after(const struct page *pg, size_t i, size_t to)
{
    const char *b = pg->cb.buf;

    while (i < to)
    {
        uint8_t c = (uint8_t)b[i];

        if (c == CB_STYLE)
        {
            i += 2;
            continue;
        }
        if (c == CB_LINK)
        {
            return i;
        }
        i++;
    }
    return PAGE_CLEAN;
}

/* Where the link starting at off ends (its CB_LINK_END, or the next link). */
static size_t link_end(const struct page *pg, size_t off)
{
    const char *b = pg->cb.buf;
    size_t len = pg->cb.len;
    size_t i = off + 1;

    while (i < len && b[i])
    {
        i++;
    }
    for (i++; i < len; i++)
    {
        uint8_t c = (uint8_t)b[i];

        if (c == CB_STYLE)
        {
            i++;
        }
        else if (c == CB_LINK_END || c == CB_LINK)
        {
            return i;
        }
    }
    return len;
}

bool page_link_step(struct page *pg, int dir)
{
    size_t from, to, found = PAGE_CLEAN;
    bool sel_visible;

    visible_range(pg, &from, &to);
    if (from >= to)
    {
        return false;
    }
    sel_visible = pg->sel_off != PAGE_CLEAN && pg->sel_off >= from && pg->sel_off < to;

    if (dir > 0)
    {
        /* Starting inside the selected link's href is safe: href bytes
         * are printable text. */
        found = link_at_or_after(pg, sel_visible ? pg->sel_off + 1 : from, to);
    }
    else
    {
        size_t limit = sel_visible ? pg->sel_off : to;
        size_t i = from;

        for (;;)
        {
            size_t l = link_at_or_after(pg, i, limit);

            if (l == PAGE_CLEAN)
            {
                break;
            }
            found = l;
            i = l + 1;
        }
    }
    if (found == PAGE_CLEAN)
    {
        return false;
    }
    pg->sel_off = found;
    pg->sel_end = link_end(pg, found);
    pg->repaint_all = true;
    return true;
}

bool page_link_selected(const struct page *pg)
{
    return pg->sel_off != PAGE_CLEAN;
}

void page_link_clear(struct page *pg)
{
    if (pg->sel_off != PAGE_CLEAN)
    {
        pg->sel_off = PAGE_CLEAN;
        pg->repaint_all = true;
    }
}

bool page_link_href(const struct page *pg, char *buf, size_t len)
{
    size_t i, n = 0;

    if (pg->sel_off == PAGE_CLEAN || len == 0)
    {
        return false;
    }
    for (i = pg->sel_off + 1; i < pg->cb.len && pg->cb.buf[i]; i++)
    {
        if (n + 1 >= len)
        {
            return false;
        }
        buf[n++] = pg->cb.buf[i];
    }
    buf[n] = '\0';
    return n > 0;
}

static void draw_scrollbar(const struct page *pg)
{
    size_t total = page_total_lines(pg);

    gfx_SetColor(UI_COL_BG);
    gfx_FillRectangle_NoClip(SCROLL_X, UI_BODY_TOP, PAGE_SCROLL_W, VIEW_H);
    if (total > PAGE_ROWS)
    {
        unsigned thumb_h = (unsigned)(VIEW_H * PAGE_ROWS / total);
        unsigned thumb_y;

        if (thumb_h < 6)
        {
            thumb_h = 6;
        }
        thumb_y = (unsigned)((VIEW_H - thumb_h) * pg->top / (total - PAGE_ROWS));
        gfx_SetColor(UI_COL_SEP);
        gfx_FillRectangle_NoClip(SCROLL_X, UI_BODY_TOP + thumb_y,
                                 PAGE_SCROLL_W, thumb_h);
    }
    gfx_BlitRectangle(gfx_buffer, SCROLL_X, UI_BODY_TOP, PAGE_SCROLL_W, VIEW_H);
}

void page_paint(struct page *pg)
{
    size_t from;
    uint8_t row;

    if (pg->repaint_all)
    {
        from = 0;
        /* The strip under the last full row is never drawn otherwise. */
        gfx_SetColor(UI_COL_BG);
        gfx_FillRectangle_NoClip(0, UI_BODY_TOP + VIEW_H, UI_W, UI_BODY_H - VIEW_H);
        ui_blit_rows(UI_BODY_TOP + VIEW_H, UI_BODY_H - VIEW_H);
    }
    else if (pg->dirty_from == PAGE_CLEAN)
    {
        return;
    }
    else if (pg->dirty_from < pg->top)
    {
        from = 0;
    }
    else
    {
        from = pg->dirty_from - pg->top;
    }

    if (pg->sel_off != PAGE_CLEAN)
    {
        /* The link's text may still be arriving. */
        pg->sel_end = link_end(pg, pg->sel_off);
    }
    if (from < PAGE_ROWS)
    {
        for (row = (uint8_t)from; row < PAGE_ROWS; row++)
        {
            draw_row(pg, row);
        }
        ui_blit_rows((uint8_t)(UI_BODY_TOP + from * PAGE_LINE_H),
                     (uint8_t)((PAGE_ROWS - from) * PAGE_LINE_H));
    }
    draw_scrollbar(pg);
    pg->dirty_from = PAGE_CLEAN;
    pg->repaint_all = false;
}

void page_scroll(struct page *pg, long delta)
{
    size_t total = page_total_lines(pg);
    long max_top = total > PAGE_ROWS ? (long)(total - PAGE_ROWS) : 0;
    long top = (long)pg->top + delta;

    if (top > max_top)
    {
        top = max_top;
    }
    if (top < 0)
    {
        top = 0;
    }
    if ((size_t)top == pg->top)
    {
        return;
    }

    if ((top == (long)pg->top + 1 || top == (long)pg->top - 1) && !pg->repaint_all)
    {
        /* One line: move what's on screen and draw only the new row. */
        bool down = top > (long)pg->top;

        gfx_SetClipRegion(0, UI_BODY_TOP, SCROLL_X, UI_BODY_TOP + VIEW_H);
        if (down)
        {
            gfx_ShiftUp(PAGE_LINE_H);
        }
        else
        {
            gfx_ShiftDown(PAGE_LINE_H);
        }
        gfx_SetClipRegion(0, 0, UI_W, UI_H);
        pg->top = (size_t)top;
        draw_row(pg, down ? (uint8_t)(PAGE_ROWS - 1) : 0u);
        ui_blit_rows(UI_BODY_TOP, VIEW_H);
        draw_scrollbar(pg);
        return;
    }
    pg->top = (size_t)top;
    pg->repaint_all = true;
}
