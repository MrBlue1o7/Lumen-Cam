/* Lumen Cam - startup, main loop, camera screen and the four shooting modes. */
#include "common.h"
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/sysmodule.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/common_dialog.h>
#include <psp2/kernel/processmgr.h>

/* Room for a 2560x1920 AI result plus its decode buffer. */
int _newlib_heap_size_user = 160 * 1024 * 1024;

int g_screen = SC_CAMERA;
bool g_running = true;

#define PV_X 117       /* the 4:3 preview, scaled to full screen height */
#define PV_W 726
#define SHUT_X 901
#define SHUT_Y 272

static const char *const MODE_NAMES[] = {"Photo", "Night", "HDR", "Panorama"};
static const char *const FX_NAMES[] = {"Normal", "Negative", "B&W", "Sepia", "Blue", "Red", "Green"};
static const int TIMERS[] = {0, 3, 10};

static float flash;               /* shutter flash, 1 -> 0 */
static uint64_t timer_end;
static bool want_fire;
static char opened_for[64];

static void begin(void) { vita2d_start_drawing(); vita2d_clear_screen(); }
static void end_frame(void) { vita2d_end_drawing(); vita2d_swap_buffers(); tex_flush_free(); }

static void draw_preview(void) {
    vita2d_texture *t = cam_texture();
    if (t) {
        vita2d_draw_texture_scale(t, PV_X, 0, PV_W / 640.f, SCREEN_H / 480.f);
        if (g_cfg.grid) {
            for (int i = 1; i < 3; i++) {
                vita2d_draw_rectangle(PV_X + PV_W * i / 3.f, 0, 1, SCREEN_H, RGBA8(255, 255, 255, 90));
                vita2d_draw_rectangle(PV_X, SCREEN_H * i / 3.f, PV_W, 1, RGBA8(255, 255, 255, 90));
            }
        }
    } else {
        int e = cam_last_error();
        ui_text(PV_X + 190, 240, C_WHITE, 0.9f, e ? "Camera error 0x%08X" : "Starting camera...", (unsigned)e);
        if (e) ui_text(PV_X + 150, 270, C_GREY, 0.65f, "Is another app using the camera? Retrying...");
    }
}

/* A frame used while a capture routine is blocking the main loop. */
static void busy_frame(const char *msg, float progress) {
    begin();
    draw_preview();
    vita2d_draw_rectangle(0, 0, PV_X, SCREEN_H, RGBA8(10, 12, 20, 255));
    vita2d_draw_rectangle(PV_X + PV_W, 0, SCREEN_W - PV_X - PV_W, SCREEN_H, RGBA8(10, 12, 20, 255));
    float w = ui_text_w(0.9f, msg) + 40;
    vita2d_draw_rectangle((SCREEN_W - w) / 2, 400, w, 40, C_DIM);
    ui_text((SCREEN_W - w) / 2 + 20, 408, C_WHITE, 0.9f, "%s", msg);
    vita2d_draw_rectangle(PV_X + 60, 452, PV_W - 120, 8, RGBA8(255, 255, 255, 60));
    vita2d_draw_rectangle(PV_X + 60, 452, (PV_W - 120) * clampf(progress, 0, 1), 8, C_ACCENT);
    ui_debug_overlay();
    end_frame();
}

/* ---- capture ---------------------------------------------------------- */
static void save_and_queue(Image *im) {
    char base[64], path[200];
    unique_base("IMG", base, sizeof base);
    snprintf(path, sizeof path, "%s/%s.jpg", PIC_DIR, base);
    if (!jpeg_save(path, im, 97)) { ui_toast("Could not save the photo (is ux0 full?)"); return; }
    flash = 1.f;
    if (g_cfg.auto_enh) { worker_enqueue(base, path); ui_toast("Saved - enhancing in the background"); }
    else ui_toast("Saved");
    log_msg("saved %s (%dx%d)", base, im->w, im->h);
}

static void capture_photo(void) {
    Image im;
    if (!cam_grab(&im)) { ui_toast("No camera frame yet"); return; }
    save_and_queue(&im);
    img_free(&im);
}

/* Night: stack aligned frames; averaging N frames cuts noise by about sqrt(N). */
static void capture_night(void) {
    Image fr[6];
    int n = 0;
    for (; n < 6; n++) {
        busy_frame("Night: hold still...", n / 6.f);
        cam_wait_frames(2, 400);
        if (!cam_grab(&fr[n])) break;
    }
    if (n >= 2) {
        busy_frame("Night: merging frames...", 1.f);
        Image m = merge_night(fr, n);
        if (m.px) { save_and_queue(&m); img_free(&m); }
        else ui_toast("Night merge failed (out of memory?)");
    } else if (n == 1) save_and_queue(&fr[0]);
    else ui_toast("No camera frame yet");
    for (int i = 0; i < n; i++) img_free(&fr[i]);
}

/* HDR: dark / normal / bright exposures fused so skies and shadows both keep detail. */
static void capture_hdr(void) {
    static const int HDR_EV[3] = {3, 8, 13};   /* EV -1.3, 0, +1.3 (indices into EV_VALUES) */
    Image fr[3];
    int n = 0;
    for (; n < 3; n++) {
        busy_frame("HDR: hold still...", n / 3.f);
        cam_set_ev(HDR_EV[n]);
        cam_wait_frames(10, 1500);   /* let auto-exposure settle on the new EV */
        if (!cam_grab(&fr[n])) break;
    }
    cam_set_ev(g_cfg.ev_idx);
    if (n == 3) {
        busy_frame("HDR: merging exposures...", 1.f);
        Image m = merge_hdr(fr, 3);
        if (m.px) { save_and_queue(&m); img_free(&m); }
        else ui_toast("HDR merge failed (out of memory?)");
    } else ui_toast("HDR capture failed");
    for (int i = 0; i < n; i++) img_free(&fr[i]);
}

/* Panorama: sweep the Vita slowly to the right; frames are matched and blended. */
static void capture_panorama(void) {
    Pano *p = pano_new();
    if (!p) { ui_toast("Not enough memory for a panorama"); return; }
    int miss = 0;
    for (;;) {
        Input in;
        input_poll(&in);
        if ((in.pressed & (SCE_CTRL_CROSS | SCE_CTRL_RTRIGGER | SCE_CTRL_CIRCLE)) ||
            (in.tap && ui_hit(in.tap_pt, PV_X + PV_W, 0, SCREEN_W - PV_X - PV_W, SCREEN_H)) || pano_full(p))
            break;
        if (cam_wait_frames(1, 150)) {
            Image f;
            if (cam_grab(&f)) { miss = pano_feed(p, &f) ? 0 : miss + 1; img_free(&f); }
        }
        char msg[96];
        snprintf(msg, sizeof msg, miss > 8 ? "Pan slowly and steadily to the right" :
                 "Panorama %d px - press shutter to finish", pano_width(p));
        busy_frame(msg, pano_width(p) / 1920.f);
    }
    Image r = pano_result(p);
    pano_free(p);
    if (!r.px || r.w < 700) { img_free(&r); ui_toast("Panorama too short - sweep further"); return; }
    char base[64], path[200];
    unique_base("PANO", base, sizeof base);
    snprintf(path, sizeof path, "%s/%s.jpg", PIC_DIR, base);
    if (jpeg_save(path, &r, 95)) {
        flash = 1.f;
        if (g_cfg.auto_enh) worker_enqueue(base, path);
        ui_toast("Panorama saved (%dx%d)", r.w, r.h);
    } else ui_toast("Could not save the panorama");
    img_free(&r);
}

static void fire(void) {
    switch (g_cfg.mode) {
    case 1: capture_night(); break;
    case 2: capture_hdr(); break;
    case 3: capture_panorama(); break;
    default: capture_photo(); break;
    }
}

static void shutter(void) {
    if (timer_end) { timer_end = 0; ui_toast("Timer cancelled"); return; }
    if (!cam_ready()) { ui_toast("Camera is not ready"); return; }
    if (g_cfg.timer && g_cfg.mode != 3) { timer_end = now_ms() + (uint64_t)g_cfg.timer * 1000; return; }
    want_fire = true;
}

/* ---- camera screen ---------------------------------------------------- */
static void switch_camera(void) {
    g_cfg.camera = !g_cfg.camera;
    config_save();
    if (!cam_open(g_cfg.camera)) ui_toast("Could not open that camera");
}

static void cycle_mode(void) {
    g_cfg.mode = (g_cfg.mode + 1) % 4;
    cam_apply_settings();
    config_save();
    static const char *const hint[] = {"Photo", "Night: stacks 6 frames to remove noise", "HDR: fuses 3 exposures",
                                       "Panorama: press shutter, sweep right, press again"};
    ui_toast("%s", hint[g_cfg.mode]);
}

static void change_ev(int d) {
    g_cfg.ev_idx = clampi(g_cfg.ev_idx + d, 0, 16);
    cam_set_ev(g_cfg.ev_idx);
}

static void cycle_effect(int d) {
    g_cfg.effect = (g_cfg.effect + d + 7) % 7;
    cam_apply_settings();
}

static void camera_frame(const Input *in) {
    static uint64_t retry_at;
    uint64_t now = now_ms();
    if (!cam_ready() && cam_last_error() && now > retry_at) { retry_at = now + 3000; cam_open(g_cfg.camera); }

    uint32_t p = in->pressed;
    if (p & (SCE_CTRL_CROSS | SCE_CTRL_RTRIGGER)) shutter();
    if (p & SCE_CTRL_LTRIGGER) switch_camera();
    if (p & SCE_CTRL_TRIANGLE) cycle_mode();
    if (p & SCE_CTRL_SQUARE) { for (int i = 0; i < 3; i++) if (TIMERS[i] == g_cfg.timer) { g_cfg.timer = TIMERS[(i + 1) % 3]; break; } }
    if (p & SCE_CTRL_SELECT) gallery_open(NULL, false);
    if (p & SCE_CTRL_START) g_screen = SC_SETTINGS;
    if (p & SCE_CTRL_UP) change_ev(1);
    if (p & SCE_CTRL_DOWN) change_ev(-1);
    if (p & SCE_CTRL_RIGHT) cycle_effect(1);
    if (p & SCE_CTRL_LEFT) cycle_effect(-1);

    if (in->tap) {
        Pt t = in->tap_pt;
        float dx = t.x - SHUT_X, dy = t.y - SHUT_Y;
        if (dx * dx + dy * dy < 52 * 52) shutter();
        else if (ui_hit(t, 8, 14, 101, 46)) cycle_mode();
        else if (ui_hit(t, 8, 70, 101, 46)) { for (int i = 0; i < 3; i++) if (TIMERS[i] == g_cfg.timer) { g_cfg.timer = TIMERS[(i + 1) % 3]; break; } }
        else if (ui_hit(t, 8, 126, 101, 46)) { g_cfg.ev_idx = 8; cam_set_ev(8); }
        else if (ui_hit(t, 8, 182, 101, 46)) cycle_effect(1);
        else if (ui_hit(t, 8, 238, 101, 46)) g_cfg.grid = !g_cfg.grid;
        else if (ui_hit(t, 8, 294, 101, 46)) g_screen = SC_SETTINGS;
        else if (ui_hit(t, 851, 14, 100, 46)) switch_camera();
        else if (ui_hit(t, 851, 470, 100, 46)) gallery_open(NULL, false);
    }

    if (timer_end) {
        if (now >= timer_end) { timer_end = 0; want_fire = true; }
    }

    draw_preview();
    vita2d_draw_rectangle(0, 0, PV_X, SCREEN_H, RGBA8(10, 12, 20, 255));
    vita2d_draw_rectangle(PV_X + PV_W, 0, SCREEN_W - PV_X - PV_W, SCREEN_H, RGBA8(10, 12, 20, 255));

    char b[40];
    ui_button(8, 14, 101, 46, MODE_NAMES[g_cfg.mode], true);
    snprintf(b, sizeof b, g_cfg.timer ? "Timer %ds" : "Timer off", g_cfg.timer);
    ui_button(8, 70, 101, 46, b, g_cfg.timer != 0);
    snprintf(b, sizeof b, "EV %+.1f", EV_VALUES[g_cfg.ev_idx] / 10.f);
    ui_button(8, 126, 101, 46, b, g_cfg.ev_idx != 8);
    ui_button(8, 182, 101, 46, FX_NAMES[g_cfg.effect], g_cfg.effect != 0);
    ui_button(8, 238, 101, 46, g_cfg.grid ? "Grid on" : "Grid off", g_cfg.grid);
    ui_button(8, 294, 101, 46, "Settings", false);
    ui_button(851, 14, 100, 46, g_cfg.camera ? "Rear" : "Front", false);
    ui_button(851, 470, 100, 46, "Gallery", false);
    vita2d_draw_fill_circle(SHUT_X, SHUT_Y, 46, C_WHITE);
    vita2d_draw_fill_circle(SHUT_X, SHUT_Y, 38, timer_end ? RGBA8(255, 90, 80, 255) : RGBA8(235, 235, 235, 255));
    ui_text(8, 356, C_GREY, 0.55f, "D-pad: EV / effect");
    ui_text(8, 372, C_GREY, 0.55f, "Triangle: mode");
    ui_text(8, 388, C_GREY, 0.55f, "Square: timer");
    ui_text(8, 404, C_GREY, 0.55f, "L: flip camera");
    ui_text(8, 420, C_GREY, 0.55f, "Select: gallery");

    char st[96];
    int n = worker_status(st, sizeof st);
    if (n) {
        vita2d_draw_rectangle(PV_X + 6, 6, 330, 26, C_DIM);
        ui_text(PV_X + 14, 8, C_ACCENT, 0.65f, "Enhancing (%d): %.34s", n, st);
    }
    if (timer_end) ui_text(PV_X + PV_W / 2 - 40, 190, C_WHITE, 4.0f, "%d", (int)((timer_end - now) / 1000 + 1));
    if (flash > 0) {
        vita2d_draw_rectangle(0, 0, SCREEN_W, SCREEN_H, RGBA8(255, 255, 255, (int)(flash * 200)));
        flash -= 0.09f;
    }
}

/* ---- worker events ------------------------------------------------------ */
static void handle_event(const WorkerEvent *ev) {
    gallery_refresh();
    bool pano = !strncmp(ev->base, "PANO_", 5);
    if (ev->kind == EV_FINAL && ev->has_ai) ui_toast("AI-enhanced photo ready");
    else if (ev->kind == EV_FINAL && !pano && (g_cfg.cloud || g_cfg.use_lan)) ui_toast("AI server unavailable - kept the Lumen version");
    if (g_cfg.auto_compare && g_screen == SC_CAMERA && strcmp(opened_for, ev->base)) {
        snprintf(opened_for, sizeof opened_for, "%s", ev->base);
        gallery_open(ev->base, true);
    }
}

/* ---- startup ------------------------------------------------------------ */
static void init_system(void) {
    log_init();
    ensure_dirs();
    config_load();
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);

    int r = sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    if (r < 0) log_msg("load NET module 0x%08X", (unsigned)r);
    r = sceSysmoduleLoadModule(SCE_SYSMODULE_IME);
    if (r < 0) log_msg("load IME module 0x%08X", (unsigned)r);
    SceNetInitParam np;
    np.size = 1024 * 1024;
    np.flags = 0;
    np.memory = malloc((size_t)np.size);
    r = sceNetInit(&np);
    if (r < 0) log_msg("sceNetInit 0x%08X", (unsigned)r);
    r = sceNetCtlInit();
    if (r < 0) log_msg("sceNetCtlInit 0x%08X", (unsigned)r);
    SceCommonDialogConfigParam cp;
    sceCommonDialogConfigParamInit(&cp);
    sceCommonDialogSetConfigParam(&cp);

    vita2d_init();
    vita2d_set_clear_color(RGBA8(0, 0, 0, 255));
    ui_init();
    worker_start();
    if (!cam_open(g_cfg.camera)) log_msg("initial camera open failed 0x%08X", (unsigned)cam_last_error());
}

int main(void) {
    init_system();
    ui_toast("Welcome to %s - photos are enhanced automatically", APP_NAME);
    while (g_running) {
        Input in;
        input_poll(&in);
        WorkerEvent ev;
        while (worker_poll_event(&ev)) handle_event(&ev);
        char st[8];
        if (worker_status(st, sizeof st) > 0) sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);

        begin();
        switch (g_screen) {
        case SC_GALLERY: gallery_frame(&in); break;
        case SC_SETTINGS: settings_frame(&in); break;
        default: camera_frame(&in); break;
        }
        ui_draw_toast();
        ui_debug_overlay();
        end_frame();

        if (want_fire) { want_fire = false; fire(); }
        settings_post();
    }
    config_save();
    cam_close();
    vita2d_wait_rendering_done();
    tex_flush_free();
    vita2d_fini();
    sceKernelExitProcess(0);
    return 0;
}
