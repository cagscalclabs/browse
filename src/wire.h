#ifndef WIRE_H
#define WIRE_H

/* Screen, lifecycle and console helpers shared with the other lwIP-CE apps
 * (irce, discord-ce), trimmed to what the browser uses. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <ti/getcsc.h>
#include <ti/getkey.h>
#include <graphx.h>
#include <lwip.h>

/* -----------------------------------------------------------------------
 * Screen layout
 * --------------------------------------------------------------------- */
#define UI_W            320
#define UI_H            240
#define UI_FONT_H       8       /* px per console text row               */
#define UI_PAD          3       /* left/right gutter                      */

/* Status bar: 1 row + 1px separator below */
#define UI_BAR_Y        0
#define UI_BAR_H        (UI_FONT_H + 2)
#define UI_BAR_SEP_Y    (UI_BAR_H)

/* Everything below the bar */
#define UI_BODY_TOP     (UI_BAR_SEP_Y + 1)
#define UI_BODY_BOT     UI_H
#define UI_BODY_H       (UI_BODY_BOT - UI_BODY_TOP)

/* Stats overlay: right-aligned, bottom rows of the body */
#define UI_STATS_LINES  6
#define UI_STATS_X      182

/* -----------------------------------------------------------------------
 * Palette colour indices (default 8bpp palette)
 * --------------------------------------------------------------------- */
#define UI_COL_BG        0x09   /* dark navy                              */
#define UI_COL_BAR_BG    0x29   /* slightly lighter navy for bar          */
#define UI_COL_SEP       0x49   /* mid-blue separator line                */
#define UI_COL_TEXT      0xDF   /* text foreground                        */
#define UI_COL_DIM       0xB6   /* mid-grey                               */
#define UI_COL_SYSTEM    0x3E   /* system lines                           */
#define UI_COL_GREEN     0x03   /* bright green                           */
#define UI_COL_ERROR     0xE0   /* red                                    */
#define UI_COL_YELLOW    0xE7   /* yellow                                 */
#define UI_COL_TLS_ON    0x03   /* green — TLS badge                      */
#define UI_COL_TLS_OFF   0xB6   /* grey — plain TCP badge                 */

/* Transparent sentinel — must not collide with any real colour we use   */
#define UI_COL_TRANS     0xFE

/* -----------------------------------------------------------------------
 * Text input (URL entry)
 * --------------------------------------------------------------------- */
enum ui_input_mode
{
    UI_INPUT_LOWER = 0,
    UI_INPUT_UPPER,
    UI_INPUT_NUMERIC,
};

/* -----------------------------------------------------------------------
 * UI state
 *
 * Everything the screen helpers remember, in one struct the program owns
 * (browse keeps it in main()'s frame and passes it down), so there is no
 * mutable global state. It can't come from mem_request(): the screen is in
 * use before lwIP has started.
 * --------------------------------------------------------------------- */
typedef struct
{
    char title[48];         /* page <title>, or the host until one arrives */
    char state[20];         /* right side: "connect", "4.2K", "done", ...  */
    uint8_t state_color;
    bool use_tls;
    bool show_badge;        /* hide TLS/TCP while no page is open          */
} ui_bar_state_t;

struct ui
{
    ui_bar_state_t bar;
    bool stack_running;     /* lwIP started: ui_finish() stops it          */
    bool gfx_running;
    bool stats_visible;
    uint8_t stats_loop_cnt;
    uint8_t scroll_row;     /* console cursor                              */
};

void ui_bar_draw(struct ui *ui);                /* draw and blit */
void ui_blit_rows(uint8_t y, uint8_t count);

/* Lifecycle */
void ui_gfx_start(struct ui *ui);
void ui_gfx_stop(struct ui *ui);
int  ui_finish(struct ui *ui, int code);       /* stop lwIP and graphics */

/* Console in the body area (setup and error screens) */
void ui_clear(struct ui *ui);
void ui_line(struct ui *ui, const char *text);
void ui_line_color(struct ui *ui, const char *text, uint8_t color);
void ui_line_wrapped(struct ui *ui, const char *text, uint8_t color);
void ui_wait_key(struct ui *ui);
void ui_show(struct ui *ui, const char *line1, const char *line2);
void ui_show_and_wait(struct ui *ui, const char *line1, const char *line2);

/* Stats overlay (toggled with Stat). ui_mem_stats_tick() returns true when
 * the overlay was just hidden, so the caller should repaint under it. */
void ui_draw_mem_stats(struct ui *ui);
bool ui_mem_stats_tick(struct ui *ui, uint8_t key);

/* Keys */
char key_to_char(uint8_t key, uint8_t mode);

/* Socket helpers */
const char *ui_socket_status_name(lwip_status_t status);

#endif /* WIRE_H */
