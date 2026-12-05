/* Lumen Cam - drawing helpers, input, toast, on-screen keyboard. */
#include "common.h"
#include <stdarg.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/ime_dialog.h>
#include <psp2/common_dialog.h>

static vita2d_pgf *font;
static char toast_text[120];
static uint64_t toast_until;

void ui_init(void) {
    font = vita2d_load_default_pgf();
    if (!font) log_msg("default PGF font failed to load; text will not show");
}

void ui_text(float x, float y, uint32_t color, float scale, const char *fmt, ...) {
    if (!font) return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    int by = (int)(y + 18.f * scale);
    vita2d_pgf_draw_text(font, (int)x + 1, by + 1, RGBA8(0, 0, 0, 170), scale, buf);
    vita2d_pgf_draw_text(font, (int)x, by, color, scale, buf);
}

float ui_text_w(float scale, const char *s) { return font ? (float)vita2d_pgf_text_width(font, scale, s) : 0.f; }

bool ui_hit(Pt p, float x, float y, float w, float h) { return p.x >= x && p.x <= x + w && p.y >= y && p.y <= y + h; }

void ui_button(float x, float y, float w, float h, const char *label, bool active) {
    vita2d_draw_rectangle(x, y, w, h, active ? RGBA8(255, 196, 64, 230) : C_DIM);
    float tw = ui_text_w(0.8f, label);
    ui_text(x + (w - tw) / 2, y + (h - 16.f) / 2 - 1, active ? RGBA8(20, 20, 20, 255) : C_WHITE, 0.8f, "%s", label);
}

void ui_toast(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(toast_text, sizeof toast_text, fmt, ap);
    va_end(ap);
    toast_until = now_ms() + 2600;
}

void ui_draw_toast(void) {
    if (now_ms() > toast_until || !toast_text[0]) return;
    float w = ui_text_w(0.85f, toast_text) + 36;
    vita2d_draw_rectangle((SCREEN_W - w) / 2, 470, w, 36, RGBA8(10, 12, 20, 225));
    ui_text((SCREEN_W - w) / 2 + 18, 477, C_WHITE, 0.85f, "%s", toast_text);
}

void ui_debug_overlay(void) {
    if (!g_cfg.debug) return;
    vita2d_draw_rectangle(0, 0, 620, 20 + LOG_RING * 15, RGBA8(0, 0, 0, 190));
    ui_text(6, 2, C_ACCENT, 0.6f, "DEBUG  cam %.1f fps  err 0x%08X", cam_fps(), (unsigned)cam_last_error());
    char line[120];
    for (int i = 0; i < LOG_RING && log_ring_get(i, line, sizeof line); i++)
        ui_text(6, 20 + i * 15, C_WHITE, 0.5f, "%.100s", line);
}

static float dist(Pt a, Pt b) { return sqrtf((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y)); }
static int deadzone(int v) { v -= 128; return abs(v) < 24 ? 0 : v; }

void input_poll(Input *in) {
    static uint32_t prev_buttons;
    static int prev_nt;
    static uint64_t down_t, last_tap_t;
    static Pt down_pos, last_tap_pos;
    static bool moved, multi;

    memset(in, 0, sizeof *in);
    SceCtrlData pad;
    memset(&pad, 0, sizeof pad);
    sceCtrlPeekBufferPositive(0, &pad, 1);
    in->buttons = pad.buttons;
    in->pressed = pad.buttons & ~prev_buttons;
    prev_buttons = pad.buttons;
    in->lx = deadzone(pad.lx); in->ly = deadzone(pad.ly);
    in->rx = deadzone(pad.rx); in->ry = deadzone(pad.ry);

    SceTouchData td;
    memset(&td, 0, sizeof td);
    if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1) > 0) {
        in->nt = (int)td.reportNum > 6 ? 6 : (int)td.reportNum;
        for (int i = 0; i < in->nt; i++) {   /* panel is 1920x1088, screen 960x544 */
            in->t[i].x = td.report[i].x * 0.5f;
            in->t[i].y = td.report[i].y * 0.5f;
        }
    }
    memset(&td, 0, sizeof td);
    if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &td, 1) > 0 && td.reportNum > 0) {
        in->nback = 1;
        in->back.x = td.report[0].x * 0.5f;
        in->back.y = td.report[0].y * (544.f / 890.f);
    }

    uint64_t now = now_ms();
    if (in->nt > 0 && prev_nt == 0) {
        in->touch_began = true;
        down_t = now; down_pos = in->t[0]; moved = multi = false;
    }
    if (in->nt > 0) {
        if (dist(in->t[0], down_pos) > 18.f) moved = true;
        if (in->nt > 1) multi = true;
    }
    if (in->nt == 0 && prev_nt > 0 && !moved && !multi && now - down_t < 300) {
        in->tap = true;
        in->tap_pt = down_pos;
        if (now - last_tap_t < 350 && dist(down_pos, last_tap_pos) < 40.f) { in->dtap = true; last_tap_t = 0; }
        else { last_tap_t = now; last_tap_pos = down_pos; }
    }
    prev_nt = in->nt;
}

/* ---- on-screen keyboard (ASCII) ------------------------------------ */
static void to_w(SceWChar16 *d, const char *s, size_t max) {
    size_t i = 0;
    for (; s[i] && i < max; i++) d[i] = (unsigned char)s[i];
    d[i] = 0;
}

bool ime_get_text(const char *title, const char *initial, char *out, size_t n) {
    static SceWChar16 wtitle[64], winit[SCE_IME_DIALOG_MAX_TEXT_LENGTH + 1], wbuf[SCE_IME_DIALOG_MAX_TEXT_LENGTH + 1];
    to_w(wtitle, title, 60);
    to_w(winit, initial, 150);
    memset(wbuf, 0, sizeof wbuf);

    SceImeDialogParam p;
    sceImeDialogParamInit(&p);
    p.supportedLanguages = SCE_IME_LANGUAGE_ENGLISH;
    p.languagesForced = 0;
    p.type = SCE_IME_TYPE_BASIC_LATIN;
    p.option = SCE_IME_OPTION_NO_AUTO_CAPITALIZATION;
    p.dialogMode = SCE_IME_DIALOG_DIALOG_MODE_WITH_CANCEL;
    p.textBoxMode = SCE_IME_DIALOG_TEXTBOX_MODE_WITH_CLEAR;
    p.title = wtitle;
    p.maxTextLength = (SceUInt32)(n > 150 ? 150 : n - 1);
    p.initialText = winit;
    p.inputTextBuffer = wbuf;
    int r = sceImeDialogInit(&p);
    if (r < 0) { log_msg("sceImeDialogInit 0x%08X", (unsigned)r); return false; }

    while (sceImeDialogGetStatus() != SCE_COMMON_DIALOG_STATUS_FINISHED) {
        vita2d_start_drawing();
        vita2d_clear_screen();
        vita2d_end_drawing();
        vita2d_common_dialog_update();
        vita2d_swap_buffers();
    }
    SceImeDialogResult res;
    memset(&res, 0, sizeof res);
    sceImeDialogGetResult(&res);
    bool ok = res.button == SCE_IME_DIALOG_BUTTON_ENTER;
    if (ok) {
        size_t i = 0;
        for (; wbuf[i] && i < n - 1; i++) out[i] = wbuf[i] < 128 ? (char)wbuf[i] : '?';
        out[i] = 0;
    }
    sceImeDialogTerm();
    return ok;
}
