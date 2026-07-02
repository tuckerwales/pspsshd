/*
 * Software framebuffer GUI for the PSP SSH server.
 *
 * The drawing core (colours, primitives, font, compose_frame) is plain C and
 * compiles on the host for previewing. Everything that touches PSP hardware
 * (VRAM, sceDisplay*) is guarded by UI_HOST_PREVIEW so the preview harness can
 * pull in this file and render straight to a PNG.
 */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#ifndef UI_HOST_PREVIEW
#include <pspdisplay.h>
#include <pspge.h>
#include <pspkernel.h>
#endif

#include "ui.h"
#include "font_8x12.h"

#ifdef UI_HOST_PREVIEW
/* On-device these come from the PSP SDK's <psptypes.h> (via pspge.h). */
typedef unsigned int  u32;
typedef unsigned char u8;
#endif

/* ------------------------------------------------------------------ layout */

#define SCR_W 480
#define SCR_H 272
#define BUF_W 512 /* framebuffer line stride in pixels */

#define FRAME_SIZE (BUF_W * SCR_H * 4)

#define LOG_CAP 96  /* ring buffer capacity (lines kept) */
#define LOG_COLS 88 /* max stored characters per line + NUL */

/* ------------------------------------------------------------------- model */

typedef struct {
    UiState state;
    char ip[40];
    int port;
    char user[32];
    char build[40];
    int clients_active;
    int clients_total;

    char log[LOG_CAP][LOG_COLS];
    int log_head;  /* index of next slot to write */
    int log_count; /* number of committed lines (<= LOG_CAP) */
    char pending[LOG_COLS];
    int pending_len;

    unsigned tick; /* advanced each render, drives the LED pulse */
} UiModel;

static UiModel g;

/* ------------------------------------------------------------------ colours */

/* PSP framebuffer is ABGR8888: byte order R,G,B,A from the low bits. */
static inline u32 rgb(int r, int g_, int b)
{
    return 0xFF000000u | ((u32)(b & 0xFF) << 16) | ((u32)(g_ & 0xFF) << 8) |
           (u32)(r & 0xFF);
}

/* Blend two opaque colours: t in [0,256], 0 => a, 256 => b. */
static u32 mix(u32 a, u32 b, int t)
{
    int ra = a & 0xFF, ga = (a >> 8) & 0xFF, ba = (a >> 16) & 0xFF;
    int rb = b & 0xFF, gb = (b >> 8) & 0xFF, bb = (b >> 16) & 0xFF;
    int r = ra + (rb - ra) * t / 256;
    int gg = ga + (gb - ga) * t / 256;
    int bl = ba + (bb - ba) * t / 256;
    return rgb(r, gg, bl);
}

#define C_BG_TOP rgb(9, 12, 26)
#define C_BG_BOT rgb(20, 25, 50)
#define C_PANEL rgb(21, 27, 52)
#define C_PANEL_HDR rgb(27, 34, 64)
#define C_BORDER rgb(46, 57, 108)
#define C_INSET rgb(12, 16, 34)
#define C_HEAD rgb(120, 134, 200)
#define C_LABEL rgb(122, 134, 172)
#define C_TEXT rgb(224, 231, 255)
#define C_CYAN rgb(84, 214, 233)
#define C_GREEN rgb(64, 220, 138)
#define C_AMBER rgb(240, 182, 72)
#define C_RED rgb(240, 96, 104)
#define C_BLUE rgb(96, 165, 240)
#define C_GRAY rgb(120, 130, 158)

/* ------------------------------------------------------------- primitives */

static u32* s_buf; /* target for the primitives below */

static inline void put(int x, int y, u32 c)
{
    if ((unsigned)x < SCR_W && (unsigned)y < SCR_H) {
        s_buf[y * BUF_W + x] = c;
    }
}

static void fill(int x, int y, int w, int h, u32 c)
{
    int yy, xx;
    for (yy = y; yy < y + h; ++yy) {
        if ((unsigned)yy >= SCR_H) {
            continue;
        }
        for (xx = x; xx < x + w; ++xx) {
            if ((unsigned)xx < SCR_W) {
                s_buf[yy * BUF_W + xx] = c;
            }
        }
    }
}

/* Vertical gradient fill. */
static void vgrad(int x, int y, int w, int h, u32 top, u32 bot)
{
    int yy;
    for (yy = 0; yy < h; ++yy) {
        u32 c = mix(top, bot, h > 1 ? yy * 256 / (h - 1) : 0);
        fill(x, y + yy, w, 1, c);
    }
}

/* Filled rounded rectangle. */
static void round_fill(int x, int y, int w, int h, int r, u32 c)
{
    int yy;
    if (r * 2 > w) {
        r = w / 2;
    }
    if (r * 2 > h) {
        r = h / 2;
    }
    for (yy = 0; yy < h; ++yy) {
        int inset = 0;
        int dy = -1;
        if (yy < r) {
            dy = r - 1 - yy;
        }
        else if (yy >= h - r) {
            dy = yy - (h - r);
        }
        if (dy >= 0) {
            /* widest x still inside the corner circle of radius r */
            int dx = 0;
            while ((r - 1 - dx) * (r - 1 - dx) + dy * dy >= r * r &&
                   dx < r) {
                ++dx;
            }
            inset = dx;
        }
        fill(x + inset, y + yy, w - 2 * inset, 1, c);
    }
}

/* Filled circle centred on (cx,cy). */
static void disc(int cx, int cy, int r, u32 c)
{
    int yy, xx;
    for (yy = -r; yy <= r; ++yy) {
        for (xx = -r; xx <= r; ++xx) {
            if (xx * xx + yy * yy <= r * r) {
                put(cx + xx, cy + yy, c);
            }
        }
    }
}

/* Circle outline (annulus between r-1 and r). */
static void ring(int cx, int cy, int r, u32 c)
{
    int yy, xx;
    int outer = r * r;
    int inner = (r - 1) * (r - 1);
    for (yy = -r; yy <= r; ++yy) {
        for (xx = -r; xx <= r; ++xx) {
            int d = xx * xx + yy * yy;
            if (d <= outer && d >= inner) {
                put(cx + xx, cy + yy, c);
            }
        }
    }
}

/* ------------------------------------------------------------------- text */

/* Draw one glyph, scaled by an integer factor. */
static void glyph(int x, int y, char ch, u32 c, int scale)
{
    const u8* g_;
    int row, col;
    if ((u8)ch < FONT_FIRST || (u8)ch > FONT_LAST) {
        ch = ' ';
    }
    g_ = font_8x12[(u8)ch - FONT_FIRST];
    for (row = 0; row < FONT_H; ++row) {
        u8 bits = g_[row];
        if (bits == 0) {
            continue;
        }
        for (col = 0; col < FONT_W; ++col) {
            if (bits & (0x80 >> col)) {
                if (scale == 1) {
                    put(x + col, y + row, c);
                }
                else {
                    fill(x + col * scale, y + row * scale, scale, scale, c);
                }
            }
        }
    }
}

/* Draw a string; stops at x_max (exclusive) if non-zero. Returns end x. */
static int text_clip(int x, int y, const char* s, u32 c, int scale, int x_max)
{
    int adv = FONT_W * scale;
    while (*s) {
        if (x_max && x + adv > x_max) {
            break;
        }
        glyph(x, y, *s++, c, scale);
        x += adv;
    }
    return x;
}

static int text(int x, int y, const char* s, u32 c, int scale)
{
    return text_clip(x, y, s, c, scale, 0);
}

static int text_w(const char* s, int scale)
{
    return (int)strlen(s) * FONT_W * scale;
}

/* ------------------------------------------------------ state presentation */

static u32 state_color(UiState st)
{
    switch (st) {
    case UI_STATE_BOOT: return C_BLUE;
    case UI_STATE_NET: return C_AMBER;
    case UI_STATE_LISTENING: return C_GREEN;
    case UI_STATE_CLIENT: return C_CYAN;
    case UI_STATE_STOPPED: return C_GRAY;
    case UI_STATE_ERROR: return C_RED;
    }
    return C_GRAY;
}

static const char* state_label(UiState st)
{
    switch (st) {
    case UI_STATE_BOOT: return "BOOT";
    case UI_STATE_NET: return "CONNECTING";
    case UI_STATE_LISTENING: return "LISTENING";
    case UI_STATE_CLIENT: return "CLIENT";
    case UI_STATE_STOPPED: return "STOPPED";
    case UI_STATE_ERROR: return "ERROR";
    }
    return "?";
}

/* ---------------------------------------------------------------- widgets */

static void panel(int x, int y, int w, int h, const char* title)
{
    round_fill(x, y, w, h, 6, C_BORDER);       /* border ring */
    round_fill(x + 1, y + 1, w - 2, h - 2, 5, C_PANEL);
    if (title) {
        text(x + 12, y + 8, title, C_HEAD, 1);
        /* thin accent tick to the left of the heading */
        fill(x + 6, y + 9, 2, 9, mix(C_PANEL, C_CYAN, 180));
    }
}

/* label: value row inside a panel */
static void kv(int x, int y, const char* k, const char* v, u32 vc)
{
    text(x, y, k, C_LABEL, 1);
    text_clip(x + 66, y, v ? v : "-", vc, 1, x + 66 + 152);
}

/* small key-cap pill used in the footer hint bar */
static int keycap(int x, int y, const char* label)
{
    int w = text_w(label, 1) + 12;
    round_fill(x, y, w, 16, 4, mix(C_PANEL, C_BORDER, 180));
    round_fill(x + 1, y + 1, w - 2, 14, 3, C_PANEL_HDR);
    text(x + 6, y + 3, label, C_TEXT, 1);
    return x + w;
}

/* -------------------------------------------------------------- log render */

/* Collect up to `max` most-recent log lines (oldest first) into out[]. */
static int gather_log(const char* out[], int max)
{
    int total = g.log_count + (g.pending_len > 0 ? 1 : 0);
    int show = total < max ? total : max;
    int start = total - show;
    int i;
    for (i = 0; i < show; ++i) {
        int idx = start + i;
        if (idx < g.log_count) {
            int slot = (g.log_head - g.log_count + idx + LOG_CAP * 2) % LOG_CAP;
            out[i] = g.log[slot];
        }
        else {
            out[i] = g.pending;
        }
    }
    return show;
}

/* ---------------------------------------------------------- compose_frame */

static void compose_frame(u32* buf)
{
    u32 accent;
    int lx, rx, py, pw;

    s_buf = buf;

    /* backdrop */
    vgrad(0, 0, SCR_W, SCR_H, C_BG_TOP, C_BG_BOT);
    /* faint vignette line at the very top for depth */
    fill(0, 0, SCR_W, 1, mix(C_BG_TOP, rgb(0, 0, 0), 120));

    accent = state_color(g.state);

    /* ---- header bar ---- */
    round_fill(10, 8, 460, 38, 8, C_BORDER);
    round_fill(11, 9, 458, 36, 7, C_PANEL_HDR);
    vgrad(11, 9, 458, 18, C_PANEL_HDR, C_PANEL); /* subtle top sheen */
    /* accent underline */
    fill(11, 45, 458, 1, mix(C_PANEL_HDR, accent, 120));

    /* status LED with a soft pulsing glow */
    {
        int cx = 32, cy = 27;
        int pulse = (g.tick % 64);
        int glow = pulse < 32 ? pulse : 63 - pulse; /* 0..31 triangle */
        disc(cx, cy, 9, mix(C_PANEL_HDR, accent, 40 + glow));
        disc(cx, cy, 6, accent);
        disc(cx - 2, cy - 2, 2, mix(accent, rgb(255, 255, 255), 150));
        ring(cx, cy, 9, mix(C_PANEL_HDR, accent, 90));
    }

    /* title */
    text(50, 15, "PSP SSH SERVER", C_TEXT, 2);

    /* state badge (right aligned) */
    {
        const char* lbl = state_label(g.state);
        int bw = text_w(lbl, 1) + 20;
        int bx = 468 - bw;
        round_fill(bx, 18, bw, 18, 8, mix(C_PANEL_HDR, accent, 70));
        round_fill(bx + 1, 19, bw - 2, 16, 7, mix(C_PANEL, accent, 34));
        disc(bx + 10, 27, 3, accent);
        text(bx + 17, 21, lbl, mix(C_TEXT, accent, 90), 1);
    }

    /* ---- info panels ---- */
    lx = 10;
    rx = 246;
    pw = 224;
    py = 52;
    panel(lx, py, pw, 66, "CONNECTION");
    panel(rx, py, pw, 66, "SESSION");

    {
        char portbuf[16];
        snprintf(portbuf, sizeof(portbuf), "%d", g.port);
        kv(lx + 12, py + 26, "IP", g.ip[0] ? g.ip : "...", C_TEXT);
        kv(lx + 12, py + 40, "Port", g.port > 0 ? portbuf : "...", C_TEXT);
        kv(lx + 12, py + 54, "Cipher", "AES-GCM", C_CYAN);
    }
    {
        char cbuf[24];
        snprintf(cbuf, sizeof(cbuf), "%d active / %d", g.clients_active,
                 g.clients_total);
        kv(rx + 12, py + 26, "User", g.user[0] ? g.user : "-", C_TEXT);
        kv(rx + 12, py + 40, "Auth", "password", C_TEXT);
        kv(rx + 12, py + 54, "Peers", cbuf, C_TEXT);
    }

    /* ---- ssh command strip ---- */
    {
        int sy = 124, sh = 22;
        char cmd[96];
        round_fill(10, sy, 460, sh, 6, C_BORDER);
        round_fill(11, sy + 1, 458, sh - 2, 5, C_INSET);
        text(20, sy + 6, "$", C_GREEN, 1);
        if (g.ip[0]) {
            snprintf(cmd, sizeof(cmd), "ssh -p %d %s@%s", g.port,
                     g.user[0] ? g.user : "psp", g.ip);
        }
        else {
            snprintf(cmd, sizeof(cmd), "waiting for network...");
        }
        text_clip(36, sy + 6, cmd, C_CYAN, 1, 464);
    }

    /* ---- activity log ---- */
    {
        int ly = 150, lh = SCR_H - ly - 22;
        const char* lines[16];
        int n, i;
        int row_h = 11;
        int max_rows = (lh - 22) / row_h;
        if (max_rows > 16) {
            max_rows = 16;
        }
        panel(10, ly, 460, lh, "ACTIVITY LOG");
        n = gather_log(lines, max_rows);
        for (i = 0; i < n; ++i) {
            int ty = ly + 22 + i * row_h;
            int newest = (i == n - 1);
            u32 col = newest ? C_TEXT : mix(C_TEXT, C_BG_BOT, 96);
            text(22, ty, ">", mix(C_CYAN, C_BG_BOT, newest ? 0 : 110), 1);
            text_clip(34, ty, lines[i], col, 1, 464);
        }
    }

    /* ---- footer hint bar ---- */
    {
        int fy = SCR_H - 16;
        int x = keycap(10, fy, "START");
        x = text(x + 6, fy + 3, "stop", C_LABEL, 1);
        x = keycap(x + 10, fy, "HOME");
        x = text(x + 6, fy + 3, "quit", C_LABEL, 1);
        if (g.build[0]) {
            char b[48];
            int bx;
            snprintf(b, sizeof(b), "build %s", g.build);
            bx = 470 - text_w(b, 1);
            text(bx, fy + 3, b, mix(C_LABEL, C_BG_BOT, 90), 1);
        }
    }
}

/* ---------------------------------------------------------------- logging */

static void log_commit(const char* s)
{
    size_t n = strlen(s);
    if (n >= LOG_COLS) {
        n = LOG_COLS - 1;
    }
    memcpy(g.log[g.log_head], s, n);
    g.log[g.log_head][n] = '\0';
    g.log_head = (g.log_head + 1) % LOG_CAP;
    if (g.log_count < LOG_CAP) {
        g.log_count++;
    }
}

static void log_putc(char c)
{
    if (c == '\r') {
        return;
    }
    if (c == '\n') {
        log_commit(g.pending);
        g.pending_len = 0;
        g.pending[0] = '\0';
        return;
    }
    if (c == '\t') {
        c = ' ';
    }
    if (g.pending_len < LOG_COLS - 1) {
        g.pending[g.pending_len++] = c;
        g.pending[g.pending_len] = '\0';
    }
}

/* ------------------------------------------------------- public API (data) */

void ui_set_state(UiState state)
{
    g.state = state;
    ui_render();
}

void ui_set_build(const char* build_id)
{
    if (build_id) {
        strncpy(g.build, build_id, sizeof(g.build) - 1);
        g.build[sizeof(g.build) - 1] = '\0';
    }
}

void ui_set_network(const char* ip, int port, const char* user)
{
    if (ip) {
        strncpy(g.ip, ip, sizeof(g.ip) - 1);
        g.ip[sizeof(g.ip) - 1] = '\0';
    }
    g.port = port;
    if (user) {
        strncpy(g.user, user, sizeof(g.user) - 1);
        g.user[sizeof(g.user) - 1] = '\0';
    }
    ui_render();
}

void ui_set_clients(int active, int total)
{
    g.clients_active = active;
    g.clients_total = total;
    ui_render();
}

void ui_logf(const char* fmt, ...)
{
    char buf[512];
    va_list args;
    const char* p;

    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    for (p = buf; *p; ++p) {
        log_putc(*p);
    }
    /* Treat each call as a discrete log line: flush any text that was not
     * newline-terminated so callers do not have to remember the '\n'. */
    if (g.pending_len > 0) {
        log_commit(g.pending);
        g.pending_len = 0;
        g.pending[0] = '\0';
    }
    ui_render();
}

/* --------------------------------------------------- display / presentation */

#ifndef UI_HOST_PREVIEW

static u32 s_vram_base;
static int s_backbuf; /* frame index we draw into next */

static u32* frame_draw_ptr(int i)
{
    /* uncached mirror so CPU writes are immediately visible */
    return (u32*)(0x40000000u | (s_vram_base + (u32)i * FRAME_SIZE));
}

static void* frame_disp_ptr(int i)
{
    return (void*)(s_vram_base + (u32)i * FRAME_SIZE);
}

void ui_init(void)
{
    memset(&g, 0, sizeof(g));
    g.state = UI_STATE_BOOT;

    s_vram_base = (u32)(unsigned long)sceGeEdramGetAddr();
    s_backbuf = 1;

    sceDisplaySetMode(0, SCR_W, SCR_H);

    /* paint both buffers once so nothing garbage flashes on first flip */
    compose_frame(frame_draw_ptr(0));
    compose_frame(frame_draw_ptr(1));
    sceDisplaySetFrameBuf(frame_disp_ptr(0), BUF_W,
                          PSP_DISPLAY_PIXEL_FORMAT_8888,
                          PSP_DISPLAY_SETBUF_IMMEDIATE);
}

void ui_render(void)
{
    int b = s_backbuf;
    g.tick++;
    compose_frame(frame_draw_ptr(b));
    sceDisplayWaitVblankStart();
    sceDisplaySetFrameBuf(frame_disp_ptr(b), BUF_W,
                          PSP_DISPLAY_PIXEL_FORMAT_8888,
                          PSP_DISPLAY_SETBUF_NEXTFRAME);
    s_backbuf = b ^ 1;
}

#endif /* !UI_HOST_PREVIEW */
