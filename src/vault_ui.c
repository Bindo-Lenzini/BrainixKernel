// BrainixKernel — vault_ui.c
// BKOS Crypto Vault & Capabilities: key-slot telemetry, CSpace introspection,
// operation counters and the security policy summary.
//
// The CSpace view reads a *service's* CSpace through sysinfo_task_caps(), which
// runs under the scheduler lock (order: scheduler -> CSpace). Key material is
// never exposed: slots are reported by type/generation/owner only.

#include <stdint.h>
#include "vault_ui.h"
#include "ui.h"
#include "fb.h"
#include "sysinfo.h"
#include "sched.h"
#include "cryptovault.h"
#include "cpu.h"

#define CLR_BG       0xFF0C121B
#define CLR_SIDE     0xFF111A26
#define CLR_CARD     0xFF141F2E
#define CLR_LINE     0xFF223044
#define CLR_FG       0xFFE6EDF5
#define CLR_DIM      0xFF8FA3B8
#define CLR_ACCENT   0xFF4A90E2
#define CLR_GOLD     0xFFE0B050
#define CLR_GREEN    0xFF2ECC71
#define CLR_ORANGE   0xFFFFBD2E
#define CLR_RED      0xFFFF5F57
#define CLR_PURPLE   0xFFB07CE8
#define CLR_CYAN     0xFF56C8D8

#define SIDE_W 158
#define TAB_SLOTS   0
#define TAB_CAPS    1
#define TAB_LOG     2
#define TAB_SETTINGS 3
#define TAB_COUNT   4

#define CAP_ROWS 12
#define NAME_COUNT 9

static int      g_tab;
static uint64_t g_refresh_ms;
static uint64_t g_target_id;
static int      g_target_name;
static brainix_capinfo_t g_caps[CAP_ROWS];
static int      g_cap_count;
static crypto_vault_stats_t g_vs;
static crypto_vault_slot_t  g_slots[CRYPTO_MAX_KEYS];
static uint32_t g_slot_count;
static uint64_t g_slot_owner_pid[CRYPTO_MAX_KEYS];

static const char *g_names[NAME_COUNT] = {
    "compositord", "gpud", "netd", "blkd", "inputd",
    "vfsd", "console", "sh", "gui"
};
static uint64_t g_name_id[NAME_COUNT];
static int      g_name_ok[NAME_COUNT];
static int      g_chip_x[NAME_COUNT];
static int      g_chip_w[NAME_COUNT];
static int      g_chip_visible[NAME_COUNT];

static void str_copy(char *dst, const char *src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static uint64_t pid_for_cspace(uint64_t cspace_id) {
    sched_snapshot_t snap[SCHED_SNAPSHOT_MAX];
    int n = sched_snapshot(snap, SCHED_SNAPSHOT_MAX);
    for (int i = 0; i < n; i++) {
        if (snap[i].flags & SCHED_SNAP_THREAD) continue;
        if (snap[i].cspace_id == cspace_id) return snap[i].id;
    }
    return 0;
}

void vault_ui_init(void) {
    g_tab = TAB_CAPS;
    g_refresh_ms = 0;
    g_target_id = 0;
    g_target_name = -1;
    g_cap_count = 0;
    g_slot_count = 0;
}

static void refresh(void) {
#ifndef CPU_HOST_TEST
    uint64_t now = now_ms();
    if (g_refresh_ms && now - g_refresh_ms < 700) return;
    g_refresh_ms = now ? now : 1;
#endif
    // Which service CSpaces exist right now.
    int first = -1;
    for (int i = 0; i < NAME_COUNT; i++) {
        g_name_ok[i] = (sysinfo_find_task(g_names[i], &g_name_id[i]) == 0);
        if (g_name_ok[i] && first < 0) first = i;
    }
    if (g_target_name < 0 || !g_name_ok[g_target_name]) {
        g_target_name = first;
        g_target_id = first >= 0 ? g_name_id[first] : 0;
    }
    if (g_target_name >= 0 && g_name_ok[g_target_name])
        g_target_id = g_name_id[g_target_name];

    g_cap_count = g_target_id
        ? sysinfo_task_caps(g_target_id, g_caps, CAP_ROWS) : 0;
    if (g_cap_count < 0) g_cap_count = 0;

    crypto_vault_stats(&g_vs);
    g_slot_count = crypto_vault_slots(g_slots, CRYPTO_MAX_KEYS);
    for (uint32_t i = 0; i < g_slot_count; i++)
        g_slot_owner_pid[i] = g_slots[i].owner
            ? pid_for_cspace(g_slots[i].owner) : 0;
}

static const char *tab_label(int i) {
    switch (i) {
        case TAB_SLOTS: return "Key Slots";
        case TAB_CAPS: return "Capabilities";
        case TAB_LOG: return "Access Logs";
        default: return "Settings";
    }
}

static uint32_t right_color(uint32_t bit) {
    switch (bit) {
        case CAP_RIGHT_READ:     return CLR_GREEN;
        case CAP_RIGHT_WRITE:    return CLR_ORANGE;
        case CAP_RIGHT_EXEC:     return CLR_ACCENT;
        case CAP_RIGHT_DERIVE:   return CLR_PURPLE;
        case CAP_RIGHT_REVOKE:   return CLR_RED;
        default:                 return CLR_CYAN;
    }
}

static const char *right_name(uint32_t bit) {
    switch (bit) {
        case CAP_RIGHT_READ:     return "READ";
        case CAP_RIGHT_WRITE:    return "WRITE";
        case CAP_RIGHT_EXEC:     return "EXEC";
        case CAP_RIGHT_DERIVE:   return "DERIVE";
        case CAP_RIGHT_REVOKE:   return "REVOKE";
        default:                 return "DELEGATE";
    }
}

static void draw_sidebar(int cx, int cy, int cw, int ch) {
    (void)cw;
    fb_fill_rect(cx, cy, SIDE_W, ch, CLR_SIDE);
    fb_blend_rect(cx + SIDE_W - 1, cy, 1, ch, CLR_LINE, 200);
    ui_text_small(cx + 14, cy + 12, "CRYPTO VAULT", CLR_GOLD, 0);
    for (int i = 0; i < TAB_COUNT; i++) {
        int y = cy + 34 + i * 34;
        if (y + 30 > cy + ch - 90) break;
        if (i == g_tab) {
            fb_fill_round_rect_aa(cx + 8, y, SIDE_W - 16, 28, 7, 0xFF1B2C42);
            fb_fill_rect(cx + 8, y + 6, 2, 16, CLR_GOLD);
        }
        fb_fill_circle_aa(cx + 20, y + 14, 3,
                          i == g_tab ? CLR_GOLD : 0xFF3A4A60);
        ui_text_small(cx + 30, y + 7, tab_label(i),
                      i == g_tab ? CLR_FG : CLR_DIM, 0);
    }
    // Security summary at the bottom of the sidebar.
    int by = cy + ch - 74;
    fb_blend_rect(cx + 8, by - 8, SIDE_W - 16, 1, CLR_LINE, 200);
    char num[16];
    ui_text_small(cx + 12, by, "Vault", CLR_DIM, 0);
    ui_text_small(cx + 66, by, "Active", CLR_GREEN, 0);
    ui_text_small(cx + 12, by + 18, "Keys", CLR_DIM, 0);
    ui_fmt_u64(g_vs.keys_used, num, sizeof(num));
    char keys[24]; int ki = 0;
    for (int j = 0; num[j]; j++) keys[ki++] = num[j];
    keys[ki++] = '/';
    ui_fmt_u64(g_vs.keys_max, num, sizeof(num));
    for (int j = 0; num[j]; j++) keys[ki++] = num[j];
    keys[ki] = 0;
    ui_text_small(cx + 66, by + 18, keys, CLR_FG, 0);
    ui_text_small(cx + 12, by + 36, "Denied", CLR_DIM, 0);
    ui_fmt_u64(g_vs.denied, num, sizeof(num));
    ui_text_small(cx + 66, by + 36, num, g_vs.denied ? CLR_ORANGE : CLR_DIM, 0);
}

static void draw_header(int x, int y, int w, const char *title,
                        const char *sub) {
    ui_text(x, y, title, CLR_FG, 0);
    ui_text_small(x, y + 20, sub, CLR_DIM, 0);
    (void)w;
}

static void draw_rights(int x, int y, uint32_t rights, int max_w) {
    static const uint32_t bits[6] = {
        CAP_RIGHT_READ, CAP_RIGHT_WRITE, CAP_RIGHT_EXEC,
        CAP_RIGHT_DERIVE, CAP_RIGHT_REVOKE, CAP_RIGHT_DELEGATE
    };
    int cx = x;
    for (int i = 0; i < 6; i++) {
        if (!(rights & bits[i])) continue;
        int cw = ui_text_w(right_name(bits[i])) + 12;
        if (cx + cw > x + max_w) break;
        ui_chip(cx, y, right_name(bits[i]), right_color(bits[i]), 0xFF101820);
        cx += cw + 5;
    }
}

static void draw_chips(int x, int y, int w) {
    int cx = x;
    for (int i = 0; i < NAME_COUNT; i++) {
        g_chip_visible[i] = 0;
        if (!g_name_ok[i]) continue;
        int cw = ui_text_w(g_names[i]) + 12;
        if (cx + cw > x + w) break;
        int sel = (i == g_target_name);
        ui_chip(cx, y, g_names[i],
                sel ? 0xFF2A5A96 : 0xFF182434,
                sel ? 0xFFF0F6FF : CLR_DIM);
        g_chip_x[i] = cx;
        g_chip_w[i] = cw;
        g_chip_visible[i] = 1;
        cx += cw + 6;
    }
}

static void draw_caps_tab(int x, int y, int w, int h) {
    draw_header(x, y, w, "CSpace Capabilities",
                "live slots of the selected service, generation-checked");
    draw_chips(x, y + 40, w);

    int ty = y + 70;
    if (g_target_id == 0) {
        ui_text_small(x, ty, "No EL0 service found: the supervisor has not "
                      "started yet.", CLR_DIM, 0);
        return;
    }
    ui_text_small(x, ty, "Slot", CLR_DIM, 0);
    ui_text_small(x + 40, ty, "Table", CLR_DIM, 0);
    ui_text_small(x + 220, ty, "Gen", CLR_DIM, 0);
    ui_text_small(x + 280, ty, "Target", CLR_DIM, 0);
    fb_blend_rect(x, ty + 16, w, 1, CLR_LINE, 200);

    int row_y = ty + 22;
    int rows = (h - (row_y - y) - 74) / 38;
    if (rows > CAP_ROWS) rows = CAP_ROWS;
    for (int i = 0; i < g_cap_count && i < rows; i++) {
        brainix_capinfo_t *c = &g_caps[i];
        char num[24];
        if (i & 1)
            fb_blend_rect(x - 6, row_y - 2, w + 12, 36, 0xFFFFFF, 5);
        ui_fmt_u64(c->slot, num, sizeof(num));
        if (c->slot < 10) {
            // keep two digits for the mockup-style slot column
            char t[3] = { '0', num[0], 0 };
            ui_text_small(x + 4, row_y, t, CLR_DIM, 0);
        } else {
            ui_text_small(x + 4, row_y, num, CLR_DIM, 0);
        }

        const char *tname = sysinfo_cap_type_name(c->type);
        uint32_t tcol = c->type == CAP_TYPE_CRYPTO_KEY ? CLR_GOLD
                      : c->type == CAP_TYPE_MMIO ? CLR_ORANGE
                      : c->type == CAP_TYPE_SBUF ? CLR_CYAN
                      : c->type == CAP_TYPE_IPC_RING ? CLR_PURPLE
                      : CLR_FG;
        ui_text_small(x + 40, row_y, tname, tcol, 0);

        ui_fmt_u64(c->generation, num, sizeof(num));
        while (ui_text_w(num) < 4 * 8) {
            char t[24]; int k = 0;
            t[k++] = '0';
            for (int j = 0; num[j]; j++) t[k++] = num[j];
            t[k] = 0;
            str_copy(num, t, sizeof(num));
        }
        ui_text_small(x + 220, row_y, num, CLR_DIM, 0);

        char target[48];
        sysinfo_cap_target(c, target, sizeof(target));
        ui_text_small(x + 280, row_y, target, CLR_FG, 0);

        draw_rights(x + 40, row_y + 17, c->rights, w - 50);
        row_y += 38;
    }
    if (g_cap_count == 0)
        ui_text_small(x + 40, row_y, "(no live capabilities)", CLR_DIM, 0);
}

static void draw_slots_tab(int x, int y, int w, int h) {
    (void)h;
    char num[24];
    ui_fmt_u64(g_vs.keys_used, num, sizeof(num));
    char sub[64];
    int i = 0;
    const char *pre = "keys ";
    for (int j = 0; pre[j]; j++) sub[i++] = pre[j];
    for (int j = 0; num[j]; j++) sub[i++] = num[j];
    const char *mid = " / ";
    for (int j = 0; mid[j]; j++) sub[i++] = mid[j];
    ui_fmt_u64(g_vs.keys_max, num, sizeof(num));
    for (int j = 0; num[j]; j++) sub[i++] = num[j];
    const char *post = "   HMAC-SHA256 / ChaCha20";
    for (int j = 0; post[j]; j++) sub[i++] = post[j];
    sub[i] = 0;
    draw_header(x, y, w, "Key Slots", sub);

    int ty = y + 52;
    ui_text_small(x, ty, "Slot", CLR_DIM, 0);
    ui_text_small(x + 40, ty, "Type", CLR_DIM, 0);
    ui_text_small(x + 190, ty, "Gen", CLR_DIM, 0);
    ui_text_small(x + 250, ty, "Owner", CLR_DIM, 0);
    fb_blend_rect(x, ty + 16, w, 1, CLR_LINE, 200);
    int row_y = ty + 22;
    for (uint32_t i = 0; i < g_slot_count && row_y + 20 < y + h - 70; i++) {
        crypto_vault_slot_t *s = &g_slots[i];
        if (i & 1) fb_blend_rect(x - 6, row_y - 2, w + 12, 20, 0xFFFFFF, 5);
        ui_fmt_u64(i, num, sizeof(num));
        if (i < 10) { char t[3] = { '0', num[0], 0 };
            ui_text_small(x + 4, row_y, t, CLR_DIM, 0); }
        else ui_text_small(x + 4, row_y, num, CLR_DIM, 0);
        if (!s->used) {
            ui_text_small(x + 40, row_y, "(free)", CLR_DIM, 0);
        } else {
            const char *t = s->type == CRYPTO_KEY_HMAC ? "HMAC-256" : "ChaCha20";
            ui_text_small(x + 40, row_y, t,
                          s->type == CRYPTO_KEY_HMAC ? CLR_CYAN : CLR_PURPLE, 0);
            ui_fmt_u64(s->generation, num, sizeof(num));
            ui_text_small(x + 190, row_y, num, CLR_DIM, 0);
            if (g_slot_owner_pid[i]) {
                char p[24]; int k = 0;
                const char *tp = "task ";
                for (int j = 0; tp[j]; j++) p[k++] = tp[j];
                ui_fmt_u64(g_slot_owner_pid[i], num, sizeof(num));
                for (int j = 0; num[j]; j++) p[k++] = num[j];
                p[k] = 0;
                ui_text_small(x + 250, row_y, p, CLR_FG, 0);
            } else {
                ui_text_small(x + 250, row_y, "owner exited", CLR_ORANGE, 0);
            }
        }
        row_y += 20;
    }
    ui_text_small(x, y + h - 46, "Key material never leaves the kernel; a revoke "
                  "zeroes the slot.", CLR_DIM, 0);
}

static void draw_log_row(int x, int y, int w, const char *label,
                         uint32_t value, uint32_t max) {
    char num[16];
    ui_fmt_u64(value, num, sizeof(num));
    ui_text_small(x, y, label, CLR_FG, 0);
    ui_text_small(x + w - ui_text_w(num), y, num,
                  value ? CLR_CYAN : CLR_DIM, 0);
    uint32_t pct = max ? value * 100 / max : 0;
    ui_progress(x, y + 16, w, 5, pct, value ? CLR_ACCENT : CLR_LINE, CLR_LINE);
}

static void draw_log_tab(int x, int y, int w, int h) {
    draw_header(x, y, w, "Access Logs",
                "operation counters since boot (not per-key material)");
    uint32_t max = g_vs.generate;
    if (g_vs.mac > max) max = g_vs.mac;
    if (g_vs.verify > max) max = g_vs.verify;
    if (g_vs.encrypt > max) max = g_vs.encrypt;
    if (g_vs.decrypt > max) max = g_vs.decrypt;
    if (g_vs.destroy > max) max = g_vs.destroy;
    if (g_vs.denied > max) max = g_vs.denied;
    int ry = y + 52;
    draw_log_row(x, ry, w, "Generate", g_vs.generate, max); ry += 32;
    draw_log_row(x, ry, w, "MAC (HMAC-SHA256)", g_vs.mac, max); ry += 32;
    draw_log_row(x, ry, w, "Verify", g_vs.verify, max); ry += 32;
    draw_log_row(x, ry, w, "Encrypt (ChaCha20)", g_vs.encrypt, max); ry += 32;
    draw_log_row(x, ry, w, "Decrypt", g_vs.decrypt, max); ry += 32;
    draw_log_row(x, ry, w, "Destroy", g_vs.destroy, max); ry += 32;
    draw_log_row(x, ry, w, "Denied (capability gate)", g_vs.denied, max);
    (void)h;
}

static void draw_settings_tab(int x, int y, int w, int h) {
    (void)h;
    draw_header(x, y, w, "Encryption Settings",
                "policy is enforced by the kernel, not configurable at runtime");
    int ry = y + 54;
    ui_text_small(x, ry, "Engine", CLR_DIM, 0);
    ui_text_small(x + 150, ry, "HMAC-SHA256, ChaCha20 (RFC 8439)", CLR_FG, 0);
    ry += 22;
    ui_text_small(x, ry, "Key storage", CLR_DIM, 0);
    ui_text_small(x + 150, ry, "kernel-only, 16 slots x 32 bytes", CLR_FG, 0);
    ry += 22;
    ui_text_small(x, ry, "Access control", CLR_DIM, 0);
    ui_text_small(x + 150, ry, "CAP_TYPE_CRYPTO_KEY + per-op right", CLR_FG, 0);
    ry += 22;
    ui_text_small(x, ry, "Revocation", CLR_DIM, 0);
    ui_text_small(x + 150, ry, "wipes material before the cap is revoked", CLR_FG, 0);
    ry += 22;
    ui_text_small(x, ry, "Entropy", CLR_DIM, 0);
    ui_text_small(x + 150, ry, "random_u64 (CNTPCT/CNTFRQ + boot mix)", CLR_FG, 0);
    ry += 22;
    ui_text_small(x, ry, "Hardware RNG", CLR_DIM, 0);
    ui_text_small(x + 150, ry, "none attached (no virtio-rng)", CLR_ORANGE, 0);
    ry += 30;
    ui_text_small(x, ry, "Note: the mockup's \"16110 valid bits leaked\" is a "
                  "reference figure.", CLR_DIM, 0);
    ry += 18;
    ui_text_small(x, ry, "BKOS reports the real source above and makes no "
                  "entropy claim.", CLR_DIM, 0);
}

static void draw_footer(int x, int y, int w) {
    char buf[96];
    int i = 0;
    const char *pre = "Security: ";
    for (int j = 0; pre[j]; j++) buf[i++] = pre[j];
    {
        const char *t = "Crypto Vault Active";
        for (int j = 0; t[j]; j++) buf[i++] = t[j];
    }
    const char *post = "   capability-gated   PAC/PAN/SMMU reported";
    for (int j = 0; post[j]; j++) buf[i++] = post[j];
    buf[i] = 0;
    fb_fill_round_rect_aa(x - 8, y - 6, w + 16, 30, 7, 0xFF11251E);
    fb_blend_round_rect_aa(x - 8, y - 6, w + 16, 30, 7, CLR_GREEN, 40);
    ui_text_small(x, y, buf, CLR_GREEN, 0);
}

void vault_ui_draw_content(int cx, int cy, int cw, int ch) {
    refresh();
    fb_fill_rect(cx, cy, cw, ch, CLR_BG);
    draw_sidebar(cx, cy, cw, ch);

    int x = cx + SIDE_W + 16;
    int y = cy + 12;
    int w = cw - SIDE_W - 32;
    int h = ch - 12;
    if (g_tab == TAB_SLOTS) draw_slots_tab(x, y, w, h);
    else if (g_tab == TAB_CAPS) draw_caps_tab(x, y, w, h);
    else if (g_tab == TAB_LOG) draw_log_tab(x, y, w, h);
    else draw_settings_tab(x, y, w, h);

    if (y + h > cy + 46) draw_footer(x, cy + ch - 40, w);
}

int vault_ui_click(int x, int y, int cx, int cy, int cw, int ch) {
    (void)cw;
    if (x >= cx && x < cx + SIDE_W) {
        for (int i = 0; i < TAB_COUNT; i++) {
            int iy = cy + 34 + i * 34;
            if (iy + 30 > cy + ch - 90) break;
            if (y >= iy && y < iy + 30) {
                if (g_tab != i) { g_tab = i; g_refresh_ms = 0; }
                return 1;
            }
        }
        return 0;
    }
    if (g_tab == TAB_CAPS) {
        int chips_y = cy + 12 + 40;
        if (y >= chips_y && y < chips_y + FB_SMALL_H + 2) {
            for (int i = 0; i < NAME_COUNT; i++) {
                if (!g_chip_visible[i]) continue;
                if (x >= g_chip_x[i] && x < g_chip_x[i] + g_chip_w[i]) {
                    if (g_target_name != i) {
                        g_target_name = i;
                        g_target_id = g_name_id[i];
                        g_refresh_ms = 0;
                    }
                    return 1;
                }
            }
        }
    }
    return 0;
}
