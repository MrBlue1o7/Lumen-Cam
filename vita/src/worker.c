/*
 * Background enhancer. Per photo:
 *   1. Lumen engine on the Vita (noise, white balance, shadows, highlights) -> <base>_LX.jpg (2x)
 *   2. free cloud AI (Real-ESRGAN) on that cleaned image -> <base>_AI.jpg
 * Originals are never touched. The queue survives app exit (pending.txt) and is retried
 * when the Wi-Fi was down.
 */
#include "common.h"
#include <curl/curl.h>
#include <psp2/kernel/processmgr.h>

#define MAXQ 48
#define MAX_TRIES 4

typedef struct { char base[64]; int tries; uint64_t ready; } QItem;

static QItem q[MAXQ];
static int qn;
static Mutex mtx = -1;
static WorkerEvent evq[16];
static int ev_n;
static char stage[96];
static char current[64];
static volatile int busy;

static void save_pending(void) {   /* caller holds the mutex */
    FILE *f = fopen(PENDING_PATH, "w");
    if (!f) return;
    if (current[0]) fprintf(f, "%s\n", current);
    for (int i = 0; i < qn; i++) fprintf(f, "%s\n", q[i].base);
    fclose(f);
}

static void push_event(const char *base, int kind, int has_ai) {
    mutex_lock(mtx);
    if (ev_n == 16) memmove(evq, evq + 1, 15 * sizeof evq[0]), ev_n = 15;
    snprintf(evq[ev_n].base, sizeof evq[0].base, "%s", base);
    evq[ev_n].kind = kind;
    evq[ev_n].has_ai = has_ai;
    ev_n++;
    mutex_unlock(mtx);
}

void worker_set_stage(const char *s) {
    mutex_lock(mtx);
    snprintf(stage, sizeof stage, "%s", s);
    mutex_unlock(mtx);
}

void worker_enqueue(const char *base, const char *src_path) {
    (void)src_path;   /* the file always lives at PIC_DIR/<base>.jpg */
    mutex_lock(mtx);
    bool dup = !strcmp(current, base);
    for (int i = 0; i < qn; i++) dup |= !strcmp(q[i].base, base);
    if (!dup && qn < MAXQ) {
        snprintf(q[qn].base, sizeof q[qn].base, "%s", base);
        q[qn].tries = 0; q[qn].ready = 0;
        qn++;
        save_pending();
    }
    mutex_unlock(mtx);
}

bool worker_poll_event(WorkerEvent *ev) {
    bool got = false;
    mutex_lock(mtx);
    if (ev_n) { *ev = evq[0]; memmove(evq, evq + 1, (size_t)(--ev_n) * sizeof evq[0]); got = true; }
    mutex_unlock(mtx);
    return got;
}

int worker_status(char *line, size_t n) {
    mutex_lock(mtx);
    int count = qn + (busy ? 1 : 0);
    if (busy) snprintf(line, n, "%s", stage); else if (qn) snprintf(line, n, "Waiting to retry"); else line[0] = 0;
    mutex_unlock(mtx);
    return count;
}

/* Returns 1 when the cloud step should be retried later (offline / server down). */
static int process(const char *base) {
    char orig[200], lx[200], ai[200], tin[200], tout[200];
    snprintf(orig, sizeof orig, "%s/%s.jpg", PIC_DIR, base);
    snprintf(lx, sizeof lx, "%s/%s_LX.jpg", PIC_DIR, base);
    snprintf(ai, sizeof ai, "%s/%s_AI.jpg", PIC_DIR, base);
    snprintf(tin, sizeof tin, "%s/%s_in.jpg", TMP_DIR, base);
    snprintf(tout, sizeof tout, "%s/%s_out.jpg", TMP_DIR, base);
    bool pano = !strncmp(base, "PANO_", 5);
    uint64_t t0 = now_ms();

    Image im;
    if (!jpeg_load(orig, &im, 0, NULL, NULL)) { log_msg("worker: cannot load %s", orig); return 0; }
    worker_set_stage("Lumen engine: cleaning up...");
    enhance_image(&im, g_cfg.strength);

    if (pano) {   /* panoramas stay full-size: local clean-up only */
        jpeg_save(lx, &im, g_cfg.quality);
        img_free(&im);
        push_event(base, EV_FINAL, 0);
        return 0;
    }

    bool want_cloud = g_cfg.cloud || (g_cfg.use_lan && g_cfg.lan_url[0]);
    if (want_cloud) jpeg_save(tin, &im, 95);
    worker_set_stage("Lumen engine: upscaling...");
    Image big = img_resize(&im, im.w * 2, im.h * 2);
    img_free(&im);
    if (big.px) { jpeg_save(lx, &big, g_cfg.quality); img_free(&big); }
    push_event(base, EV_LOCAL, 0);

    int retry = 0, has_ai = file_exists(ai);
    if (want_cloud && !has_ai) {
        char prov[48] = "", err[160] = "";
        if (cloud_enhance(tin, tout, g_cfg.ai_scale, prov, sizeof prov, err, sizeof err)) {
            remove(ai);
            if (rename(tout, ai) == 0) {
                has_ai = 1;
                meta_add(base, prov, (now_ms() - t0) / 1000.f);
            } else log_msg("worker: rename to %s failed", ai);
        } else {
            log_msg("worker: cloud failed for %s: %s", base, err);
            /* Network trouble is worth retrying; a rejected image is not. */
            retry = !strncmp(err, "offline", 7) || strstr(err, "network error") || strstr(err, "not responding");
        }
    }
    remove(tin); remove(tout);
    log_msg("worker: %s done in %.1fs (ai=%d)", base, (now_ms() - t0) / 1000.f, has_ai);
    if (!retry) push_event(base, EV_FINAL, has_ai);
    return retry;
}

static int worker_main(void *arg) {
    (void)arg;
    curl_global_init(CURL_GLOBAL_DEFAULT);
    for (;;) {
        QItem it;
        bool have = false;
        mutex_lock(mtx);
        uint64_t now = now_ms();
        for (int i = 0; i < qn; i++) {
            if (q[i].ready > now) continue;
            it = q[i];
            memmove(q + i, q + i + 1, (size_t)(qn - i - 1) * sizeof q[0]);
            qn--;
            snprintf(current, sizeof current, "%s", it.base);
            busy = 1;
            have = true;
            break;
        }
        mutex_unlock(mtx);
        if (!have) { sleep_ms(400); continue; }

        int retry = process(it.base);

        mutex_lock(mtx);
        current[0] = 0;
        busy = 0;
        if (retry && it.tries + 1 < MAX_TRIES && qn < MAXQ) {
            it.tries++;
            it.ready = now_ms() + 90000;
            q[qn++] = it;
        } else if (retry) {
            mutex_unlock(mtx);
            push_event(it.base, EV_FINAL, 0);   /* gave up; the local version stays */
            mutex_lock(mtx);
        }
        save_pending();
        mutex_unlock(mtx);
    }
    return 0;
}

void worker_start(void) {
    mtx = mutex_new("lumen_q");
    FILE *f = fopen(PENDING_PATH, "r");
    char line[96];
    while (f && fgets(line, sizeof line, f) && qn < MAXQ) {
        line[strcspn(line, "\r\n")] = 0;
        char path[200];
        snprintf(path, sizeof path, "%s/%s.jpg", PIC_DIR, line);
        if (line[0] && file_exists(path)) {
            snprintf(q[qn].base, sizeof q[qn].base, "%s", line);
            q[qn].tries = 0; q[qn].ready = 0;
            qn++;
        }
    }
    if (f) fclose(f);
    thread_run("lumen_worker", worker_main, NULL, 1024 * 1024);
}
