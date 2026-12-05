/*
 * Lumen Cam - shared declarations.
 * One header for the whole app keeps the C modules small and consistent.
 */
#ifndef LUMEN_COMMON_H
#define LUMEN_COMMON_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <vita2d.h>

#define APP_NAME     "Lumen Cam"
#define APP_VERSION  "1.0"
#define DATA_DIR     "ux0:data/LumenCam"
#define TMP_DIR      "ux0:data/LumenCam/tmp"
#define PIC_DIR      "ux0:picture/LUMEN"
#define CFG_PATH     DATA_DIR "/config.txt"
#define LOG_PATH     DATA_DIR "/log.txt"
#define PENDING_PATH DATA_DIR "/pending.txt"
#define META_PATH    DATA_DIR "/meta.txt"
#define PROV_PATH    DATA_DIR "/providers.txt"
#define CERT_PATH    "app0:resources/cacert.pem"

#define SCREEN_W 960
#define SCREEN_H 544
#define LOG_RING 14

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); }

/* ------------------------------------------------------------------ */
/* Config (util.c)                                                    */
/* ------------------------------------------------------------------ */
typedef struct {
    int cloud;         /* use the free cloud AI upscaler            */
    int auto_enh;      /* enhance every photo automatically         */
    int strength;      /* 0 soft, 1 balanced, 2 strong              */
    int ai_scale;      /* 2 or 4                                    */
    int quality;       /* JPEG quality 85/90/95                     */
    int auto_compare;  /* open compare view when a job finishes     */
    int mirror_front;  /* mirror the front camera                   */
    int swap_rb;       /* fix red/blue swap if colours look wrong   */
    int use_lan;       /* try the user's own LAN server first       */
    int camera;        /* 0 front, 1 rear                           */
    int mode;          /* shooting mode                             */
    int effect;        /* sceCamera effect                          */
    int ev_idx;        /* exposure compensation index (0..16)       */
    int timer;         /* 0, 3, 10 seconds                          */
    int grid;
    int wb;            /* 0 auto, 1 day, 2 fluorescent, 3 tungsten  */
    int flicker;       /* 0 auto, 1 50 Hz, 2 60 Hz                  */
    int debug;
    char lan_url[128];
    char lan_token[96];
} Config;

extern Config g_cfg;

void log_init(void);
void log_msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int  log_ring_get(int i, char *out, size_t n);   /* i = 0 is the newest line */
uint64_t now_ms(void);
void sleep_ms(int ms);
bool file_exists(const char *p);
long file_size(const char *p);
void ensure_dirs(void);
void make_stamp(char *out, size_t n);
void unique_base(const char *prefix, char *out, size_t n);
void config_defaults(void);
void config_load(void);
void config_save(void);
bool meta_add(const char *base, const char *provider, float secs);
bool meta_get(const char *base, char *out, size_t n);

typedef int Mutex;
Mutex mutex_new(const char *name);
void mutex_lock(Mutex m);
void mutex_unlock(Mutex m);
bool thread_run(const char *name, int (*fn)(void *), void *arg, int stack_bytes);

/* ------------------------------------------------------------------ */
/* Images (image.c, enhance.c, merge.c, pano.c)                        */
/* ------------------------------------------------------------------ */
typedef struct { int w, h; uint8_t *px; } Image;   /* packed RGB8 */

Image img_new(int w, int h);
void  img_free(Image *im);
Image img_copy(const Image *s);
Image img_crop(const Image *s, int x, int y, int w, int h);
Image img_resize(const Image *s, int nw, int nh);  /* Lanczos-3 */
bool  jpeg_save(const char *path, const Image *im, int quality);
bool  jpeg_load(const char *path, Image *out, int max_dim, int *orig_w, int *orig_h);
bool  image_decode_mem(const uint8_t *buf, size_t n, Image *out);  /* JPEG, PNG or WebP */
vita2d_texture *tex_from_image(const Image *im);
vita2d_texture *tex_from_jpeg(const char *path, int max_dim);
void  tex_free(vita2d_texture *t);       /* deferred: call tex_flush_free() after swap */
void  tex_flush_free(void);

/* The on-device "Lumen engine": noise, white balance, shadows, highlights, sharpness. */
void  enhance_image(Image *im, int strength);

/* Multi-frame tools. align_shift returns mean abs luma difference, or -1 on failure.
 * The result (dx,dy) means: img(x+dx, y+dy) matches ref(x, y). */
int   align_shift(const Image *ref, const Image *img, int rx, int ry, int *dx, int *dy);
Image merge_night(Image *frames, int n);   /* averages aligned frames: kills low-light noise */
Image merge_hdr(Image *frames, int n);     /* frames: dark, normal, bright (exposure fusion) */

typedef struct Pano Pano;
Pano *pano_new(void);
void  pano_free(Pano *p);
int   pano_feed(Pano *p, const Image *frame);  /* 1 when the frame was stitched in */
int   pano_width(const Pano *p);
int   pano_full(const Pano *p);
Image pano_result(const Pano *p);

/* ------------------------------------------------------------------ */
/* Camera (camera.c)                                                   */
/* ------------------------------------------------------------------ */
extern const int EV_VALUES[17];
bool  cam_open(int dev);
void  cam_close(void);
bool  cam_ready(void);
int   cam_last_error(void);
vita2d_texture *cam_texture(void);
bool  cam_grab(Image *out);
bool  cam_wait_frames(int n, int timeout_ms);
void  cam_apply_settings(void);
void  cam_set_ev(int idx);
float cam_fps(void);

/* ------------------------------------------------------------------ */
/* Cloud + worker (cloud.c, worker.c)                                  */
/* ------------------------------------------------------------------ */
bool net_online(void);
bool cloud_enhance(const char *in_path, const char *out_path, int scale,
                   char *provider, size_t pn, char *err, size_t en);

enum { EV_LOCAL = 1, EV_FINAL = 2 };
typedef struct { char base[64]; int kind; int has_ai; } WorkerEvent;

void worker_start(void);
void worker_enqueue(const char *base, const char *src_path);
bool worker_poll_event(WorkerEvent *ev);
int  worker_status(char *line, size_t n);   /* returns queued+running count */
void worker_set_stage(const char *s);

/* ------------------------------------------------------------------ */
/* UI (ui.c)                                                           */
/* ------------------------------------------------------------------ */
typedef struct { float x, y; } Pt;

typedef struct {
    uint32_t buttons, pressed;
    int lx, ly, rx, ry;          /* sticks, -128..127 */
    int nt;  Pt t[6];            /* front touches, screen pixels */
    int nback; Pt back;          /* rear pad (first touch) */
    bool tap;  Pt tap_pt;        /* a quick tap ended this frame */
    bool dtap;                   /* ...and it was a double tap */
    bool touch_began;            /* first finger went down this frame */
} Input;

#define C_WHITE  RGBA8(255, 255, 255, 255)
#define C_ACCENT RGBA8(255, 196, 64, 255)
#define C_DIM    RGBA8(0, 0, 0, 150)
#define C_PANEL  RGBA8(18, 22, 34, 235)
#define C_GREY   RGBA8(170, 176, 190, 255)

void  ui_init(void);
void  input_poll(Input *in);
void  ui_text(float x, float y, uint32_t color, float scale, const char *fmt, ...)
          __attribute__((format(printf, 5, 6)));
float ui_text_w(float scale, const char *s);
void  ui_toast(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void  ui_draw_toast(void);
void  ui_debug_overlay(void);
bool  ui_hit(Pt p, float x, float y, float w, float h);
bool  ime_get_text(const char *title, const char *initial, char *out, size_t n);

/* ------------------------------------------------------------------ */
/* Screens                                                             */
/* ------------------------------------------------------------------ */
enum { SC_CAMERA, SC_GALLERY, SC_SETTINGS };
extern int g_screen;
extern bool g_running;

void ui_button(float x, float y, float w, float h, const char *label, bool active);
void settings_frame(const Input *in);
void settings_post(void);                /* runs the keyboard; call outside a drawing scene */

void gallery_open(const char *base, bool compare);   /* base may be NULL for the grid */
void gallery_refresh(void);              /* rescan the folder */
void gallery_frame(const Input *in);     /* update + draw, handles grid/viewer/compare */
bool gallery_in_compare(void);

#endif
