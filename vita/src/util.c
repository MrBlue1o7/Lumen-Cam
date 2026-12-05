/* Lumen Cam - logging, config, files, threads. */
#include "common.h"
#include <stdarg.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/rtc.h>

Config g_cfg;

static FILE *s_log;
static char s_ring[LOG_RING][120];
static volatile int s_ring_head;

uint64_t now_ms(void) { return sceKernelGetProcessTimeWide() / 1000ULL; }
void sleep_ms(int ms) { sceKernelDelayThread((SceUInt32)ms * 1000u); }

long file_size(const char *p) {
    FILE *f = fopen(p, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fclose(f);
    return n;
}
bool file_exists(const char *p) { return file_size(p) >= 0; }

void ensure_dirs(void) {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir(DATA_DIR, 0777);
    sceIoMkdir(TMP_DIR, 0777);
    sceIoMkdir("ux0:picture", 0777);
    sceIoMkdir(PIC_DIR, 0777);
}

void log_init(void) {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir(DATA_DIR, 0777);
    if (file_size(LOG_PATH) > 256 * 1024) remove(LOG_PATH);
    s_log = fopen(LOG_PATH, "a");
    log_msg("---- %s %s started ----", APP_NAME, APP_VERSION);
}

void log_msg(const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (s_log) {
        fprintf(s_log, "[%llu] %s\n", (unsigned long long)now_ms(), line);
        fflush(s_log);
    }
    int h = s_ring_head;
    snprintf(s_ring[h % LOG_RING], sizeof s_ring[0], "%s", line);
    s_ring_head = h + 1;
}

int log_ring_get(int i, char *out, size_t n) {
    int h = s_ring_head;
    if (i >= LOG_RING || i >= h) return 0;
    snprintf(out, n, "%s", s_ring[(h - 1 - i) % LOG_RING]);
    return 1;
}

void make_stamp(char *out, size_t n) {
    SceDateTime t;
    sceRtcGetCurrentClockLocalTime(&t);
    snprintf(out, n, "%04d%02d%02d_%02d%02d%02d", t.year, t.month, t.day, t.hour, t.minute, t.second);
}

/* IMG_<stamp>, or IMG_<stamp>_2 when two shots land in the same second. */
void unique_base(const char *prefix, char *out, size_t n) {
    char stamp[32], path[200];
    make_stamp(stamp, sizeof stamp);
    snprintf(out, n, "%s_%s", prefix, stamp);
    for (int i = 2; i < 100; i++) {
        snprintf(path, sizeof path, "%s/%s.jpg", PIC_DIR, out);
        if (!file_exists(path)) return;
        snprintf(out, n, "%s_%s_%d", prefix, stamp, i);
    }
}

/* ---- config ------------------------------------------------------- */
static const struct { const char *k; int *v; } KVS[] = {
    {"cloud", &g_cfg.cloud},           {"auto_enh", &g_cfg.auto_enh},
    {"strength", &g_cfg.strength},     {"ai_scale", &g_cfg.ai_scale},
    {"quality", &g_cfg.quality},       {"auto_compare", &g_cfg.auto_compare},
    {"mirror_front", &g_cfg.mirror_front}, {"swap_rb", &g_cfg.swap_rb},
    {"use_lan", &g_cfg.use_lan},       {"camera", &g_cfg.camera},
    {"mode", &g_cfg.mode},             {"effect", &g_cfg.effect},
    {"ev_idx", &g_cfg.ev_idx},         {"timer", &g_cfg.timer},
    {"grid", &g_cfg.grid},             {"wb", &g_cfg.wb},
    {"flicker", &g_cfg.flicker},       {"debug", &g_cfg.debug},
};

void config_defaults(void) {
    memset(&g_cfg, 0, sizeof g_cfg);
    g_cfg.cloud = 1;
    g_cfg.auto_enh = 1;
    g_cfg.strength = 1;
    g_cfg.ai_scale = 2;
    g_cfg.quality = 95;
    g_cfg.auto_compare = 1;
    g_cfg.mirror_front = 1;
    g_cfg.camera = 1;
    g_cfg.ev_idx = 8;
}

void config_load(void) {
    config_defaults();
    FILE *f = fopen(CFG_PATH, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *val = eq + 1;
        val[strcspn(val, "\r\n")] = 0;
        for (size_t i = 0; i < sizeof KVS / sizeof KVS[0]; i++)
            if (!strcmp(line, KVS[i].k)) *KVS[i].v = atoi(val);
        if (!strcmp(line, "lan_url")) snprintf(g_cfg.lan_url, sizeof g_cfg.lan_url, "%s", val);
        if (!strcmp(line, "lan_token")) snprintf(g_cfg.lan_token, sizeof g_cfg.lan_token, "%s", val);
    }
    fclose(f);
    g_cfg.strength = clampi(g_cfg.strength, 0, 2);
    g_cfg.ai_scale = g_cfg.ai_scale == 4 ? 4 : 2;
    g_cfg.quality = clampi(g_cfg.quality, 80, 98);
    g_cfg.ev_idx = clampi(g_cfg.ev_idx, 0, 16);
    g_cfg.camera = g_cfg.camera ? 1 : 0;
    g_cfg.mode = clampi(g_cfg.mode, 0, 3);
    g_cfg.effect = clampi(g_cfg.effect, 0, 6);
    g_cfg.wb = clampi(g_cfg.wb, 0, 3);
    g_cfg.flicker = clampi(g_cfg.flicker, 0, 2);
}

void config_save(void) {
    FILE *f = fopen(CFG_PATH, "w");
    if (!f) { log_msg("config_save: cannot open %s", CFG_PATH); return; }
    for (size_t i = 0; i < sizeof KVS / sizeof KVS[0]; i++) fprintf(f, "%s=%d\n", KVS[i].k, *KVS[i].v);
    fprintf(f, "lan_url=%s\nlan_token=%s\n", g_cfg.lan_url, g_cfg.lan_token);
    fclose(f);
}

/* ---- per-photo metadata: which provider made the AI version --------- */
bool meta_add(const char *base, const char *provider, float secs) {
    FILE *f = fopen(META_PATH, "a");
    if (!f) return false;
    fprintf(f, "%s|%s|%.1f\n", base, provider, secs);
    fclose(f);
    return true;
}

bool meta_get(const char *base, char *out, size_t n) {
    FILE *f = fopen(META_PATH, "r");
    if (!f) return false;
    char line[200];
    bool found = false;
    size_t bl = strlen(base);
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, base, bl) && line[bl] == '|') {
            char *p = line + bl + 1;
            char *e = strchr(p, '|');
            if (e) *e = 0;
            snprintf(out, n, "%s", p);
            found = true;
        }
    }
    fclose(f);
    return found;
}

/* ---- threads ------------------------------------------------------- */
Mutex mutex_new(const char *name) { return sceKernelCreateMutex(name, 0, 0, NULL); }
void mutex_lock(Mutex m) { sceKernelLockMutex(m, 1, NULL); }
void mutex_unlock(Mutex m) { sceKernelUnlockMutex(m, 1); }

typedef struct { int (*fn)(void *); void *arg; } ThreadStart;

static int thread_tramp(SceSize sz, void *argp) {
    (void)sz;
    ThreadStart ts = *(ThreadStart *)argp;
    return ts.fn(ts.arg);
}

bool thread_run(const char *name, int (*fn)(void *), void *arg, int stack_bytes) {
    SceUID id = sceKernelCreateThread(name, thread_tramp, 0x10000100, stack_bytes, 0, 0, NULL);
    if (id < 0) { log_msg("thread %s create failed 0x%08X", name, (unsigned)id); return false; }
    ThreadStart ts = { fn, arg };
    int r = sceKernelStartThread(id, sizeof ts, &ts);
    if (r < 0) { log_msg("thread %s start failed 0x%08X", name, (unsigned)r); return false; }
    return true;
}
