// BrainixKernel — sysmon.c
// BKOS System Monitor: CPU/RAM, task scheduler and zero-copy telemetry.
//
// All values come from src/sysinfo.c (SYS_SYSINFO / SYS_PROCINFO for userland).
// The window samples at most twice a second, so the 60 Hz redraw never walks
// page tables or the vault.

#include <stdint.h>
#include "sysmon.h"
#include "ui.h"
#include "fb.h"
#include "sysinfo.h"
#include "cpu.h"
#include "task.h"

#define CLR_BG       0xFF0D1520
#define CLR_CARD     0xFF141F2E
#define CLR_CARD_2   0xFF101A27
#define CLR_LINE     0xFF223044
#define CLR_FG       0xFFE6EDF5
#define CLR_DIM      0xFF8FA3B8
#define CLR_ACCENT   0xFF4A90E2
#define CLR_CYAN     0xFF56C8D8
#define CLR_GREEN    0xFF2ECC71
#define CLR_ORANGE   0xFFFFBD2E
#define CLR_RED      0xFFFF5F57
#define CLR_PURPLE   0xFFB07CE8

#define TAB_CPU   0
#define TAB_TASKS 1
#define TAB_ZC    2
#define TAB_COUNT 3

#define PROC_MAX 12

static int      g_tab;
static uint64_t g_refresh_ms;
static brainix_sysinfo_t g_info;
static brainix_proc_t    g_procs[PROC_MAX];
static uint32_t          g_proc_count;

static void str_copy(char *dst, const char *src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

void sysmon_init(void) {
    g_tab = TAB_CPU;
    g_refresh_ms = 0;
    g_proc_count = 0;
}

static void refresh(void) {
#ifndef CPU_HOST_TEST
    uint64_t now = now_ms();
    if (g_refresh_ms && now - g_refresh_ms < 700) return;
    g_refresh_ms = now ? now : 1;
#endif
    sysinfo_collect(&g_info, 0);
    g_proc_count = 0;
    while (g_proc_count < PROC_MAX) {
        brainix_proc_t p;
        if (sysinfo_proc(g_proc_count, &p) != 0) break;
        g_procs[g_proc_count++] = p;
    }
}

static void card(int x, int y, int w, int h, uint32_t fill) {
    fb_fill_round_rect_aa(x, y, w, h, 10, fill);
    fb_blend_round_rect_aa(x, y, w, h, 10, 0xFFFFFFFF, 8);
}

static void card_title(int x, int y, const char *title, uint32_t dot) {
    fb_fill_circle_aa(x + 4, y + 7, 3, dot);
    ui_text_small(x + 14, y, title, CLR_DIM, 0);
}

static int tab_width(const char *s) { return ui_text_w(s) + 26; }

static void draw_tabs(int cx, int cy, int cw) {
    static const char *labels[TAB_COUNT] = {
        "CPU & Memory", "Task Scheduler", "Zero-Copy Shared Buffers"
    };
    int x = cx + 14;
    for (int i = 0; i < TAB_COUNT; i++) {
        int w = tab_width(labels[i]);
        if (x + w > cx + cw - 10) break;
        ui_tab(x, cy + 10, labels[i], i == g_tab, CLR_ACCENT, CLR_FG, CLR_DIM);
        if (i == g_tab)
            fb_blend_rect(x, cy + 30, w - 8, 1, CLR_ACCENT, 160);
        x += w;
    }
    fb_blend_rect(cx + 14, cy + 33, cw - 28, 1, CLR_LINE, 200);
}

static void draw_cpu_card(int x, int y, int w, int h) {
    card(x, y, w, h, CLR_CARD);
    card_title(x + 14, y + 12, "CPU", CLR_ACCENT);

    char buf[24];
    uint32_t pct = g_info.cpu_busy_pct;
    ui_fmt_u64(g_info.cpu_count, buf, sizeof(buf));
    char line[32]; int i = 0;
    for (int j = 0; buf[j]; j++) line[i++] = buf[j];
    const char *cores = " Cores";
    for (int j = 0; cores[j]; j++) line[i++] = cores[j];
    line[i] = 0;
    ui_text(x + 14, y + 30, line, CLR_FG, 0);
    ui_fmt_pct(pct, buf, sizeof(buf));
    ui_text(x + w - 14 - ui_text_w(buf), y + 30, buf, CLR_CYAN, 0);

    uint8_t hist[96];
    uint32_t n = sysinfo_history_len();
    if (n > 96) n = 96;
    for (uint32_t k = 0; k < n; k++)
        hist[k] = (uint8_t)sysinfo_history(k);
    ui_sparkline(x + 14, y + 58, w - 28, h - 84, hist, (int)n,
                 CLR_CYAN, CLR_LINE);

    char sub[40]; i = 0;
    const char *label = "busy sample, 500 ms";
    for (int j = 0; label[j] && i < 38; j++) sub[i++] = label[j];
    sub[i] = 0;
    ui_text_small(x + 14, y + h - 20, sub, CLR_DIM, 0);
}

static void draw_ram_card(int x, int y, int w, int h) {
    card(x, y, w, h, CLR_CARD);
    card_title(x + 14, y + 12, "RAM", CLR_GREEN);

    char used[24], total[24];
    ui_fmt_bytes(g_info.ram_used_bytes, used, sizeof(used));
    ui_fmt_bytes(g_info.ram_total_bytes, total, sizeof(total));
    uint32_t pct = g_info.ram_total_bytes
        ? (uint32_t)(g_info.ram_used_bytes * 100 / g_info.ram_total_bytes) : 0;

    int cx = x + w / 2;
    int cy = y + 82;
    ui_donut(cx, cy, 46, 34, pct, CLR_GREEN, CLR_LINE, 0);
    ui_text(cx - ui_text_w(used) / 2, cy - 12, used, CLR_FG, 0);
    ui_text_small(cx - ui_text_w("used") / 2, cy + 6, "used", CLR_DIM, 0);

    ui_text_small(x + 16, y + h - 34, "free", CLR_DIM, 0);
    char freeline[40];
    int i = 0;
    char freeb[24];
    ui_fmt_bytes(g_info.ram_free_bytes, freeb, sizeof(freeb));
    for (int j = 0; freeb[j] && i < 30; j++) freeline[i++] = freeb[j];
    freeline[i] = 0;
    ui_text_small(x + 16, y + h - 20, freeline, CLR_FG, 0);

    ui_text_small(x + w - 16 - ui_text_w(total), y + h - 20, total, CLR_DIM, 0);
}

static int col_x(int cx, int idx) {
    switch (idx) {
        case 0: return cx + 14;
        case 1: return cx + 150;
        case 2: return cx + 200;
        case 3: return cx + 310;
        default: return cx + 390;
    }
}

static void draw_proc_table(int cx, int y, int cw, int ch) {
    ui_text_small(cx + 14, y, "Name", CLR_DIM, 0);
    ui_text_small(cx + 150, y, "Pid", CLR_DIM, 0);
    ui_text_small(cx + 200, y, "Size", CLR_DIM, 0);
    ui_text_small(cx + 310, y, "Threads", CLR_DIM, 0);
    ui_text_small(cx + 390, y, "Active", CLR_DIM, 0);
    fb_blend_rect(cx + 14, y + 16, cw - 28, 1, CLR_LINE, 200);

    int row_y = y + 22;
    int rows = (ch - (row_y - (y - 22))) / 17;
    if (rows < 0) rows = 0;
    if (rows > PROC_MAX) rows = PROC_MAX;

    for (int i = 0; i < (int)g_proc_count && i < rows; i++) {
        brainix_proc_t *p = &g_procs[i];
        if (i & 1) fb_blend_rect(cx + 10, row_y - 1, cw - 20, 16,
                                 0xFFFFFF, 5);
        char name[20];
        str_copy(name, p->name, sizeof(name));
        ui_text_small(col_x(cx, 0), row_y, name, CLR_FG, 0);

        char num[16];
        ui_fmt_u64(p->pid, num, sizeof(num));
        ui_text_small(col_x(cx, 1), row_y, num, CLR_DIM, 0);
        ui_fmt_bytes(p->mapped_bytes, num, sizeof(num));
        ui_text_small(col_x(cx, 2), row_y, num, CLR_FG, 0);
        ui_fmt_u64(p->threads, num, sizeof(num));
        ui_text_small(col_x(cx, 3), row_y, num, CLR_FG, 0);

        const char *state = sysinfo_state_name(p->state);
        uint32_t col = p->state == BRAINIX_PROC_RUNNING ? CLR_GREEN
                     : p->state == BRAINIX_PROC_BLOCKED ? CLR_ORANGE
                     : p->state == BRAINIX_PROC_DEAD ? CLR_RED : CLR_DIM;
        ui_text_small(col_x(cx, 4), row_y, state, col, 0);
        row_y += 17;
    }
    if (g_proc_count == 0)
        ui_text_small(cx + 14, row_y, "(no tasks)", CLR_DIM, 0);
}

static void draw_cpu_tab(int cx, int cy, int cw, int ch) {
    int top = cy + 46;
    int gap = 14;
    int card_w = (cw - 28 - gap) / 2;
    int card_h = 168;
    draw_cpu_card(cx + 14, top, card_w, card_h);
    draw_ram_card(cx + 14 + card_w + gap, top, card_w, card_h);

    int ty = top + card_h + 6;
    {
        char line[64];
        char n1[12], n2[12], n3[12], n4[12], n5[8];
        ui_fmt_u64(fb_phys_width(), n1, sizeof(n1));
        ui_fmt_u64(fb_phys_height(), n2, sizeof(n2));
        ui_fmt_u64(fb_width(), n3, sizeof(n3));
        ui_fmt_u64(fb_height(), n4, sizeof(n4));
        ui_fmt_u64(fb_scale(), n5, sizeof(n5));
        int i = 0;
        const char *p = "Display ";
        for (int j = 0; p[j]; j++) line[i++] = p[j];
        for (int j = 0; n1[j]; j++) line[i++] = n1[j];
        line[i++] = 'x';
        for (int j = 0; n2[j]; j++) line[i++] = n2[j];
        const char *m = "  ·  UI ";
        for (int j = 0; m[j]; j++) line[i++] = m[j];
        for (int j = 0; n3[j]; j++) line[i++] = n3[j];
        line[i++] = 'x';
        for (int j = 0; n4[j]; j++) line[i++] = n4[j];
        const char *q = " @";
        for (int j = 0; q[j]; j++) line[i++] = q[j];
        for (int j = 0; n5[j]; j++) line[i++] = n5[j];
        line[i++] = 'x';
        line[i] = 0;
        ui_text_small(cx + 16, ty, line, CLR_DIM, 0);
    }
    ty += 22;
    if (ty + 30 < cy + ch) draw_proc_table(cx, ty, cw, cy + ch);
}

static void draw_tasks_tab(int cx, int cy, int cw, int ch) {
    int y = cy + 48;
    uint32_t run = 0, blocked = 0, ready = 0;
    for (uint32_t i = 0; i < g_proc_count; i++) {
        if (g_procs[i].state == BRAINIX_PROC_RUNNING) run++;
        else if (g_procs[i].state == BRAINIX_PROC_BLOCKED) blocked++;
        else if (g_procs[i].state == BRAINIX_PROC_READY) ready++;
    }
    char buf[48], num[16];
    ui_text_small(cx + 16, y, "Scheduler", CLR_DIM, 0);
    y += 20;
    int i = 0;
    const char *pre = "processes ";
    for (int j = 0; pre[j]; j++) buf[i++] = pre[j];
    ui_fmt_u64(g_info.task_count, num, sizeof(num));
    for (int j = 0; num[j]; j++) buf[i++] = num[j];
    const char *mid = "   threads ";
    for (int j = 0; mid[j]; j++) buf[i++] = mid[j];
    ui_fmt_u64(g_info.thread_count, num, sizeof(num));
    for (int j = 0; num[j]; j++) buf[i++] = num[j];
    buf[i] = 0;
    ui_text_small(cx + 16, y, buf, CLR_FG, 0);
    y += 20;
    i = 0;
    const char *r = "running ";
    for (int j = 0; r[j]; j++) buf[i++] = r[j];
    ui_fmt_u64(run, num, sizeof(num));
    for (int j = 0; num[j]; j++) buf[i++] = num[j];
    const char *q = "   ready ";
    for (int j = 0; q[j]; j++) buf[i++] = q[j];
    ui_fmt_u64(ready, num, sizeof(num));
    for (int j = 0; num[j]; j++) buf[i++] = num[j];
    const char *b = "   blocked ";
    for (int j = 0; b[j]; j++) buf[i++] = b[j];
    ui_fmt_u64(blocked, num, sizeof(num));
    for (int j = 0; num[j]; j++) buf[i++] = num[j];
    buf[i] = 0;
    ui_text_small(cx + 16, y, buf, CLR_DIM, 0);

    y += 30;
    fb_blend_rect(cx + 16, y - 6, cw - 32, 1, CLR_LINE, 200);
    ui_text_small(cx + 16, y, "CPU", CLR_DIM, 0);
    ui_text_small(cx + 70, y, "Current task", CLR_DIM, 0);
    ui_text_small(cx + 280, y, "State", CLR_DIM, 0);
    y += 20;
    for (uint32_t c = 0; c < g_info.cpu_count && y < cy + ch - 20; c++) {
        cpu_local_t *cl = cpu_by_id(c);
        char cpubuf[12];
        ui_fmt_u64(c, cpubuf, sizeof(cpubuf));
        char line[16];
        int k = 0;
        const char *cp = "CPU";
        for (int j = 0; cp[j]; j++) line[k++] = cp[j];
        for (int j = 0; cpubuf[j]; j++) line[k++] = cpubuf[j];
        line[k] = 0;
        ui_text_small(cx + 16, y, line, CLR_ACCENT, 0);
        const char *name = "-";
        const char *state = "offline";
        uint32_t col = CLR_DIM;
        if (cl && cl->state == CPU_STATE_ONLINE) {
            if (cl->current && cl->current->name[0])
                name = cl->current->name;
            state = "running";
            col = CLR_GREEN;
        }
        ui_text_small(cx + 70, y, name, CLR_FG, 0);
        ui_text_small(cx + 280, y, state, col, 0);
        y += 18;
    }

    y += 10;
    ui_text_small(cx + 16, y, "Features", CLR_DIM, 0);
    y += 18;
    const char *feat = (g_info.flags & BRAINIX_SYS_F_PAC) ? "PAC" : "PAC off";
    ui_text_small(cx + 16, y, feat, (g_info.flags & BRAINIX_SYS_F_PAC)
                  ? CLR_GREEN : CLR_DIM, 0);
    ui_text_small(cx + 70, y, (g_info.flags & BRAINIX_SYS_F_PAN) ? "PAN" : "PAN off",
                  (g_info.flags & BRAINIX_SYS_F_PAN) ? CLR_GREEN : CLR_DIM, 0);
    ui_text_small(cx + 120, y, (g_info.flags & BRAINIX_SYS_F_MTE)
                  ? "MTE detected" : "MTE off",
                  (g_info.flags & BRAINIX_SYS_F_MTE) ? CLR_ORANGE : CLR_DIM, 0);
    ui_text_small(cx + 230, y, (g_info.flags & BRAINIX_SYS_F_SMMU)
                  ? "SMMU stage-2" : "SMMU off",
                  (g_info.flags & BRAINIX_SYS_F_SMMU) ? CLR_GREEN : CLR_DIM, 0);
}

static void draw_zc_tab(int cx, int cy, int cw, int ch) {
    int y = cy + 50;
    int w = cw - 32;
    char buf[64], num[24];

    card(cx + 16, y, w, 92, CLR_CARD);
    card_title(cx + 30, y + 12, "Zero-Copy Shared Buffers (CAP_TYPE_SBUF)", CLR_CYAN);
    ui_fmt_u64(g_info.sbuf_live, num, sizeof(num));
    int i = 0;
    for (int j = 0; num[j]; j++) buf[i++] = num[j];
    const char *sl = " / ";
    for (int j = 0; sl[j]; j++) buf[i++] = sl[j];
    ui_fmt_u64(g_info.sbuf_max, num, sizeof(num));
    for (int j = 0; num[j]; j++) buf[i++] = num[j];
    const char *live = " live";
    for (int j = 0; live[j]; j++) buf[i++] = live[j];
    buf[i] = 0;
    ui_text_small(cx + 30, y + 34, buf, CLR_FG, 0);
    ui_fmt_bytes(g_info.sbuf_bytes, num, sizeof(num));
    ui_text_small(cx + 170, y + 34, num, CLR_DIM, 0);
    uint32_t pct = g_info.sbuf_max ? g_info.sbuf_live * 100 / g_info.sbuf_max : 0;
    ui_progress(cx + 30, y + 62, w - 28, 8, pct, CLR_CYAN, CLR_LINE);

    y += 106;
    card(cx + 16, y, w, 92, CLR_CARD);
    card_title(cx + 30, y + 12, "Zero-Copy IPC Rings (CAP_TYPE_IPC_RING)",
               CLR_PURPLE);
    i = 0;
    ui_fmt_u64(g_info.ring_live, num, sizeof(num));
    for (int j = 0; num[j]; j++) buf[i++] = num[j];
    for (int j = 0; sl[j]; j++) buf[i++] = sl[j];
    ui_fmt_u64(g_info.ring_max, num, sizeof(num));
    for (int j = 0; num[j]; j++) buf[i++] = num[j];
    for (int j = 0; live[j]; j++) buf[i++] = live[j];
    buf[i] = 0;
    ui_text_small(cx + 30, y + 34, buf, CLR_FG, 0);
    ui_fmt_bytes(g_info.ring_bytes, num, sizeof(num));
    ui_text_small(cx + 170, y + 34, num, CLR_DIM, 0);
    pct = g_info.ring_max ? g_info.ring_live * 100 / g_info.ring_max : 0;
    ui_progress(cx + 30, y + 62, w - 28, 8, pct, CLR_PURPLE, CLR_LINE);

    y += 112;
    if (y + 60 < cy + ch) {
        ui_text_small(cx + 18, y, "Pinned pages mapped into the client, no kernel "
                      "payload copy.", CLR_DIM, 0);
        ui_text_small(cx + 18, y + 18, "Producer/consumer doorbell wakes a blocked "
                      "peer; revoke unmaps every window.", CLR_DIM, 0);
        ui_text_small(cx + 18, y + 36, "Live buffers: sbuf/dma-buf and SPSC rings "
                      "owned by EL0 services.", CLR_DIM, 0);
    }
}

void sysmon_draw_content(int cx, int cy, int cw, int ch) {
    refresh();
    fb_fill_rect(cx, cy, cw, ch, CLR_BG);
    draw_tabs(cx, cy, cw);
    if (g_tab == TAB_CPU) draw_cpu_tab(cx, cy, cw, ch);
    else if (g_tab == TAB_TASKS) draw_tasks_tab(cx, cy, cw, ch);
    else draw_zc_tab(cx, cy, cw, ch);
}

int sysmon_click(int x, int y, int cx, int cy, int cw, int ch) {
    (void)cw; (void)ch;
    if (y < cy + 8 || y >= cy + 34) return 0;
    static const char *labels[TAB_COUNT] = {
        "CPU & Memory", "Task Scheduler", "Zero-Copy Shared Buffers"
    };
    int tx = cx + 14;
    for (int i = 0; i < TAB_COUNT; i++) {
        int w = tab_width(labels[i]);
        if (x >= tx && x < tx + w) {
            if (g_tab != i) { g_tab = i; g_refresh_ms = 0; }
            return 1;
        }
        tx += w;
    }
    return 0;
}
