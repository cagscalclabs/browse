#include "wire.h"

/* -----------------------------------------------------------------------
 * Partial blits: only touched rows go to the LCD.
 * --------------------------------------------------------------------- */
void ui_blit_rows(uint8_t y, uint8_t count)
{
    if (count == 0) return;
    gfx_BlitLines(gfx_buffer, y, count);
}

/* -----------------------------------------------------------------------
 * Status bar
 * --------------------------------------------------------------------- */
void ui_bar_draw(struct ui *ui)
{
    int txt_y = UI_BAR_Y + 1;
    int right = UI_W - UI_PAD;
    int max_title_w;
    char title[sizeof(ui->bar.title)];
    size_t len;

    gfx_SetColor(UI_COL_BAR_BG);
    gfx_FillRectangle_NoClip(0, UI_BAR_Y, UI_W, UI_BAR_H);
    gfx_SetColor(UI_COL_SEP);
    gfx_HorizLine_NoClip(0, UI_BAR_SEP_Y, UI_W);

    gfx_SetTextTransparentColor(UI_COL_TRANS);
    gfx_SetTextBGColor(UI_COL_BAR_BG);

    /* Right side, drawn first so the title knows how much room is left:
     * [TLS|TCP] state */
    if (ui->bar.state[0])
    {
        right -= (int)gfx_GetStringWidth(ui->bar.state);
        gfx_SetTextFGColor(ui->bar.state_color ? ui->bar.state_color : UI_COL_DIM);
        gfx_PrintStringXY(ui->bar.state, right, txt_y);
        right -= 4;
    }
    if (ui->bar.show_badge)
    {
        const char *badge = ui->bar.use_tls ? "TLS" : "TCP";

        right -= (int)gfx_GetStringWidth(badge);
        gfx_SetTextFGColor(ui->bar.use_tls ? UI_COL_TLS_ON : UI_COL_TLS_OFF);
        gfx_PrintStringXY(badge, right, txt_y);
        right -= 4;
    }

    /* Left: title, cut with ".." if it doesn't fit */
    max_title_w = right - UI_PAD;
    snprintf(title, sizeof(title), "%s", ui->bar.title[0] ? ui->bar.title : "browse");
    len = strlen(title);
    if ((int)gfx_GetStringWidth(title) > max_title_w)
    {
        int dots = (int)gfx_GetStringWidth("..");

        while (len > 0 && (int)gfx_GetStringWidth(title) + dots > max_title_w)
        {
            title[--len] = '\0';
        }
        strcat(title, "..");
    }
    gfx_SetTextFGColor(UI_COL_YELLOW);
    gfx_PrintStringXY(title, UI_PAD, txt_y);

    ui_blit_rows(UI_BAR_Y, UI_BAR_H + 1);
}

/* -----------------------------------------------------------------------
 * gfx / stack lifecycle
 * --------------------------------------------------------------------- */
void ui_gfx_start(struct ui *ui)
{
    if (ui->gfx_running) return;
    gfx_Begin();
    gfx_SetDefaultPalette(gfx_8bpp);
    gfx_SetDrawBuffer();
    gfx_FillScreen(UI_COL_BG);
    gfx_SetTextTransparentColor(UI_COL_TRANS);
    gfx_SetTextBGColor(UI_COL_BG);
    gfx_SetTextFGColor(UI_COL_TEXT);
    gfx_BlitBuffer();
    ui->gfx_running = true;
}

void ui_gfx_stop(struct ui *ui)
{
    if (!ui->gfx_running) return;
    ui->gfx_running = false;
    gfx_End();
}

int ui_finish(struct ui *ui, int code)
{
    if (ui->stack_running) {
        ui->stack_running = false;
        lwip_stop();
    }
    ui_gfx_stop(ui);
    return code;
}

/* -----------------------------------------------------------------------
 * Console (setup / error screens), in the body area
 * --------------------------------------------------------------------- */
void ui_clear(struct ui *ui)
{
    gfx_SetColor(UI_COL_BG);
    gfx_FillRectangle_NoClip(0, UI_BODY_TOP, UI_W, UI_BODY_H);
    ui->scroll_row = UI_BODY_TOP + 2;
    ui_bar_draw(ui);
    ui_blit_rows(UI_BODY_TOP, UI_BODY_H);
}

/* One console row of the first n characters of text. */
static void ui_line_n(struct ui *ui, const char *text, size_t n, uint8_t color)
{
    if ((unsigned)ui->scroll_row + UI_FONT_H > (unsigned)UI_BODY_BOT) {
        ui_clear(ui);
    }
    gfx_SetColor(UI_COL_BG);
    gfx_FillRectangle_NoClip(0, ui->scroll_row, UI_W, UI_FONT_H);
    gfx_SetTextFGColor(color);
    gfx_SetTextBGColor(UI_COL_BG);
    gfx_SetTextTransparentColor(UI_COL_TRANS);
    gfx_SetTextXY(UI_PAD, ui->scroll_row);
    while (n--) gfx_PrintChar(*text++);
    ui_blit_rows(ui->scroll_row, UI_FONT_H);
    ui->scroll_row = (uint8_t)(ui->scroll_row + UI_FONT_H + 1);
}

void ui_line_color(struct ui *ui, const char *text, uint8_t color)
{
    if (!text) text = "";
    ui_line_n(ui, text, strlen(text), color);
}

void ui_line(struct ui *ui, const char *text)
{
    ui_line_color(ui, text, UI_COL_TEXT);
}

/* Character-wrapped (URLs have no spaces to break at). */
void ui_line_wrapped(struct ui *ui, const char *text, uint8_t color)
{
    const unsigned max_w = UI_W - (unsigned)UI_PAD * 2u;

    if (!text || !*text) { ui_line_n(ui, "", 0, color); return; }
    while (*text) {
        size_t n = 0;
        unsigned w = 0;

        while (text[n]) {
            unsigned cw = gfx_GetCharWidth(text[n]);
            if (w + cw > max_w) break;
            w += cw;
            n++;
        }
        if (n == 0) n = 1;
        ui_line_n(ui, text, n, color);
        text += n;
    }
}

void ui_wait_key(struct ui *ui)
{
    ui_line(ui, "");
    ui_line_color(ui, "Press any key", UI_COL_DIM);
    while (os_GetCSC()) {}
    while (!os_GetCSC()) {
        if (ui->stack_running) lwip_service_events();
    }
}

void ui_show(struct ui *ui, const char *line1, const char *line2)
{
    ui_clear(ui);
    if (line1) ui_line(ui, line1);
    if (line2) ui_line(ui, line2);
}

void ui_show_and_wait(struct ui *ui, const char *line1, const char *line2)
{
    ui_show(ui, line1, line2);
    ui_wait_key(ui);
}

/* -----------------------------------------------------------------------
 * Stats overlay
 * --------------------------------------------------------------------- */
static unsigned s_pct(size_t used, size_t total)
{
    if (total == 0) return 0;
    if (used > total) used = total;
    return (unsigned)((used * 100u) / total);
}

static void s_fmt_k(char *buf, size_t blen, size_t bytes)
{
    snprintf(buf, blen, "%u.%uK",
             (unsigned)(bytes / 1024u),
             (unsigned)(((bytes % 1024u) * 10u) / 1024u));
}

static uint8_t s_stats_top(void)
{
    return (uint8_t)(UI_BODY_BOT - UI_FONT_H * UI_STATS_LINES);
}

static void s_stats_row(uint8_t y, const char *text)
{
    int w = (int)gfx_GetStringWidth(text);

    gfx_SetColor(UI_COL_BAR_BG);
    gfx_FillRectangle_NoClip(UI_STATS_X, y, UI_W - UI_STATS_X, UI_FONT_H);
    gfx_SetTextFGColor(UI_COL_DIM);
    gfx_SetTextBGColor(UI_COL_BAR_BG);
    gfx_SetTextTransparentColor(UI_COL_TRANS);
    gfx_PrintStringXY(text, UI_W - 2 - w, y);
}

void ui_draw_mem_stats(struct ui *ui)
{
    struct mem_accounting_stats stats;
    char u[12], t[12], line[32];
    uint8_t y = s_stats_top();

    if (!ui->stats_visible) return;
    if (!mem_get_stats(&stats)) return;

#define STAT_ROW(label, used_f, total_f) \
    s_fmt_k(u, sizeof(u), (used_f)); \
    s_fmt_k(t, sizeof(t), (total_f)); \
    snprintf(line, sizeof(line), label ":%s/%s %u%%", u, t, \
             s_pct((used_f), (total_f))); \
    s_stats_row(y, line); y = (uint8_t)(y + UI_FONT_H)

    STAT_ROW("P", stats.pbuf_pool_used, stats.pbuf_pool_size);
    STAT_ROW("T", stats.tls_used, stats.tls_limit);
    STAT_ROW("H", stats.heap_used, stats.heap_limit);
    STAT_ROW("R", stats.rx_ring_used, stats.rx_ring_size);
    STAT_ROW("C", stats.socket_ring_used, stats.socket_ring_size);
#undef STAT_ROW
    s_fmt_k(u, sizeof(u), stats.user_reserved);
    snprintf(line, sizeof(line), "U:%s", u);
    s_stats_row(y, line);

    ui_blit_rows(s_stats_top(), UI_FONT_H * UI_STATS_LINES);
}

bool ui_mem_stats_tick(struct ui *ui, uint8_t key)
{
    if (key == sk_Stat) {
        ui->stats_visible = !ui->stats_visible;
        if (!ui->stats_visible) return true;
        ui_draw_mem_stats(ui);
        return false;
    }
    if (ui->stats_visible && ++ui->stats_loop_cnt >= 12) {
        ui->stats_loop_cnt = 0;
        ui_draw_mem_stats(ui);
    }
    return false;
}

/* -----------------------------------------------------------------------
 * Key → char mapping
 * --------------------------------------------------------------------- */
char key_to_char(uint8_t key, uint8_t mode)
{
    static const char ascii_mapping[3][39] = {
        "\"wrmh\0\0?\0vqlg\0\0.zupkfc\0 ytojeb\0\0xsnida",
        "\"WRMH\0\0?\0VQLG\0\0:ZUPKFC\0 YTOJEB\0\0XSNIDA",
        ("+-*/^\0\0?369)\0\0\0.258(\0\0\0" "0147,")
    };
    if (mode > UI_INPUT_NUMERIC || key < 0x0A || key > 0x2F)
        return '\0';
    return ascii_mapping[mode][key - 0x0A];
}

/* -----------------------------------------------------------------------
 * Socket helpers
 * --------------------------------------------------------------------- */
const char *ui_socket_status_name(lwip_status_t status)
{
    switch (status) {
    case LWIP_STATUS_INIT:       return "init";
    case LWIP_STATUS_WAITING_SERVICES: return "services";
    case LWIP_STATUS_RESOLVING:  return "dns";
    case LWIP_STATUS_CONNECTING: return "connect";
    case LWIP_STATUS_CONNECTED:  return "wait";
    case LWIP_STATUS_CLOSING:    return "closing";
    case LWIP_STATUS_CLOSED:     return "closed";
    case LWIP_STATUS_RESET:      return "reset";
    case LWIP_STATUS_ERROR:      return "error";
    default:                     return "?";
    }
}
