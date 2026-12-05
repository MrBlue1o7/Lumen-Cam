/*
 * Cloud enhancement. Order of attempts:
 *   1. the user's own LAN Enhance server (optional, see server/app.py)
 *   2. free public Gradio "Spaces" (Real-ESRGAN) - no account or key needed
 * Spaces are community-run and can sleep, change or disappear, so extra ones can be
 * listed in ux0:data/LumenCam/providers.txt as:  name|https://host.hf.space|endpoint_x2|endpoint_x4
 * UNVERIFIED on hardware: the Gradio call sequence was written from Gradio's documented
 * HTTP API and the Space's published endpoint list; check log.txt if enhancement fails.
 */
#include "common.h"
#include <curl/curl.h>
#include <jansson.h>
#include <psp2/net/netctl.h>
#include <psp2/kernel/processmgr.h>

typedef struct { uint8_t *p; size_t n, cap, max; } Buf;

static size_t buf_write(void *d, size_t s, size_t n, void *u) {
    Buf *b = (Buf *)u;
    size_t k = s * n;
    if (b->n + k > b->max) return 0;                 /* abort oversized transfers */
    if (b->n + k + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 4096;
        while (nc < b->n + k + 1) nc *= 2;
        uint8_t *np = (uint8_t *)realloc(b->p, nc);
        if (!np) return 0;
        b->p = np; b->cap = nc;
    }
    memcpy(b->p + b->n, d, k);
    b->n += k;
    b->p[b->n] = 0;
    return k;
}
static void buf_free(Buf *b) { free(b->p); b->p = NULL; b->n = b->cap = 0; }

bool net_online(void) {
    int st = 0;
    if (sceNetCtlInetGetState(&st) < 0) return false;
    return st == SCE_NETCTL_STATE_CONNECTED;
}

/* One HTTP exchange. Returns the HTTP status, or -1 on a transport error (text in err). */
static long http(const char *url, const char *post, size_t plen, const char *upload_path,
                 struct curl_slist *hdr, Buf *out, int timeout_s, char *err, size_t en) {
    char eb[CURL_ERROR_SIZE] = {0};
    CURL *c = curl_easy_init();
    if (!c) { snprintf(err, en, "curl init failed"); return -1; }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, buf_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, (long)timeout_s);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 4L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CAINFO, CERT_PATH);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "LumenCam/" APP_VERSION " (PS Vita)");
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, eb);
    if (hdr) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    curl_mime *mime = NULL;   /* multipart upload, built on this same handle */
    if (upload_path) {
        mime = curl_mime_init(c);
        curl_mimepart *part = curl_mime_addpart(mime);
        curl_mime_name(part, "files");
        curl_mime_filedata(part, upload_path);
        curl_mime_filename(part, "photo.jpg");
        curl_mime_type(part, "image/jpeg");
        curl_easy_setopt(c, CURLOPT_MIMEPOST, mime);
    } else if (post) {
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, post);
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)plen);
    }
    CURLcode rc = curl_easy_perform(c);
    long code = -1;
    if (rc == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    else {
        snprintf(err, en, "network error 0x%X: %s", (unsigned)rc, eb[0] ? eb : curl_easy_strerror(rc));
        log_msg("curl %s -> %s", url, err);
    }
    if (mime) curl_mime_free(mime);
    curl_easy_cleanup(c);
    return code;
}

static uint8_t *read_file(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 5 * 1024 * 1024) { fclose(f); return NULL; }
    uint8_t *b = (uint8_t *)malloc((size_t)sz);
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
    fclose(f);
    if (b) *n = (size_t)sz;
    return b;
}

static bool write_file(const char *path, const uint8_t *d, size_t n) {
    char tmp[260];
    snprintf(tmp, sizeof tmp, "%s.part", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(d, 1, n, f) == n;
    fclose(f);
    if (!ok) { remove(tmp); return false; }
    remove(path);
    return rename(tmp, path) == 0;
}

/* ---- own LAN server ------------------------------------------------ */
static bool lan_enhance(const char *in, const char *out, int scale, char *err, size_t en) {
    size_t blen = 0;
    uint8_t *body = read_file(in, &blen);
    if (!body) { snprintf(err, en, "cannot read photo"); return false; }
    char url[300], tok[160];
    snprintf(tok, sizeof tok, "X-Enhance-Token: %s", g_cfg.lan_token);
    struct curl_slist *h = curl_slist_append(NULL, tok);
    h = curl_slist_append(h, "Content-Type: image/jpeg");
    snprintf(url, sizeof url, "%s/v1/jobs?provider=local-ncnn&scale=%d", g_cfg.lan_url, scale);
    Buf r = {0, 0, 0, 65536};
    long code = http(url, (const char *)body, blen, NULL, h, &r, 60, err, en);
    free(body);
    bool ok = false;
    char id[80] = {0};
    if (code == 200 || code == 202) {
        json_t *j = json_loads((const char *)r.p, 0, NULL);
        const char *s = j ? json_string_value(json_object_get(j, "job_id")) : NULL;
        if (s) { snprintf(id, sizeof id, "%s", s); ok = true; }
        json_decref(j);
    } else if (code > 0) snprintf(err, en, "LAN server HTTP %ld", code);
    buf_free(&r);
    if (!ok) { curl_slist_free_all(h); return false; }

    ok = false;
    for (int i = 0; i < 120 && !ok; i++) {            /* up to ~4 minutes */
        sleep_ms(2000);
        snprintf(url, sizeof url, "%s/v1/jobs/%s", g_cfg.lan_url, id);
        Buf s = {0, 0, 0, 65536};
        struct curl_slist *h2 = curl_slist_append(NULL, tok);
        code = http(url, NULL, 0, NULL, h2, &s, 20, err, en);
        curl_slist_free_all(h2);
        if (code == 200) {
            json_t *j = json_loads((const char *)s.p, 0, NULL);
            const char *st = j ? json_string_value(json_object_get(j, "status")) : "";
            if (st && !strcmp(st, "done")) ok = true;
            else if (st && !strcmp(st, "failed")) {
                const char *e = json_string_value(json_object_get(j, "error"));
                snprintf(err, en, "LAN server failed: %.100s", e ? e : "?");
                json_decref(j); buf_free(&s); curl_slist_free_all(h);
                return false;
            }
            json_decref(j);
        }
        buf_free(&s);
    }
    if (!ok) { snprintf(err, en, "LAN server timed out"); curl_slist_free_all(h); return false; }
    snprintf(url, sizeof url, "%s/v1/jobs/%s/result", g_cfg.lan_url, id);
    Buf res = {0, 0, 0, 40u * 1024 * 1024};
    struct curl_slist *h3 = curl_slist_append(NULL, tok);
    code = http(url, NULL, 0, NULL, h3, &res, 120, err, en);
    curl_slist_free_all(h3); curl_slist_free_all(h);
    ok = code == 200 && res.n > 1000 && write_file(out, res.p, res.n);
    if (!ok && code > 0) snprintf(err, en, "LAN result HTTP %ld", code);
    buf_free(&res);
    return ok;
}

/* ---- free Gradio Spaces ------------------------------------------- */
typedef struct { char name[32], host[112], ep[2][48]; } Prov;
static Prov provs[8];
static int nprov = -1;

static void load_providers(void) {
    nprov = 0;
    FILE *f = fopen(PROV_PATH, "r");
    char line[400];
    while (f && nprov < 7 && fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        line[strcspn(line, "\r\n")] = 0;
        char *a = strtok(line, "|"), *b = strtok(NULL, "|"), *c = strtok(NULL, "|"), *d = strtok(NULL, "|");
        if (!a || !b || !c || !d || strncmp(b, "https://", 8)) continue;
        Prov *p = &provs[nprov++];
        snprintf(p->name, sizeof p->name, "%s", a);
        snprintf(p->host, sizeof p->host, "%s", b);
        snprintf(p->ep[0], sizeof p->ep[0], "%s", c);
        snprintf(p->ep[1], sizeof p->ep[1], "%s", d);
    }
    if (f) fclose(f);
    Prov *p = &provs[nprov++];       /* built-in default, checked 2026: public, no key */
    snprintf(p->name, sizeof p->name, "Real-ESRGAN (HF Space)");
    snprintf(p->host, sizeof p->host, "https://hockman-real-esrgan-upscaler.hf.space");
    snprintf(p->ep[0], sizeof p->ep[0], "process_and_get_output");
    snprintf(p->ep[1], sizeof p->ep[1], "process_and_get_output_1");
}

static bool space_awake(const Prov *p, char *err, size_t en) {
    char url[200];
    snprintf(url, sizeof url, "%s/gradio_api/info", p->host);
    for (int i = 0; i < 7; i++) {                     /* a sleeping Space needs up to ~1 minute */
        Buf b = {0, 0, 0, 1 << 20};
        long code = http(url, NULL, 0, NULL, NULL, &b, 25, err, en);
        bool ok = code == 200 && b.p && strstr((const char *)b.p, "named_endpoints");
        buf_free(&b);
        if (ok) return true;
        if (code == 404) { snprintf(err, en, "%s has no Gradio API", p->name); return false; }
        worker_set_stage("Waking the free AI server...");
        sleep_ms(9000);
    }
    snprintf(err, en, "%s is not responding", p->name);
    return false;
}

static bool space_enhance(const Prov *p, const char *in, const char *out, int scale, char *err, size_t en) {
    char url[300];
    if (!space_awake(p, err, en)) return false;

    worker_set_stage("Uploading photo...");
    snprintf(url, sizeof url, "%s/gradio_api/upload", p->host);
    Buf up = {0, 0, 0, 1 << 20};
    long code = http(url, NULL, 0, in, NULL, &up, 90, err, en);
    char path[400] = {0};
    if (code == 200) {
        json_t *j = json_loads((const char *)up.p, 0, NULL);
        const char *s = j ? json_string_value(json_array_get(j, 0)) : NULL;
        if (s) snprintf(path, sizeof path, "%s", s);
        json_decref(j);
    }
    buf_free(&up);
    if (!path[0]) { if (code > 0) snprintf(err, en, "upload rejected (HTTP %ld)", code); return false; }

    worker_set_stage("AI is enhancing...");
    json_t *req = json_pack("{s:[{s:s,s:{s:s}}]}", "data", "path", path, "meta", "_type", "gradio.FileData");
    char *body = json_dumps(req, JSON_COMPACT);
    json_decref(req);
    if (!body) return false;
    struct curl_slist *h = curl_slist_append(NULL, "Content-Type: application/json");
    snprintf(url, sizeof url, "%s/gradio_api/call/%s", p->host, p->ep[scale == 4 ? 1 : 0]);
    Buf ev = {0, 0, 0, 65536};
    code = http(url, body, strlen(body), NULL, h, &ev, 60, err, en);
    curl_slist_free_all(h);
    free(body);
    char eid[96] = {0};
    if (code == 200) {
        json_t *j = json_loads((const char *)ev.p, 0, NULL);
        const char *s = j ? json_string_value(json_object_get(j, "event_id")) : NULL;
        if (s) snprintf(eid, sizeof eid, "%s", s);
        json_decref(j);
    }
    buf_free(&ev);
    if (!eid[0]) { if (code > 0) snprintf(err, en, "AI job rejected (HTTP %ld)", code); return false; }

    /* The result arrives as a server-sent-event stream that ends after "event: complete". */
    snprintf(url, sizeof url, "%s/gradio_api/call/%s/%s", p->host, p->ep[scale == 4 ? 1 : 0], eid);
    Buf sse = {0, 0, 0, 1 << 20};
    code = http(url, NULL, 0, NULL, NULL, &sse, 240, err, en);
    char furl[500] = {0};
    if (code == 200 && sse.p) {
        const char *ok = strstr((const char *)sse.p, "event: complete");
        const char *d = ok ? strstr(ok, "data: ") : NULL;
        if (d) {
            json_t *j = json_loads(d + 6, JSON_DISABLE_EOF_CHECK, NULL);
            json_t *o = j ? json_array_get(j, 0) : NULL;
            const char *u = o && json_is_object(o) ? json_string_value(json_object_get(o, "url")) : NULL;
            const char *pa = o && json_is_object(o) ? json_string_value(json_object_get(o, "path")) : NULL;
            if (u) snprintf(furl, sizeof furl, "%s", u);
            else if (pa) snprintf(furl, sizeof furl, "%s/gradio_api/file=%s", p->host, pa);
            else {
                const char *msg = j ? json_string_value(json_array_get(j, 1)) : NULL;
                snprintf(err, en, "AI returned no image: %.90s", msg ? msg : "?");
            }
            json_decref(j);
        } else snprintf(err, en, "AI job failed on the server");
    } else if (code > 0) snprintf(err, en, "AI result HTTP %ld", code);
    buf_free(&sse);
    if (!furl[0]) return false;

    worker_set_stage("Downloading result...");
    Buf img = {0, 0, 0, 24u * 1024 * 1024};
    code = http(furl, NULL, 0, NULL, NULL, &img, 120, err, en);
    bool ok = false;
    if (code == 200 && img.n > 1000) {
        Image im;
        if (image_decode_mem(img.p, img.n, &im)) {
            ok = jpeg_save(out, &im, g_cfg.quality);
            img_free(&im);
            if (!ok) snprintf(err, en, "could not save result");
        } else snprintf(err, en, "result was not a JPEG/PNG/WebP image");
    } else if (code > 0) snprintf(err, en, "download HTTP %ld", code);
    buf_free(&img);
    return ok;
}

bool cloud_enhance(const char *in, const char *out, int scale, char *provider, size_t pn, char *err, size_t en) {
    err[0] = 0;
    if (!net_online()) { snprintf(err, en, "offline"); return false; }
    if (nprov < 0) load_providers();
    if (g_cfg.use_lan && g_cfg.lan_url[0]) {
        worker_set_stage("Sending to your PC...");
        if (lan_enhance(in, out, scale, err, en)) { snprintf(provider, pn, "LAN server"); return true; }
        log_msg("LAN server failed: %s", err);
    }
    if (!g_cfg.cloud) { if (!err[0]) snprintf(err, en, "cloud disabled"); return false; }
    for (int i = 0; i < nprov; i++) {
        err[0] = 0;
        if (space_enhance(&provs[i], in, out, scale, err, en)) {
            snprintf(provider, pn, "%s", provs[i].name);
            return true;
        }
        log_msg("provider %s failed: %s", provs[i].name, err);
    }
    return false;
}
