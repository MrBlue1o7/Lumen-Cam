/* Guided translation-only panorama. Coarse-to-fine matching keeps the search
 * bounded; overlap feathering avoids a hard vertical seam. This is not a
 * cylindrical projector, so nearby objects and large tilts are unsuitable. */
#include "common.h"
#include <limits.h>
#define MAX_W 1920
#define FRAME_H 480
#define PAD 64
#define MAX_DRIFT 40

struct Pano {
    Image canvas, last;
    int end, offset, tilt, top, bottom, frames;
};

static int yval(const uint8_t *p) { return (p[0]*77 + p[1]*150 + p[2]*29) >> 8; }
/* Next frame starts dx columns and dy rows to the right/below the previous. */
static int score(const Image *a, const Image *b, int dx, int dy, int step, int *texture) {
    int err = 0, n = 0, edges = 0;
    for (int y = 48; y < a->h-48; y += step) for (int x = dx+8; x < a->w-8; x += step) {
        const uint8_t *p = a->px + ((size_t)y*a->w+x)*3;
        const uint8_t *q = b->px + ((size_t)(y-dy)*b->w+x-dx)*3;
        int p0 = yval(p), q0 = yval(q);
        int pg = yval(p+12)-p0, qg = yval(q+12)-q0;
        err += abs(pg-qg)*2 + abs(p0-q0);
        edges += abs(pg);
        ++n;
    }
    if (texture) *texture = n ? edges/n : 0;
    return n ? err*16/n : INT_MAX;
}

Pano *pano_new(void) {
    Pano *p = calloc(1,sizeof *p);
    if (!p) return NULL;
    p->canvas = img_new(MAX_W, FRAME_H+PAD*2);
    if (!p->canvas.px) { free(p); return NULL; }
    p->top = PAD; p->bottom = PAD+FRAME_H;
    return p;
}
void pano_free(Pano *p) { if (p) { img_free(&p->canvas); img_free(&p->last); free(p); } }
int pano_width(const Pano *p) { return p ? p->end : 0; }
int pano_full(const Pano *p) { return p && p->end > MAX_W-64; }

int pano_feed(Pano *p, const Image *frame) {
    if (!p || !frame->px || frame->h != FRAME_H || frame->w != 640) return 0;
    int dx = 0, dy = 0;
    if (p->frames) {
        int best = INT_MAX;
        for (int y = -24; y <= 24; y += 6) for (int x = 0; x <= 320; x += 8) {
            int e = score(&p->last,frame,x,y,16,NULL);
            if (e < best) { best = e; dx = x; dy = y; }
        }
        int cx = dx, cy = dy, tex = 0;
        best = INT_MAX;
        for (int y = cy-4; y <= cy+4; y += 2) for (int x = clampi(cx-6,0,320); x <= cx+6 && x <= 320; x += 2) {
            int t, e = score(&p->last,frame,x,y,9,&t);
            if (e < best) { best = e; dx = x; dy = y; tex = t; }
        }
        if (dx < 42 || dx > 280 || abs(p->tilt+dy) > MAX_DRIFT || tex < 4 || best > 16*39)
            return 0;
    }
    int xx = p->offset+dx, yy = PAD+p->tilt+dy;
    int width = clampi(MAX_W-xx,0,frame->w);
    if (width <= p->end-xx) return 0;
    Image next = img_copy(frame);
    if (!next.px) return 0;
    int overlap = p->frames ? p->end-xx : 0;
    for (int y = 0; y < frame->h; ++y) {
        const uint8_t *s = frame->px+(size_t)y*frame->w*3;
        uint8_t *d = p->canvas.px+((size_t)(yy+y)*MAX_W+xx)*3;
        int blend = yy+y >= p->top && yy+y < p->bottom ? overlap : 0;
        for (int x = 0; x < blend; ++x) {
            int a = clampi((x - blend/3)*256/(blend/3+1),0,256);
            for (int c = 0; c < 3; ++c) d[x*3+c] = (d[x*3+c]*(256-a)+s[x*3+c]*a+128)>>8;
        }
        memcpy(d+blend*3,s+blend*3,(size_t)(width-blend)*3);
    }
    p->offset = xx; p->tilt += dy; p->end = xx+width;
    p->top = clampi(yy,p->top,p->bottom);
    if (yy+FRAME_H < p->bottom) p->bottom = yy+FRAME_H;
    ++p->frames;
    img_free(&p->last); p->last = next;
    return 1;
}

Image pano_result(const Pano *p) {
    if (!p || p->frames < 2) return (Image){0};
    return img_crop(&p->canvas,0,p->top,p->end,p->bottom-p->top);
}
