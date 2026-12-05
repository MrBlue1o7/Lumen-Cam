/* Multi-frame tools: handheld alignment, night stacking, exposure fusion. */
#include "common.h"
#include <limits.h>

static inline int lum(const uint8_t *p) { return (77 * p[0] + 150 * p[1] + 29 * p[2]) >> 8; }

static void down4(const Image *im, uint8_t *out, int w, int h) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int s = 0;
            for (int j = 0; j < 4; j++)
                for (int i = 0; i < 4; i++) s += lum(im->px + ((size_t)(y * 4 + j) * im->w + x * 4 + i) * 3);
            out[y * w + x] = (uint8_t)(s >> 4);
        }
}

/* ref(x,y) is compared with img(x+sx, y+sy). Margins keep every sample in range. */
static int sad_small(const uint8_t *a, const uint8_t *b, int w, int h, int sx, int sy, int mx, int my) {
    long s = 0; int n = 0;
    for (int y = my; y < h - my; y++)
        for (int x = mx; x < w - mx; x++) { s += abs(a[y * w + x] - b[(y + sy) * w + x + sx]); n++; }
    return n ? (int)(s * 16 / n) : INT_MAX;
}

int align_shift(const Image *ref, const Image *img, int rx, int ry, int *dx, int *dy) {
    *dx = *dy = 0;
    if (!ref->px || !img->px || ref->w != img->w || ref->h != img->h) return -1;
    rx = clampi(rx, 8, 32); ry = clampi(ry, 8, 32);
    const int f = 4, w = ref->w / f, h = ref->h / f;
    uint8_t *a = (uint8_t *)malloc((size_t)w * h * 2);
    if (!a) return -1;
    uint8_t *b = a + (size_t)w * h;
    down4(ref, a, w, h); down4(img, b, w, h);
    int cx = rx / f, cy = ry / f, best = INT_MAX, bx = 0, by = 0;
    for (int sy = -cy; sy <= cy; sy++)
        for (int sx = -cx; sx <= cx; sx++) {
            int e = sad_small(a, b, w, h, sx, sy, cx, cy);
            if (e < best) { best = e; bx = sx; by = sy; }
        }
    free(a);

    /* Refine at full resolution around the coarse answer. */
    int mx = rx + f + 1, my = ry + f + 1;
    long bestsum = LONG_MAX; int bestn = 1, fx = bx * f, fy = by * f;
    for (int sy = by * f - f; sy <= by * f + f; sy++)
        for (int sx = bx * f - f; sx <= bx * f + f; sx++) {
            long s = 0; int n = 0;
            for (int y = my; y < ref->h - my; y += 3)
                for (int x = mx; x < ref->w - mx; x += 3) {
                    s += abs(lum(ref->px + ((size_t)y * ref->w + x) * 3) -
                             lum(img->px + ((size_t)(y + sy) * img->w + x + sx) * 3));
                    n++;
                }
            if (n && s * bestn < bestsum * n) { bestsum = s; bestn = n; fx = sx; fy = sy; }
        }
    *dx = fx; *dy = fy;
    return (int)(bestsum / bestn);
}

Image merge_night(Image *fr, int n) {
    Image out = {0, 0, NULL};
    if (n < 1 || !fr[0].px) return out;
    int w = fr[0].w, h = fr[0].h;
    size_t np = (size_t)w * h;
    uint16_t *acc = (uint16_t *)calloc(np * 3, sizeof(uint16_t));
    uint8_t *cnt = (uint8_t *)calloc(np, 1);
    out = img_new(w, h);
    if (!acc || !cnt || !out.px) { free(acc); free(cnt); img_free(&out); return out; }
    int used = 0;
    for (int i = 0; i < n; i++) {
        int dx = 0, dy = 0;
        if (i > 0) {
            int e = align_shift(&fr[0], &fr[i], 32, 32, &dx, &dy);
            if (e < 0 || e > 28) { log_msg("night: frame %d rejected (diff %d)", i, e); continue; }
        }
        used++;
        for (int y = 0; y < h; y++) {
            int sy = y + dy;
            if (sy < 0 || sy >= h) continue;
            for (int x = 0; x < w; x++) {
                int sx = x + dx;
                if (sx < 0 || sx >= w) continue;
                const uint8_t *p = fr[i].px + ((size_t)sy * w + sx) * 3;
                size_t k = (size_t)y * w + x;
                acc[k * 3] += p[0]; acc[k * 3 + 1] += p[1]; acc[k * 3 + 2] += p[2];
                cnt[k]++;
            }
        }
    }
    log_msg("night: merged %d/%d frames", used, n);
    for (size_t k = 0; k < np; k++) {
        if (!cnt[k]) { memcpy(out.px + k * 3, fr[0].px + k * 3, 3); continue; }
        for (int c = 0; c < 3; c++) out.px[k * 3 + c] = (uint8_t)((acc[k * 3 + c] + cnt[k] / 2) / cnt[k]);
    }
    free(acc); free(cnt);
    return out;
}

static void box_blur(float *a, float *tmp, int w, int h, int r) {
    float inv = 1.f / (2 * r + 1);
    for (int y = 0; y < h; y++) {
        const float *row = a + (size_t)y * w;
        float s = 0;
        for (int k = -r; k <= r; k++) s += row[clampi(k, 0, w - 1)];
        for (int x = 0; x < w; x++) {
            tmp[(size_t)y * w + x] = s * inv;
            s += row[clampi(x + r + 1, 0, w - 1)] - row[clampi(x - r, 0, w - 1)];
        }
    }
    for (int x = 0; x < w; x++) {
        float s = 0;
        for (int k = -r; k <= r; k++) s += tmp[(size_t)clampi(k, 0, h - 1) * w + x];
        for (int y = 0; y < h; y++) {
            a[(size_t)y * w + x] = s * inv;
            s += tmp[(size_t)clampi(y + r + 1, 0, h - 1) * w + x] - tmp[(size_t)clampi(y - r, 0, h - 1) * w + x];
        }
    }
}

/* Exposure fusion without pyramids: well-exposed, detailed pixels get more weight;
 * smoothing the weights hides seams. Frames are aligned to the middle exposure. */
Image merge_hdr(Image *fr, int n) {
    Image out = {0, 0, NULL};
    if (n < 1 || !fr[0].px) return out;
    if (n == 1) return img_copy(&fr[0]);
    int w = fr[0].w, h = fr[0].h, ref = n / 2;
    size_t np = (size_t)w * h;
    float *wt = (float *)malloc(sizeof(float) * np * (size_t)(n + 1));
    int dxs[8] = {0}, dys[8] = {0};
    out = img_new(w, h);
    if (!wt || !out.px || n > 8) { free(wt); img_free(&out); return out; }
    float *tmp = wt + np * n;
    for (int i = 0; i < n; i++) {
        if (i != ref) {
            int e = align_shift(&fr[ref], &fr[i], 32, 32, &dxs[i], &dys[i]);
            if (e < 0) { dxs[i] = dys[i] = 0; }
        }
        float *wi = wt + np * i;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                const uint8_t *P = fr[i].px;
                float l = lum(P + ((size_t)y * w + x) * 3) / 255.f;
                float lap = 4 * l;
                lap -= lum(P + ((size_t)y * w + clampi(x - 1, 0, w - 1)) * 3) / 255.f;
                lap -= lum(P + ((size_t)y * w + clampi(x + 1, 0, w - 1)) * 3) / 255.f;
                lap -= lum(P + ((size_t)clampi(y - 1, 0, h - 1) * w + x) * 3) / 255.f;
                lap -= lum(P + ((size_t)clampi(y + 1, 0, h - 1) * w + x) * 3) / 255.f;
                float well = expf(-(l - 0.5f) * (l - 0.5f) / 0.08f);
                wi[(size_t)y * w + x] = well * (0.1f + 10.f * fabsf(lap)) + 1e-5f;
            }
        box_blur(wi, tmp, w, h, 7);
        box_blur(wi, tmp, w, h, 7);
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float sum = 0, acc[3] = {0, 0, 0};
            for (int i = 0; i < n; i++) {
                int sx = clampi(x + dxs[i], 0, w - 1), sy = clampi(y + dys[i], 0, h - 1);
                float wv = wt[np * i + (size_t)sy * w + sx];
                const uint8_t *p = fr[i].px + ((size_t)sy * w + sx) * 3;
                acc[0] += wv * p[0]; acc[1] += wv * p[1]; acc[2] += wv * p[2];
                sum += wv;
            }
            uint8_t *d = out.px + ((size_t)y * w + x) * 3;
            for (int c = 0; c < 3; c++) d[c] = clamp8((int)(acc[c] / sum + 0.5f));
        }
    free(wt);
    return out;
}
