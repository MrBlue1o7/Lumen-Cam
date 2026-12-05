/* Camera frames are DMA'd (ABGR, 640x480) straight into a vita2d texture.
 * UNVERIFIED on hardware: the byte order and whether alpha is written. The first
 * frame is probed for alpha, and Settings > "Fix red/blue" swaps channels. */
#include "common.h"
#include <psp2/camera.h>

#define W 640
#define H 480

static vita2d_texture *preview;
static int device, error_code;
static bool opened, active, valid, probed, fix_alpha;
static uint64_t last_frame, fps_start;
static unsigned frames;
static float fps;
const int EV_VALUES[17] = {-20, -17, -15, -13, -10, -7, -5, -3, 0, 3, 5, 7, 10, 13, 15, 17, 20};

static void report(const char *step, int r) {
    if (r != error_code) log_msg("camera %s 0x%08X", step, (unsigned)r);
    error_code = r;
}

void cam_close(void) {
    if (active) sceCameraStop(device);
    if (opened) sceCameraClose(device);
    tex_free(preview);
    preview = NULL;
    opened = active = valid = probed = false;
}

bool cam_open(int dev) {
    cam_close();
    device = dev;
    int r = -1;
    preview = vita2d_create_empty_texture(W, H);
    if (!preview) goto fail;
    uint32_t *px = (uint32_t *)vita2d_texture_get_datap(preview);
    unsigned stride = vita2d_texture_get_stride(preview);
    for (int i = 0; i < (int)(stride / 4) * H; i++) px[i] = 0xFF000000u;
    vita2d_texture_set_filters(preview, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);

    SceCameraInfo info;
    memset(&info, 0, sizeof info);
    info.size = sizeof info;
    info.priority = SCE_CAMERA_PRIORITY_SHARE;
    info.format = SCE_CAMERA_FORMAT_ABGR;
    info.resolution = SCE_CAMERA_RESOLUTION_640_480;
    info.framerate = SCE_CAMERA_FRAMERATE_30_FPS;
    info.sizeIBase = stride * H;
    info.pitch = (uint16_t)(stride - W * 4);
    info.pIBase = px;
    for (int attempt = 0; attempt < 2; attempt++) {
        r = sceCameraOpen(dev, &info);
        if (r >= 0) break;
        if ((unsigned)r != (unsigned)SCE_CAMERA_ERROR_BAD_FRAMERATE) goto fail;
        info.framerate = SCE_CAMERA_FRAMERATE_15_FPS;
    }
    if (r < 0) goto fail;
    opened = true;
    r = sceCameraStart(dev);
    if (r < 0) goto fail;
    active = true;
    last_frame = UINT64_MAX;
    fps_start = now_ms(); frames = 0; fps = 0;
    error_code = 0;
    cam_apply_settings();
    log_msg("camera %d open: framerate %d", dev, info.framerate);
    return true;
fail:
    report("open/start", r);
    cam_close();
    return false;
}

static void ctl(const char *name, int r) {
    if (r < 0) log_msg("camera %s 0x%08X", name, (unsigned)r);
}

void cam_set_ev(int idx) {
    if (active) ctl("EV", sceCameraSetEV(device, EV_VALUES[clampi(idx, 0, 16)]));
}

void cam_apply_settings(void) {
    if (!active) return;
    static const int wb[] = {SCE_CAMERA_WB_AUTO, SCE_CAMERA_WB_DAY, SCE_CAMERA_WB_CWF, SCE_CAMERA_WB_SLSA};
    static const int fl[] = {SCE_CAMERA_ANTIFLICKER_AUTO, SCE_CAMERA_ANTIFLICKER_50HZ, SCE_CAMERA_ANTIFLICKER_60HZ};
    ctl("WB", sceCameraSetWhiteBalance(device, wb[clampi(g_cfg.wb, 0, 3)]));
    ctl("flicker", sceCameraSetAntiFlicker(device, fl[clampi(g_cfg.flicker, 0, 2)]));
    ctl("effect", sceCameraSetEffect(device, g_cfg.effect));
    ctl("night", sceCameraSetNightmode(device, g_cfg.mode == 1 ? SCE_CAMERA_NIGHTMODE_LESS10 : SCE_CAMERA_NIGHTMODE_OFF));
    ctl("reverse", sceCameraSetReverse(device, (device == SCE_CAMERA_DEVICE_FRONT && g_cfg.mirror_front)
                                                   ? SCE_CAMERA_REVERSE_MIRROR : SCE_CAMERA_REVERSE_OFF));
    cam_set_ev(g_cfg.ev_idx);
}

/* Returns true when a new frame arrived. */
static bool refresh(void) {
    if (!active) return false;
    SceCameraRead rd;
    memset(&rd, 0, sizeof rd);
    rd.size = sizeof rd;
    rd.mode = 0;
    int r = sceCameraRead(device, &rd);
    if (r < 0) {
        if ((unsigned)r != (unsigned)SCE_CAMERA_ERROR_TIMEOUT &&
            (unsigned)r != (unsigned)SCE_CAMERA_ERROR_ALREADY_READ) report("read", r);
        return false;
    }
    if (rd.frame == last_frame) return false;
    last_frame = rd.frame;
    error_code = 0;
    uint32_t *px = (uint32_t *)vita2d_texture_get_datap(preview);
    unsigned stride = vita2d_texture_get_stride(preview) / 4;
    if (!probed) {   /* does the camera write alpha? If not, force it so the texture is visible */
        fix_alpha = (px[(H / 2) * stride + W / 2] >> 24) != 0xFF;
        probed = true;
        log_msg("camera alpha probe: fix_alpha=%d", fix_alpha);
    }
    if (fix_alpha || g_cfg.swap_rb) {
        for (int y = 0; y < H; y++) {
            uint32_t *row = px + (size_t)y * stride;
            for (int x = 0; x < W; x++) {
                uint32_t p = row[x];
                if (g_cfg.swap_rb) p = (p & 0xFF00FF00u) | ((p & 0xFF) << 16) | ((p >> 16) & 0xFF);
                row[x] = p | 0xFF000000u;
            }
        }
    }
    valid = true;
    frames++;
    uint64_t t = now_ms();
    if (t - fps_start >= 1000) { fps = frames * 1000.f / (t - fps_start); fps_start = t; frames = 0; }
    return true;
}

vita2d_texture *cam_texture(void) { refresh(); return valid ? preview : NULL; }
bool cam_ready(void) { return valid; }
int cam_last_error(void) { return error_code; }
float cam_fps(void) { return fps; }

/* Wait for n fresh frames (between burst / bracketed shots). True if all arrived. */
bool cam_wait_frames(int n, int timeout_ms) {
    uint64_t end = now_ms() + (uint64_t)timeout_ms;
    while (n > 0 && now_ms() < end) {
        if (refresh()) n--; else sleep_ms(3);
    }
    return n <= 0;
}

/* The frame on screen, as RGB. Bytes R,G,B,A in texture memory. */
bool cam_grab(Image *out) {
    out->px = NULL; out->w = out->h = 0;
    if (!valid) return false;
    *out = img_new(W, H);
    if (!out->px) return false;
    const uint32_t *base = (const uint32_t *)vita2d_texture_get_datap(preview);
    unsigned stride = vita2d_texture_get_stride(preview) / 4;
    for (int y = 0; y < H; y++) {
        const uint8_t *s = (const uint8_t *)(base + (size_t)y * stride);
        uint8_t *d = out->px + (size_t)y * W * 3;
        for (int x = 0; x < W; x++, s += 4, d += 3) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; }
    }
    return true;
}
