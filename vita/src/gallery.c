/*
 * Lumen Cam gallery: photo grid, single view, and the Before/After compare view.
 * Every photo is <base>.jpg (never modified) with optional <base>_LX.jpg (on-device
 * Lumen engine, 2x) and <base>_AI.jpg (free cloud AI). Compare view: Before is always the
 * untouched original; After is cycled with L/R between the enhanced versions.
 */
#include "common.h"
#include <psp2/ctrl.h>
#include <psp2/io/dirent.h>

#define MAX_ENT 400
#define COLS 4
#define CELL_W 225
#define CELL_H 150
#define GRID_X 30
#define GRID_Y 56
#define VIS_ROWS 3

typedef struct {
    char base[64];
    bool lx, ai, pano, thumb_fail;
    vita2d_texture *thumb;
} Entry;

static Entry *ents;
static int nent, sel, top_row, del_pending = -1;
enum { M_GRID, M_VIEW };
static int mode = M_GRID;

static struct {
    int idx;
    char base[64];
    int nver, cur;
    char vpath[2][200];
    char vlabel[2][72];
    vita2d_texture *before, *after, *full;
    int bw, bh, aw, ah;
    bool full_tried;
    float zoom, panx, pany;
    int flip;                 /* 0 slider, 1 After only, 2 Before only */
} V;
static float divx = SCREEN_W / 2.f;   /* remembered between photos */
static bool nearest;

/* ---- folder scan ---------------------------------------------------- */
static int cmp_ent(const void *a, const void *b) {
    const char *x = ((const Entry *)a)->base, *y = ((const Entry *)b)->base;
    const char *sx = strchr(x, '_'), *sy = strchr(y, '_');
    int c = strcmp(sy ? sy : y, sx ? sx : x);   /* newest timestamp first */
    return c ? c : strcmp(y, x);
}

static void free_thumbs(void) {
    for (int i = 0; i < nent; i++) { tex_free(ents[i].thumb); ents[i].thumb = NULL; }
}

static void scan(void) {
    if (!ents) ents = (Entry *)calloc(MAX_ENT, sizeof(Entry));
    if (!ents) return;
    free_thumbs();
    nent = 0;
    for (int pass = 0; pass < 2; pass++) {
        SceUID d = sceIoDopen(PIC_DIR);
        if (d < 0) return;
        SceIoDirent e;
        for (;;) {
            memset(&e, 0, sizeof e);
            if (sceIoDread(d, &e) <= 0) break;
            size_t l = strlen(e.d_name);
            if (l < 5 || strcmp(e.d_name + l - 4, ".jpg") || l - 4 >= sizeof ents[0].base) continue;
            char base[64];
            memcpy(base, e.d_name, l - 4);
            base[l - 4] = 0;
            size_t bl = strlen(base);
            bool lx = bl > 3 && !strcmp(base + bl - 3, "_LX");
            bool ai = bl > 3 && !strcmp(base + bl - 3, "_AI");
            if (pass == 0 && !lx && !ai && nent < MAX_ENT) {
                Entry *en = &ents[nent++];
                memset(en, 0, sizeof *en);
                snprintf(en->base, sizeof en->base, "%s", base);
                en->pano = !strncmp(base, "PANO_", 5);
            } else if (pass == 1 && (lx || ai)) {
                base[bl - 3] = 0;
                for (int i = 0; i < nent; i++)
                    if (!strcmp(ents[i].base, base)) { if (lx) ents[i].lx = true; else ents[i].ai = true; break; }
            }
        }
        sceIoDclose(d);
        if (pass == 0) qsort(ents, (size_t)nent, sizeof ents[0], cmp_ent);
    }
    sel = clampi(sel, 0, nent ? nent - 1 : 0);
}

static int find_base(const char *base) {
    for (int i = 0; i < nent; i++) if (!strcmp(ents[i].base, base)) return i;
    return -1;
}

/* ---- textures -------------------------------------------------------- */
static vita2d_texture *load_tex(const char *path, int maxd, int *ow, int *oh) {
    Image im;
    int w = 0, h = 0;
    if (!jpeg_load(path, &im, maxd, &w, &h)) return NULL;
    if (ow) *ow = w;
    if (oh) *oh = h;
    vita2d_texture *t = tex_from_image(&im);
    img_free(&im);
    return t;
}

static void apply_filter(void) {
    SceGxmTextureFilter f = nearest ? SCE_GXM_TEXTURE_FILTER_POINT : SCE_GXM_TEXTURE_FILTER_LINEAR;
    if (V.before) vita2d_texture_set_filters(V.before, f, f);
    if (V.after) vita2d_texture_set_filters(V.after, f, f);
    if (V.full) vita2d_texture_set_filters(V.full, f, f);
}

static void free_view(void) {
    tex_free(V.before); tex_free(V.after); tex_free(V.full);
    V.before = V.after = V.full = NULL;
}

static void load_after(void) {
    tex_free(V.after); tex_free(V.full);
    V.after = V.full = NULL;
    V.full_tried = false;
    V.aw = V.bw; V.ah = V.bh;
    if (V.nver == 0) return;
    V.after = load_tex(V.vpath[V.cur], 2048, &V.aw, &V.ah);
    if (!V.after) { ui_toast("Could not open the enhanced image"); V.aw = V.bw; V.ah = V.bh; }
    apply_filter();
}

static void collect_versions(const Entry *en) {
    V.nver = 0;
    if (en->lx) {
        snprintf(V.vpath[V.nver], sizeof V.vpath[0], "%s/%s_LX.jpg", PIC_DIR, en->base);
        snprintf(V.vlabel[V.nver], sizeof V.vlabel[0], "Lumen engine");
        V.nver++;
    }
    if (en->ai) {
        char prov[48] = "";
        meta_get(en->base, prov, sizeof prov);
        snprintf(V.vpath[V.nver], sizeof V.vpath[0], "%s/%s_AI.jpg", PIC_DIR, en->base);
        snprintf(V.vlabel[V.nver], sizeof V.vlabel[0], "AI: %.40s", prov[0] ? prov : "cloud");
        V.nver++;
    }
}

static void open_view(int idx) {
    free_view();
    char path[200];
    V.idx = idx;
    snprintf(V.base, sizeof V.base, "%s", ents[idx].base);
    snprintf(path, sizeof path, "%s/%s.jpg", PIC_DIR, V.base);
    V.before = load_tex(path, 4096, &V.bw, &V.bh);
    if (!V.before) { ui_toast("Could not open this photo"); mode = M_GRID; return; }
    collect_versions(&ents[idx]);
    V.cur = V.nver ? V.nver - 1 : 0;
    V.zoom = 1; V.panx = V.pany = 0; V.flip = 0;
    apply_filter();
    load_after();
    mode = M_VIEW;
}

void gallery_refresh(void) {
    char keep[64] = "";
    int old_nver = V.nver;
    if (mode == M_VIEW) snprintf(keep, sizeof keep, "%s", V.base);
    scan();
    if (mode != M_VIEW) return;
    int i = find_base(keep);
    if (i < 0) { free_view(); mode = M_GRID; return; }
    V.idx = i;
    collect_versions(&ents[i]);
    if (V.nver > old_nver) {          /* the AI version just arrived */
        V.cur = V.nver - 1;
        load_after();
        ui_toast("%s ready", V.vlabel[V.cur]);
    } else if (V.cur >= V.nver) V.cur = 0;
}

void gallery_open(const char *base, bool compare) {
    scan();
    g_screen = SC_GALLERY;
    mode = M_GRID;
    if (base) {
        int i = find_base(base);
        if (i >= 0) {
            sel = i;
            top_row = clampi(i / COLS - 1, 0, 1000);
            if (compare) open_view(i);
        }
    }
}

bool gallery_in_compare(void) { return mode == M_VIEW; }

/* ---- compare / single view -------------------------------------------- */
static void draw_img(vita2d_texture *t, float x0, float y0, float dw, float dh) {
    if (!t) return;
    vita2d_draw_texture_scale(t, x0, y0, dw / vita2d_texture_get_width(t), dh / vita2d_texture_get_height(t));
}

static float pdist(Pt a, Pt b) { return sqrtf((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y)); }

static void view_frame(const Input *in) {
    static int prev_nt;
    static Pt prev_t, prev_t2;
    static bool prev_back, tri_down, drag_div;
    static float prev_back_x;
    static uint64_t tri_t;
    static int saved_flip;

    float iw = (float)(V.aw > 0 ? V.aw : 640), ih = (float)(V.ah > 0 ? V.ah : 480);
    float s0 = fminf(SCREEN_W / iw, SCREEN_H / ih);
    float zmax = fmaxf(2.f, 1.f / s0);
    bool enhanced = V.nver > 0 && V.after;
    uint64_t now = now_ms();

    if (in->pressed & SCE_CTRL_CIRCLE) { free_view(); mode = M_GRID; return; }
    if (enhanced) {
        if ((in->pressed & SCE_CTRL_RTRIGGER) && V.nver > 1) { V.cur = (V.cur + 1) % V.nver; load_after(); }
        if ((in->pressed & SCE_CTRL_LTRIGGER) && V.nver > 1) { V.cur = (V.cur + V.nver - 1) % V.nver; load_after(); }
        if (in->pressed & SCE_CTRL_TRIANGLE) { tri_t = now; saved_flip = V.flip; V.flip = V.flip == 2 ? 1 : 2; }
        bool tri = in->buttons & SCE_CTRL_TRIANGLE;
        if (tri_down && !tri && now - tri_t >= 300) V.flip = saved_flip;   /* held: it was a peek */
        tri_down = tri;
        if (in->pressed & SCE_CTRL_CROSS) V.flip = 0;
    }
    if (in->pressed & SCE_CTRL_SQUARE) { nearest = !nearest; apply_filter(); ui_toast(nearest ? "Pixels: nearest" : "Pixels: smooth"); }
    if (in->buttons & SCE_CTRL_LEFT) divx -= 5;
    if (in->buttons & SCE_CTRL_RIGHT) divx += 5;
    V.panx -= in->rx * 0.09f;
    V.pany -= in->ry * 0.09f;

    if (in->nback) {                 /* rear pad drags the divider relatively */
        if (prev_back) divx += in->back.x - prev_back_x;
        prev_back = true; prev_back_x = in->back.x;
    } else prev_back = false;

    if (in->nt >= 2) {
        float d = pdist(in->t[0], in->t[1]), pd = pdist(prev_t, prev_t2);
        if (prev_nt >= 2 && pd > 10.f) {
            float nz = clampf(V.zoom * d / pd, 1.f, zmax), r = nz / V.zoom;
            Pt mid = {(in->t[0].x + in->t[1].x) / 2, (in->t[0].y + in->t[1].y) / 2};
            float cx = mid.x - SCREEN_W / 2.f, cy = mid.y - SCREEN_H / 2.f;
            V.panx = cx - (cx - V.panx) * r;
            V.pany = cy - (cy - V.pany) * r;
            V.zoom = nz;
        }
        prev_t = in->t[0]; prev_t2 = in->t[1];
    } else if (in->nt == 1) {
        if (prev_nt != 1) drag_div = V.zoom <= 1.02f || fabsf(in->t[0].x - divx) < 60.f;
        else if (V.flip == 0 && enhanced && drag_div) divx += in->t[0].x - prev_t.x;
        else { V.panx += in->t[0].x - prev_t.x; V.pany += in->t[0].y - prev_t.y; }
        if (prev_nt != 1 && V.zoom <= 1.02f && enhanced) divx = in->t[0].x;
        prev_t = in->t[0];
    }
    prev_nt = in->nt;
    if (in->dtap) { V.zoom = 1; V.panx = V.pany = 0; }

    float dw = iw * s0 * V.zoom, dh = ih * s0 * V.zoom;
    float mx = fmaxf(0, (dw - SCREEN_W) / 2), my = fmaxf(0, (dh - SCREEN_H) / 2);
    V.panx = clampf(V.panx, -mx, mx);
    V.pany = clampf(V.pany, -my, my);
    float x0 = SCREEN_W / 2.f + V.panx - dw / 2, y0 = SCREEN_H / 2.f + V.pany - dh / 2;
    divx = clampf(divx, fmaxf(0, x0), fminf(SCREEN_W, x0 + dw));

    if (enhanced && V.zoom > 1.8f && !V.full && !V.full_tried &&
        V.after && vita2d_texture_get_width(V.after) < (unsigned)V.aw) {
        V.full_tried = true;
        V.full = load_tex(V.vpath[V.cur], 4096, NULL, NULL);
        apply_filter();
    }

    vita2d_draw_rectangle(0, 0, SCREEN_W, SCREEN_H, RGBA8(0, 0, 0, 255));
    vita2d_texture *aft = V.full ? V.full : V.after;
    if (!enhanced || V.flip == 2) {
        draw_img(V.before, x0, y0, dw, dh);
    } else if (V.flip == 1) {
        draw_img(aft, x0, y0, dw, dh);
    } else {
        draw_img(aft, x0, y0, dw, dh);
        vita2d_set_clip_rectangle(0, 0, (int)divx, SCREEN_H);
        vita2d_enable_clipping();
        draw_img(V.before, x0, y0, dw, dh);
        vita2d_disable_clipping();
        vita2d_draw_rectangle(divx - 1, 0, 2, SCREEN_H, C_WHITE);
        vita2d_draw_fill_circle(divx, SCREEN_H / 2.f, 26, RGBA8(255, 255, 255, 230));
        ui_text(divx - 14, SCREEN_H / 2.f - 11, RGBA8(20, 20, 20, 255), 0.9f, "<>");
    }

    /* labels */
    if (!enhanced) {
        char st[96];
        int n = worker_status(st, sizeof st);
        ui_text(14, 10, C_WHITE, 0.8f, "Original  %dx%d", V.bw, V.bh);
        ui_text(14, 36, C_ACCENT, 0.7f, n ? "Enhancing: %s" : "No enhanced version yet", st);
    } else if (V.flip == 0) {
        vita2d_draw_rectangle(8, 8, 190, 30, C_DIM);
        ui_text(16, 12, C_WHITE, 0.8f, "Before  %dx%d", V.bw, V.bh);
        float w = ui_text_w(0.8f, V.vlabel[V.cur]) + 130;
        vita2d_draw_rectangle(SCREEN_W - w - 8, 8, w, 30, C_DIM);
        ui_text(SCREEN_W - w, 12, C_ACCENT, 0.8f, "After: %s  %dx%d", V.vlabel[V.cur], V.aw, V.ah);
    } else {
        vita2d_draw_rectangle(8, 8, 330, 30, C_DIM);
        if (V.flip == 2) ui_text(16, 12, C_WHITE, 0.8f, "BEFORE  %dx%d", V.bw, V.bh);
        else ui_text(16, 12, C_ACCENT, 0.8f, "AFTER: %s", V.vlabel[V.cur]);
    }
    if (V.zoom > 1.01f) ui_text(SCREEN_W - 90, 46, C_WHITE, 0.7f, "%.1fx", V.zoom);
    ui_text(10, 524, RGBA8(255, 255, 255, 190), 0.55f,
            enhanced ? "Drag: slider/pan   Pinch: zoom   L/R: version   Triangle: flip (hold=peek)   Square: pixels   O: back"
                     : "Pinch: zoom   Right stick: pan   O: back");
}

/* ---- grid --------------------------------------------------------------- */
static void delete_entry(int i) {
    char p[220];
    const char *sfx[] = {".jpg", "_LX.jpg", "_AI.jpg"};
    for (int k = 0; k < 3; k++) {
        snprintf(p, sizeof p, "%s/%s%s", PIC_DIR, ents[i].base, sfx[k]);
        remove(p);
    }
    ui_toast("Deleted");
    scan();
    sel = clampi(sel, 0, nent ? nent - 1 : 0);
}

static void grid_frame(const Input *in) {
    static int prev_nt;
    static float prev_y, accum;

    if (in->pressed & SCE_CTRL_CIRCLE) { g_screen = SC_CAMERA; return; }
    if (nent) {
        if (in->pressed & SCE_CTRL_RIGHT) sel = clampi(sel + 1, 0, nent - 1);
        if (in->pressed & SCE_CTRL_LEFT) sel = clampi(sel - 1, 0, nent - 1);
        if (in->pressed & SCE_CTRL_DOWN) sel = clampi(sel + COLS, 0, nent - 1);
        if (in->pressed & SCE_CTRL_UP) sel = clampi(sel - COLS, 0, nent - 1);
        if (in->pressed & SCE_CTRL_RTRIGGER) sel = clampi(sel + COLS * VIS_ROWS, 0, nent - 1);
        if (in->pressed & SCE_CTRL_LTRIGGER) sel = clampi(sel - COLS * VIS_ROWS, 0, nent - 1);
        int r = sel / COLS;
        if (r < top_row) top_row = r;
        if (r >= top_row + VIS_ROWS) top_row = r - VIS_ROWS + 1;
        if (in->pressed & SCE_CTRL_CROSS) { open_view(sel); return; }
        if (in->pressed & SCE_CTRL_SQUARE) {
            if (del_pending == sel) { delete_entry(sel); del_pending = -1; return; }
            del_pending = sel;
            ui_toast("Press Square again to delete this photo");
        } else if (in->pressed & ~SCE_CTRL_SQUARE) del_pending = -1;
    }
    int maxtop = nent ? (nent - 1) / COLS : 0;
    if (in->nt == 1 && prev_nt == 1) {
        accum += prev_y - in->t[0].y;
        if (accum > CELL_H) { top_row++; accum = 0; }
        if (accum < -CELL_H) { top_row--; accum = 0; }
    } else accum = 0;
    prev_nt = in->nt;
    prev_y = in->nt ? in->t[0].y : 0;
    top_row = clampi(top_row, 0, maxtop);

    if (in->tap) {
        if (ui_hit(in->tap_pt, 10, 6, 110, 40)) { g_screen = SC_CAMERA; return; }
        int c = (int)((in->tap_pt.x - GRID_X) / CELL_W), r = (int)((in->tap_pt.y - GRID_Y) / CELL_H);
        int i = (top_row + r) * COLS + c;
        if (in->tap_pt.y >= GRID_Y && c >= 0 && c < COLS && r >= 0 && r < VIS_ROWS && i < nent) {
            sel = i; open_view(i); return;
        }
    }

    int first = top_row * COLS, last = (top_row + VIS_ROWS) * COLS;
    for (int i = 0; i < nent; i++)
        if ((i < first - COLS || i >= last + COLS) && ents[i].thumb) {
            tex_free(ents[i].thumb); ents[i].thumb = NULL; ents[i].thumb_fail = false;
        }
    for (int i = first; i < last && i < nent; i++) {      /* one decode per frame */
        if (ents[i].thumb || ents[i].thumb_fail) continue;
        char p[200];
        snprintf(p, sizeof p, "%s/%s.jpg", PIC_DIR, ents[i].base);
        ents[i].thumb = tex_from_jpeg(p, 320);
        if (!ents[i].thumb) ents[i].thumb_fail = true;
        break;
    }

    vita2d_draw_rectangle(0, 0, SCREEN_W, SCREEN_H, RGBA8(14, 18, 28, 255));
    ui_button(10, 6, 110, 40, "< Camera", false);
    ui_text(150, 12, C_WHITE, 1.0f, "Gallery");
    ui_text(SCREEN_W - 170, 16, C_GREY, 0.7f, "%d photo%s", nent, nent == 1 ? "" : "s");
    if (!nent) ui_text(300, 250, C_GREY, 0.9f, "No photos yet - take one!");
    for (int i = first; i < last && i < nent; i++) {
        int c = i % COLS, r = i / COLS - top_row;
        float x = GRID_X + c * CELL_W, y = GRID_Y + r * CELL_H;
        if (i == sel) vita2d_draw_rectangle(x + 2, y + 2, CELL_W - 4, CELL_H - 4, RGBA8(255, 196, 64, 255));
        vita2d_draw_rectangle(x + 5, y + 5, CELL_W - 10, CELL_H - 10, RGBA8(30, 36, 52, 255));
        vita2d_texture *t = ents[i].thumb;
        if (t) {
            float tw = (float)vita2d_texture_get_width(t), th = (float)vita2d_texture_get_height(t);
            float s = fminf((CELL_W - 14) / tw, (CELL_H - 14) / th);
            vita2d_draw_texture_scale(t, x + (CELL_W - tw * s) / 2, y + (CELL_H - th * s) / 2, s, s);
        }
        float bx = x + CELL_W - 12;
        if (ents[i].ai) { bx -= 30; vita2d_draw_rectangle(bx, y + 9, 28, 18, RGBA8(255, 196, 64, 255)); ui_text(bx + 5, y + 9, RGBA8(20, 20, 20, 255), 0.55f, "AI"); }
        if (ents[i].lx) { bx -= 30; vita2d_draw_rectangle(bx, y + 9, 28, 18, RGBA8(90, 160, 255, 255)); ui_text(bx + 4, y + 9, RGBA8(10, 10, 10, 255), 0.55f, "LX"); }
        if (ents[i].pano) { vita2d_draw_rectangle(x + 9, y + 9, 46, 18, RGBA8(120, 220, 140, 255)); ui_text(x + 12, y + 9, RGBA8(10, 10, 10, 255), 0.55f, "PANO"); }
    }
    ui_text(14, 516, C_GREY, 0.6f, "X/tap: open   Square x2: delete   L/R: page   O: camera        AI = cloud upscale   LX = Lumen engine");
}

void gallery_frame(const Input *in) {
    if (mode == M_VIEW) view_frame(in); else grid_frame(in);
}
