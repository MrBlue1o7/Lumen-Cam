/* Settings screen. Rows are data-driven: label, value pointer, allowed values, names. */
#include "common.h"
#include <psp2/ctrl.h>

typedef struct {
    const char *label;
    int *val;
    const int *opts;
    int nopts;
    const char *const *names;
    char *text;          /* text row (edited with the keyboard) */
    size_t tsz;
} Row;

static const int O_ONOFF[] = {0, 1};
static const int O_STR[] = {0, 1, 2};
static const int O_SCALE[] = {2, 4};
static const int O_Q[] = {85, 90, 95};
static const int O_WB[] = {0, 1, 2, 3};
static const char *const N_ONOFF[] = {"Off", "On"};
static const char *const N_STR[] = {"Soft", "Balanced", "Strong"};
static const char *const N_SCALE[] = {"2x", "4x"};
static const char *const N_Q[] = {"85", "90", "95"};
static const char *const N_WB[] = {"Auto", "Daylight", "Fluorescent", "Tungsten"};
static const char *const N_FL[] = {"Auto", "50 Hz", "60 Hz"};

#define TOGGLE(l, v) {l, &g_cfg.v, O_ONOFF, 2, N_ONOFF, NULL, 0}
static Row rows[] = {
    TOGGLE("Free cloud AI upscaler", cloud),
    TOGGLE("Enhance new photos automatically", auto_enh),
    {"Lumen engine strength", &g_cfg.strength, O_STR, 3, N_STR, NULL, 0},
    {"AI upscale", &g_cfg.ai_scale, O_SCALE, 2, N_SCALE, NULL, 0},
    {"JPEG quality", &g_cfg.quality, O_Q, 3, N_Q, NULL, 0},
    TOGGLE("Open compare view when done", auto_compare),
    TOGGLE("Mirror front camera", mirror_front),
    TOGGLE("Fix red/blue colours", swap_rb),
    {"White balance", &g_cfg.wb, O_WB, 4, N_WB, NULL, 0},
    {"Anti-flicker", &g_cfg.flicker, O_STR, 3, N_FL, NULL, 0},
    TOGGLE("Use my own PC server first", use_lan),
    {"PC server URL", NULL, NULL, 0, NULL, g_cfg.lan_url, sizeof g_cfg.lan_url},
    {"PC server token", NULL, NULL, 0, NULL, g_cfg.lan_token, sizeof g_cfg.lan_token},
    TOGGLE("Debug overlay", debug),
};
#define NROWS ((int)(sizeof rows / sizeof rows[0]))
#define NITEMS (NROWS + 1)   /* + Exit */
#define ROW_H 28
#define ROW_Y 60

static int sel, edit_row = -1;

static int opt_index(const Row *r) {
    for (int i = 0; i < r->nopts; i++) if (r->opts[i] == *r->val) return i;
    return 0;
}

static void change(Row *r, int dir) {
    if (r->text) return;
    int i = (opt_index(r) + dir + r->nopts) % r->nopts;
    *r->val = r->opts[i];
}

/* The keyboard draws its own frames, so it runs after the frame is finished. */
void settings_post(void) {
    if (edit_row < 0) return;
    Row *r = &rows[edit_row];
    edit_row = -1;
    char buf[160];
    if (!ime_get_text(r->label, r->text, buf, r->tsz < sizeof buf ? r->tsz : sizeof buf)) return;
    snprintf(r->text, r->tsz, "%s", buf);
    size_t n = strlen(r->text);
    if (r->text == g_cfg.lan_url && n && r->text[n - 1] == '/') r->text[n - 1] = 0;   /* no trailing slash */
    config_save();
}

static void activate(int i) {
    if (i == NROWS) { config_save(); g_running = false; return; }
    Row *r = &rows[i];
    if (r->text) edit_row = i; else change(r, 1);
}

static void leave(void) {
    config_save();
    cam_apply_settings();
    g_screen = SC_CAMERA;
}

void settings_frame(const Input *in) {
    if (in->pressed & SCE_CTRL_DOWN) sel = (sel + 1) % NITEMS;
    if (in->pressed & SCE_CTRL_UP) sel = (sel + NITEMS - 1) % NITEMS;
    if (in->pressed & SCE_CTRL_RIGHT && sel < NROWS) change(&rows[sel], 1);
    if (in->pressed & SCE_CTRL_LEFT && sel < NROWS) change(&rows[sel], -1);
    if (in->pressed & SCE_CTRL_CROSS) activate(sel);
    if (in->pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_START)) { leave(); return; }
    if (in->tap) {
        if (ui_hit(in->tap_pt, 10, 8, 110, 40)) { leave(); return; }
        int i = (int)((in->tap_pt.y - ROW_Y) / ROW_H);
        if (in->tap_pt.y >= ROW_Y && i >= 0 && i < NITEMS) { sel = i; activate(i); }
    }

    vita2d_draw_rectangle(0, 0, SCREEN_W, SCREEN_H, RGBA8(14, 18, 28, 255));
    ui_button(10, 8, 110, 40, "< Back", false);
    ui_text(150, 14, C_WHITE, 1.1f, "Settings");
    ui_text(SCREEN_W - 190, 18, C_GREY, 0.7f, "%s %s", APP_NAME, APP_VERSION);
    for (int i = 0; i < NITEMS; i++) {
        float y = ROW_Y + i * ROW_H;
        if (i == sel) vita2d_draw_rectangle(20, y, SCREEN_W - 40, ROW_H - 2, RGBA8(255, 196, 64, 60));
        if (i == NROWS) { ui_text(40, y + 3, RGBA8(255, 120, 110, 255), 0.85f, "Exit Lumen Cam"); continue; }
        Row *r = &rows[i];
        ui_text(40, y + 3, C_WHITE, 0.85f, "%s", r->label);
        char v[96];
        if (r->text) {
            const char *t = r->text;
            snprintf(v, sizeof v, "%s", !t[0] ? "(not set)" : (r->text == g_cfg.lan_token ? "********" : t));
        } else snprintf(v, sizeof v, "< %s >", r->names[opt_index(r)]);
        float vw = ui_text_w(0.85f, v);
        ui_text(SCREEN_W - 40 - (vw > 380 ? 380 : vw), y + 3, C_ACCENT, 0.85f, "%.40s", v);
    }
    ui_text(20, 482, C_GREY, 0.6f, "Free AI: a public Real-ESRGAN Hugging Face Space (no account or key). It can be busy or asleep;");
    ui_text(20, 498, C_GREY, 0.6f, "more servers can be listed in ux0:data/LumenCam/providers.txt.   D-pad: move/change   X: edit   O: back");
}
