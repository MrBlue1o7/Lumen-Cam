/* Lumen Cam - image buffers, JPEG/PNG/WebP I/O, Lanczos resize, textures. */
#include "common.h"
#include <setjmp.h>
#include <jpeglib.h>
#include <png.h>
#include <webp/decode.h>

Image img_new(int w, int h) {
    Image im = {0, 0, NULL};
    if (w <= 0 || h <= 0) return im;
    im.px = (uint8_t *)malloc((size_t)w * h * 3);
    if (im.px) { im.w = w; im.h = h; }
    return im;
}

void img_free(Image *im) {
    if (im && im->px) free(im->px);
    if (im) { im->px = NULL; im->w = im->h = 0; }
}

Image img_copy(const Image *s) {
    Image d = img_new(s->w, s->h);
    if (d.px) memcpy(d.px, s->px, (size_t)s->w * s->h * 3);
    return d;
}

Image img_crop(const Image *s, int x, int y, int w, int h) {
    x = clampi(x, 0, s->w - 1);
    y = clampi(y, 0, s->h - 1);
    if (x + w > s->w) w = s->w - x;
    if (y + h > s->h) h = s->h - y;
    Image d = img_new(w, h);
    if (!d.px) return d;
    for (int r = 0; r < h; r++)
        memcpy(d.px + (size_t)r * w * 3, s->px + ((size_t)(y + r) * s->w + x) * 3, (size_t)w * 3);
    return d;
}

/* ---- Lanczos-3 ------------------------------------------------------ */
static float lz(float x) {
    if (x < 0) x = -x;
    if (x < 1e-6f) return 1.f;
    if (x >= 3.f) return 0.f;
    float px = 3.14159265f * x;
    return 3.f * sinf(px) * sinf(px / 3.f) / (px * px);
}

typedef struct { int maxn; int *idx; float *w; } Taps;

static bool taps_make(Taps *t, int src, int dst) {
    float scale = (float)src / (float)dst;
    float fs = scale > 1.f ? scale : 1.f;
    float support = 3.f * fs;
    t->maxn = (int)(2.f * support) + 3;
    t->idx = (int *)malloc(sizeof(int) * t->maxn * dst);
    t->w = (float *)malloc(sizeof(float) * t->maxn * dst);
    if (!t->idx || !t->w) { free(t->idx); free(t->w); return false; }
    for (int i = 0; i < dst; i++) {
        float c = (i + 0.5f) * scale;
        int l = (int)floorf(c - support);
        float sum = 0;
        for (int k = 0; k < t->maxn; k++) {
            int j = l + k;
            float wv = lz(((j + 0.5f) - c) / fs);
            t->idx[i * t->maxn + k] = clampi(j, 0, src - 1);
            t->w[i * t->maxn + k] = wv;
            sum += wv;
        }
        if (sum < 1e-6f) sum = 1.f;
        for (int k = 0; k < t->maxn; k++) t->w[i * t->maxn + k] /= sum;
    }
    return true;
}

Image img_resize(const Image *s, int nw, int nh) {
    Image out = {0, 0, NULL};
    if (!s->px || nw < 1 || nh < 1) return out;
    Taps tx, ty;
    if (!taps_make(&tx, s->w, nw)) return out;
    if (!taps_make(&ty, s->h, nh)) { free(tx.idx); free(tx.w); return out; }
    float *tmp = (float *)malloc(sizeof(float) * (size_t)nw * s->h * 3);
    float *acc = (float *)malloc(sizeof(float) * (size_t)nw * 3);
    out = img_new(nw, nh);
    if (!tmp || !acc || !out.px) {
        free(tmp); free(acc); img_free(&out);
        free(tx.idx); free(tx.w); free(ty.idx); free(ty.w);
        return out;
    }
    for (int y = 0; y < s->h; y++) {
        const uint8_t *row = s->px + (size_t)y * s->w * 3;
        float *d = tmp + (size_t)y * nw * 3;
        for (int i = 0; i < nw; i++) {
            const int *ix = tx.idx + i * tx.maxn;
            const float *wt = tx.w + i * tx.maxn;
            float r = 0, g = 0, b = 0;
            for (int k = 0; k < tx.maxn; k++) {
                const uint8_t *p = row + ix[k] * 3;
                r += wt[k] * p[0]; g += wt[k] * p[1]; b += wt[k] * p[2];
            }
            d[i * 3] = r; d[i * 3 + 1] = g; d[i * 3 + 2] = b;
        }
    }
    for (int j = 0; j < nh; j++) {
        const int *ix = ty.idx + j * ty.maxn;
        const float *wt = ty.w + j * ty.maxn;
        memset(acc, 0, sizeof(float) * (size_t)nw * 3);
        for (int k = 0; k < ty.maxn; k++) {
            const float *row = tmp + (size_t)ix[k] * nw * 3;
            float wk = wt[k];
            for (int x = 0; x < nw * 3; x++) acc[x] += wk * row[x];
        }
        uint8_t *d = out.px + (size_t)j * nw * 3;
        for (int x = 0; x < nw * 3; x++) d[x] = clamp8((int)(acc[x] + 0.5f));
    }
    free(tmp); free(acc);
    free(tx.idx); free(tx.w); free(ty.idx); free(ty.w);
    return out;
}

/* ---- JPEG ---------------------------------------------------------- */
struct jerr { struct jpeg_error_mgr pub; jmp_buf jb; };
static void jerr_exit(j_common_ptr c) { longjmp(((struct jerr *)c->err)->jb, 1); }

bool jpeg_save(const char *path, const Image *im, int quality) {
    if (!im->px) return false;
    char tmp[260];
    snprintf(tmp, sizeof tmp, "%s.part", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { log_msg("jpeg_save: cannot open %s", tmp); return false; }
    struct jpeg_compress_struct c;
    struct jerr err;
    c.err = jpeg_std_error(&err.pub);
    err.pub.error_exit = jerr_exit;
    if (setjmp(err.jb)) {
        jpeg_destroy_compress(&c);
        fclose(f);
        remove(tmp);
        log_msg("jpeg_save: libjpeg error for %s", path);
        return false;
    }
    jpeg_create_compress(&c);
    jpeg_stdio_dest(&c, f);
    c.image_width = im->w;
    c.image_height = im->h;
    c.input_components = 3;
    c.in_color_space = JCS_RGB;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, quality, TRUE);
    jpeg_start_compress(&c, TRUE);
    while (c.next_scanline < c.image_height) {
        JSAMPROW row = im->px + (size_t)c.next_scanline * im->w * 3;
        jpeg_write_scanlines(&c, &row, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    fclose(f);
    remove(path);   /* callers only overwrite derived files, never originals */
    if (rename(tmp, path) != 0) { log_msg("jpeg_save: rename failed for %s", path); return false; }
    return true;
}

bool jpeg_load(const char *path, Image *out, int max_dim, int *orig_w, int *orig_h) {
    out->px = NULL; out->w = out->h = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    struct jpeg_decompress_struct c;
    struct jerr err;
    uint8_t *volatile buf = NULL;
    c.err = jpeg_std_error(&err.pub);
    err.pub.error_exit = jerr_exit;
    if (setjmp(err.jb)) {
        jpeg_destroy_decompress(&c);
        fclose(f);
        free(buf);
        return false;
    }
    jpeg_create_decompress(&c);
    jpeg_stdio_src(&c, f);
    jpeg_read_header(&c, TRUE);
    if (orig_w) *orig_w = (int)c.image_width;
    if (orig_h) *orig_h = (int)c.image_height;
    int denom = 1;
    while (max_dim > 0 && denom < 8 &&
           ((int)c.image_width / denom > max_dim || (int)c.image_height / denom > max_dim))
        denom *= 2;
    c.scale_num = 1;
    c.scale_denom = denom;
    c.out_color_space = JCS_RGB;
    jpeg_start_decompress(&c);
    int w = (int)c.output_width, h = (int)c.output_height;
    buf = (uint8_t *)malloc((size_t)w * h * 3);
    if (!buf) { jpeg_destroy_decompress(&c); fclose(f); return false; }
    while (c.output_scanline < c.output_height) {
        JSAMPROW row = buf + (size_t)c.output_scanline * w * 3;
        jpeg_read_scanlines(&c, &row, 1);
    }
    jpeg_finish_decompress(&c);
    jpeg_destroy_decompress(&c);
    fclose(f);
    out->px = buf; out->w = w; out->h = h;
    return true;
}

static bool decode_jpeg_mem(const uint8_t *data, size_t n, Image *out) {
    struct jpeg_decompress_struct c;
    struct jerr err;
    uint8_t *volatile buf = NULL;
    c.err = jpeg_std_error(&err.pub);
    err.pub.error_exit = jerr_exit;
    if (setjmp(err.jb)) { jpeg_destroy_decompress(&c); free(buf); return false; }
    jpeg_create_decompress(&c);
    jpeg_mem_src(&c, data, n);
    jpeg_read_header(&c, TRUE);
    c.out_color_space = JCS_RGB;
    jpeg_start_decompress(&c);
    int w = (int)c.output_width, h = (int)c.output_height;
    buf = (uint8_t *)malloc((size_t)w * h * 3);
    if (!buf) { jpeg_destroy_decompress(&c); return false; }
    while (c.output_scanline < c.output_height) {
        JSAMPROW row = buf + (size_t)c.output_scanline * w * 3;
        jpeg_read_scanlines(&c, &row, 1);
    }
    jpeg_finish_decompress(&c);
    jpeg_destroy_decompress(&c);
    out->px = buf; out->w = w; out->h = h;
    return true;
}

static bool decode_png_mem(const uint8_t *data, size_t n, Image *out) {
    png_image pi;
    memset(&pi, 0, sizeof pi);
    pi.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&pi, data, n)) return false;
    pi.format = PNG_FORMAT_RGB;
    Image im = img_new((int)pi.width, (int)pi.height);
    if (!im.px) { png_image_free(&pi); return false; }
    if (!png_image_finish_read(&pi, NULL, im.px, 0, NULL)) {
        png_image_free(&pi);
        img_free(&im);
        return false;
    }
    *out = im;
    return true;
}

static bool decode_webp_mem(const uint8_t *data, size_t n, Image *out) {
    int w = 0, h = 0;
    uint8_t *rgb = WebPDecodeRGB(data, n, &w, &h);
    if (!rgb) return false;
    Image im = img_new(w, h);
    if (!im.px) { WebPFree(rgb); return false; }
    memcpy(im.px, rgb, (size_t)w * h * 3);
    WebPFree(rgb);
    *out = im;
    return true;
}

/* Sniff the format: the Gradio Space may answer with WebP, PNG or JPEG. */
bool image_decode_mem(const uint8_t *buf, size_t n, Image *out) {
    out->px = NULL; out->w = out->h = 0;
    if (n < 12) return false;
    if (buf[0] == 0xFF && buf[1] == 0xD8) return decode_jpeg_mem(buf, n, out);
    if (buf[0] == 0x89 && buf[1] == 'P' && buf[2] == 'N' && buf[3] == 'G') return decode_png_mem(buf, n, out);
    if (!memcmp(buf, "RIFF", 4) && !memcmp(buf + 8, "WEBP", 4)) return decode_webp_mem(buf, n, out);
    return false;
}

/* ---- textures ---------------------------------------------------- */
vita2d_texture *tex_from_image(const Image *im) {
    if (!im->px || im->w > 4096 || im->h > 4096) return NULL;
    vita2d_texture *t = vita2d_create_empty_texture(im->w, im->h);
    if (!t) return NULL;
    uint8_t *base = (uint8_t *)vita2d_texture_get_datap(t);
    unsigned stride = vita2d_texture_get_stride(t);
    for (int y = 0; y < im->h; y++) {
        uint32_t *d = (uint32_t *)(base + (size_t)y * stride);
        const uint8_t *s = im->px + (size_t)y * im->w * 3;
        for (int x = 0; x < im->w; x++, s += 3) d[x] = RGBA8(s[0], s[1], s[2], 255);
    }
    vita2d_texture_set_filters(t, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
    return t;
}

vita2d_texture *tex_from_jpeg(const char *path, int max_dim) {
    Image im;
    if (max_dim > 4096 || max_dim <= 0) max_dim = 4096;
    if (!jpeg_load(path, &im, max_dim, NULL, NULL)) return NULL;
    vita2d_texture *t = tex_from_image(&im);
    img_free(&im);
    return t;
}

/* Textures may still be in use by the GPU, and freeing inside a drawing scene is unsafe,
 * so frees are queued and executed by tex_flush_free() after the frame is swapped. */
static vita2d_texture *dead[64];
static int ndead;

void tex_free(vita2d_texture *t) {
    if (!t) return;
    if (ndead < 64) { dead[ndead++] = t; return; }
    vita2d_wait_rendering_done();
    vita2d_free_texture(t);
}

void tex_flush_free(void) {
    if (!ndead) return;
    vita2d_wait_rendering_done();
    while (ndead) vita2d_free_texture(dead[--ndead]);
}
