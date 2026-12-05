/* Conservative, deterministic photo restoration. The offline engine is not AI. */
#include "common.h"

static int luma(const uint8_t *p) { return (77*p[0] + 150*p[1] + 29*p[2]) >> 8; }
static int percentile(const unsigned *hist, unsigned rank) {
    unsigned n = 0;
    for (int i = 0; i < 256; ++i) if ((n += hist[i]) >= rank) return i;
    return 255;
}

void enhance_image(Image *im, int strength) {
    if (!im->px) return;
    Image src = img_copy(im);
    if (!src.px) return;
    unsigned hist[256] = {0}, n = 0, neutrals = 0;
    float sums[3] = {0};
    for (int y = 0; y < im->h; y += 3) for (int x = 0; x < im->w; x += 3) {
        const uint8_t *p = src.px + ((size_t)y * im->w + x) * 3;
        int l = luma(p);
        ++hist[l]; ++n;
        if (l > 40 && l < 220 && abs(p[0]-p[1]) < 38 && abs(p[1]-p[2]) < 38) {
            for (int c = 0; c < 3; ++c) sums[c] += p[c];
            ++neutrals;
        }
    }
    float amount = (float[]){0.55f, 1.f, 1.35f}[clampi(strength,0,2)];
    float gain[3] = {1,1,1};
    if (neutrals > n/8) {
        float gray = (sums[0] + sums[1] + sums[2])/3.f;
        for (int c = 0; c < 3; ++c) gain[c] = clampf(gray/(sums[c]+1.f),0.92f,1.09f);
    }
    int mid = percentile(hist,(n+1)/2), hi = percentile(hist,(n*96+99)/100);
    float shadow = amount * clampf((125.f-mid)/100.f, 0, 0.85f);
    float glare = amount * clampf((mid-145.f)/115.f, 0, 0.45f) * (hi > 232 ? 1.f : 0.4f);
    int curve[256];
    for (int i = 0; i < 256; ++i) {
        float t = i/255.f;
        /* Lift lower midtones, not the black point. Roll off bright midtones;
           truly clipped pixels contain no detail to recover. */
        curve[i] = clamp8((int)(255.f*(t + shadow*t*(1-t)*(1-t) - glare*t*t*(1-t)) + 0.5f));
    }
    int w = im->w, h = im->h;
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        int i = (y*w+x)*3;
        const uint8_t *p = src.px+i;
        int yp = luma(p), sum[3] = {4*p[0],4*p[1],4*p[2]}, weight = 4;
        int lim = (int)(amount*(yp < 90 ? 23 : 13));
        int nbr[] = {x ? i-3 : i, x < w-1 ? i+3 : i, y ? i-w*3 : i, y < h-1 ? i+w*3 : i};
        int mean = 0;
        for (int k = 0; k < 4; ++k) {
            const uint8_t *q = src.px+nbr[k];
            int yq = luma(q);
            mean += yq;
            if (abs(yq-yp) <= lim) {
                for (int c = 0; c < 3; ++c) sum[c] += q[c];
                ++weight;
            }
        }
        int d = curve[yp]-yp;
        int detail = yp - (mean+2)/4;
        if (yp > 45 && abs(detail) > 9) d += clampi((int)(detail*amount*.23f),-9,9);
        for (int c = 0; c < 3; ++c) im->px[i+c] = clamp8((int)(gain[c]*(sum[c]/(float)weight) + d + 0.5f));
    }
    img_free(&src);
}
