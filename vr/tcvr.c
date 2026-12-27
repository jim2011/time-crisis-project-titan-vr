/* tcvr.c -- draws Time Crisis: Project Titan's 3D scene for a VR headset.
 *
 * The game (gl_vr_scene.inc) hands over each frame's triangles with depth and
 * the PS1 video memory. A worker thread copies them, turns them into 3D points
 * in front of the game's camera and matches them with the previous frame, so
 * the scene can be drawn at any moment in between. tcvr.py owns SteamVR and
 * the controllers and calls tcvr_render once per headset frame.
 *
 * Space: metres, x right, y up, z towards the player. The game's camera sits
 * at the origin looking along -z; the recentred head starts there.
 * Build: vr/build.ps1 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/wglext.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vr_scene.h"
#include "frame_gen.h"
#define API __declspec(dllexport)

/* ---- OpenGL ---- */
#define GLF(X) \
 X(PFNGLCREATESHADERPROC,glCreateShader) X(PFNGLSHADERSOURCEPROC,glShaderSource) X(PFNGLCOMPILESHADERPROC,glCompileShader) \
 X(PFNGLGETSHADERIVPROC,glGetShaderiv) X(PFNGLGETSHADERINFOLOGPROC,glGetShaderInfoLog) X(PFNGLCREATEPROGRAMPROC,glCreateProgram) \
 X(PFNGLATTACHSHADERPROC,glAttachShader) X(PFNGLLINKPROGRAMPROC,glLinkProgram) X(PFNGLGETPROGRAMIVPROC,glGetProgramiv) \
 X(PFNGLGETPROGRAMINFOLOGPROC,glGetProgramInfoLog) X(PFNGLUSEPROGRAMPROC,glUseProgram) X(PFNGLGETUNIFORMLOCATIONPROC,glGetUniformLocation) \
 X(PFNGLUNIFORM1IPROC,glUniform1i) X(PFNGLUNIFORM1FPROC,glUniform1f) X(PFNGLUNIFORM4FPROC,glUniform4f) X(PFNGLUNIFORM3FPROC,glUniform3f) X(PFNGLUNIFORMMATRIX4FVPROC,glUniformMatrix4fv) \
 X(PFNGLGENVERTEXARRAYSPROC,glGenVertexArrays) X(PFNGLBINDVERTEXARRAYPROC,glBindVertexArray) X(PFNGLGENBUFFERSPROC,glGenBuffers) \
 X(PFNGLBINDBUFFERPROC,glBindBuffer) X(PFNGLBUFFERDATAPROC,glBufferData) X(PFNGLENABLEVERTEXATTRIBARRAYPROC,glEnableVertexAttribArray) \
 X(PFNGLVERTEXATTRIBPOINTERPROC,glVertexAttribPointer) X(PFNGLVERTEXATTRIBIPOINTERPROC,glVertexAttribIPointer) \
 X(PFNGLGENFRAMEBUFFERSPROC,glGenFramebuffers) X(PFNGLBINDFRAMEBUFFERPROC,glBindFramebuffer) X(PFNGLDELETEFRAMEBUFFERSPROC,glDeleteFramebuffers) \
 X(PFNGLFRAMEBUFFERTEXTURE2DPROC,glFramebufferTexture2D) X(PFNGLCHECKFRAMEBUFFERSTATUSPROC,glCheckFramebufferStatus) \
 X(PFNGLGENRENDERBUFFERSPROC,glGenRenderbuffers) X(PFNGLBINDRENDERBUFFERPROC,glBindRenderbuffer) X(PFNGLDELETERENDERBUFFERSPROC,glDeleteRenderbuffers) \
 X(PFNGLRENDERBUFFERSTORAGEMULTISAMPLEPROC,glRenderbufferStorageMultisample) X(PFNGLFRAMEBUFFERRENDERBUFFERPROC,glFramebufferRenderbuffer) \
 X(PFNGLBLITFRAMEBUFFERPROC,glBlitFramebuffer) X(PFNGLACTIVETEXTUREPROC,glActiveTexture) X(PFNGLBLENDEQUATIONPROC,glBlendEquation) \
 X(PFNGLGENERATEMIPMAPPROC,glGenerateMipmap)
#define X(t,n) static t p_##n;
GLF(X)
#undef X
static char s_error[4096];
API const char *tcvr_error(void) { return s_error; }
static int fail(const char *what) { if (!s_error[0]) snprintf(s_error, sizeof s_error, "%s", what); return 0; }

/* ---- maths ---- */
typedef struct { float x, y, z; } V3;
static V3 v3(float x, float y, float z) { V3 r = { x, y, z }; return r; }
static V3 add(V3 a, V3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static V3 sub(V3 a, V3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static V3 mul(V3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 cross(V3 a, V3 b) { return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static V3 norm(V3 a) { float l = sqrtf(dot(a, a)); return l > 0 ? mul(a, 1 / l) : a; }
static void mat_mul(float *o, const float *a, const float *b) {   /* column major, o = a b */
    float r[16];
    for (int c = 0; c < 4; c++) for (int i = 0; i < 4; i++) {
        r[4 * c + i] = 0;
        for (int k = 0; k < 4; k++) r[4 * c + i] += a[4 * k + i] * b[4 * c + k];
    }
    memcpy(o, r, sizeof r);
}

/* ---- what Python passes (tcvr.py Params, same order) ---- */
typedef struct {
    float view[2][16];       /* recentred space -> eye, column major */
    float proj[2][16];
    float units_per_m;       /* game units in a metre at 100 % world size */
    float world_scale, view_dist;
    float hud_width, hud_dist;    /* metres */
    float screen_width, screen_dist, screen_y;
    int   filter, smooth;
    int   gun_visible, laser, panel_visible;
    float gun[16];           /* model -> recentred space */
    float recoil, trigger;
    float laser_from[3], laser_to[3];
    int   laser_hit;
    float panel[16];         /* panel (1 unit wide, centred) -> recentred space */
    float fade, wide;              /* 0..1 to black */
} Params;

/* ---- frames ---- */
typedef struct { V3 p; float u, v; uint8_t rgb[4]; int16_t tp[2], cl[2], lim[4]; uint32_t twin; uint32_t flags; float w; } Vtx;
enum { FL_DEPTH = 3, FL_RAW = 4, FL_SEMI = 8, FL_MODE_SHIFT = 4 };   /* depth | raw | semi | mode<<4 */
enum { K_WORLD, K_BACK, K_HUD, K_FULL, K_SKIP, K_ADD, K_SKY };        /* K_ADD: scenery the game left out */
#define SOLID(k) ((k) == K_WORLD || (k) == K_ADD || (k) == K_SKY)
typedef struct {
    VrsFrame f;
    VrsTri  *t;
    uint16_t *vram;
    VrsMotion *motion;
    uint32_t nworld;         /* triangles with depth */
    float    h;              /* the world's projection distance */
    V3      *p;              /* 3 per triangle, game units, GTE axes (y down, z away) */
    uint8_t *kind;
    FgPrimList prims;
    /* motion from the frame before */
    int      moves;
    FgCamFit fit;
    FgVert  *verts;
    uint32_t *weld;          /* per vertex: index of the first vertex at the same point */
    double   start, span;    /* shown from start; reaches the end after span seconds */
    int      ready;
    uint32_t cam_ok; float cam_r[2][9], cam_t[2][3];     /* the game's exact camera: stage, sky */
    uint32_t moved;          /* which of them are known for the frame before too */
    FgCamFit exact;          /* views 0 and 1: their motion since then */
} Frame;
#define NF 5
static Params s_p;
static Frame s_f[NF];
static int s_cur = -1;                      /* newest finished frame; guarded by s_lock */
static int s_busy = -1;                     /* being drawn */
static CRITICAL_SECTION s_lock;
static HANDLE s_thread; static volatile int s_quit;
static VrsHeader *s_shm;
static double s_qpf;
static double now_s(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (double)t.QuadPart / s_qpf; }

static int frame_alloc(Frame *f) {
    f->t = malloc(VRS_MAX_TRIS * sizeof(VrsTri));
    f->vram = malloc(VRS_VRAM_W * VRS_VRAM_H * 2); f->motion = malloc(VRS_MOTIONS * sizeof *f->motion);
    f->p = malloc(VRS_MAX_TRIS * 3 * sizeof(V3));
    f->kind = malloc(VRS_MAX_TRIS);
    f->verts = malloc(VRS_MAX_TRIS * 3 * sizeof(FgVert));
    f->weld = malloc(VRS_MAX_TRIS * 3 * sizeof(uint32_t));
    return f->t && f->vram && f->motion && f->p && f->kind && f->verts && f->weld;
}

static int copy_frame(Frame *o) {
    for (int tries = 0; tries < 4; tries++) {
        const uint32_t slot = __atomic_load_n(&s_shm->latest, __ATOMIC_ACQUIRE);
        if (slot >= VRS_SLOTS) return 0;
        const VrsFrame *f = (const VrsFrame *)((const uint8_t *)s_shm + VRS_HEADER_BYTES + (size_t)slot * VRS_SLOT_BYTES);
        const uint32_t seq = __atomic_load_n(&f->seq, __ATOMIC_ACQUIRE);
        if (seq & 1) { Sleep(0); continue; }
        o->f = *f;
        o->cam_ok = s_shm->cam[slot].ok; memcpy(o->cam_r, s_shm->cam[slot].r, sizeof o->cam_r); memcpy(o->cam_t, s_shm->cam[slot].t, sizeof o->cam_t);
        if (o->f.ntris > VRS_MAX_TRIS) continue;
        memcpy(o->t, f + 1, o->f.ntris * sizeof(VrsTri));
        memcpy(o->vram, (const uint8_t *)(f + 1) + VRS_MAX_TRIS * sizeof(VrsTri), VRS_VRAM_W * VRS_VRAM_H * 2);
        memcpy(o->motion, (const uint8_t *)(f + 1) + VRS_MAX_TRIS * sizeof(VrsTri) + VRS_VRAM_W * VRS_VRAM_H * 2, VRS_MOTIONS * sizeof *o->motion);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&f->seq, __ATOMIC_ACQUIRE) == seq) return 1;
    }
    return 0;
}

/* Which projection distance most of the world uses. */
static float main_h(const Frame *f, float last) {
    float v[8]; uint32_t c[8], n = 0;
    for (uint32_t i = 0; i < f->f.ntris; i++) {
        const VrsTri *t = &f->t[i];
        if (!t->vid[0] || !(t->h[0] > 0)) continue;
        uint32_t k = 0;
        while (k < n && v[k] != t->h[0]) k++;
        if (k == n) { if (n == 8) continue; v[n] = t->h[0]; c[n++] = 0; }
        c[k]++;
    }
    uint32_t b = 0;
    for (uint32_t k = 1; k < n; k++) if (c[k] > c[b]) b = k;
    return n ? v[b] : last;
}

/* The flat spark the game paints on its picture where it takes the shot to land. It
 * has no place in the world, so it floats beside the laser: left out. */
static int is_spark(const VrsTri *t) {
    if ((t->kind & 3) != 1 || t->depth != 0 || t->tpage[0] != 320 || t->tpage[1] != 0 || t->clut[0] != 336 || t->clut[1] != 509) return 0;
    for (int k = 0; k < 3; k++) if (t->u[k] < 152 || t->u[k] > 232 || t->v[k] < 72 || t->v[k] > 92) return 0;
    return 1;
}

static void prepare(Frame *f, float last_h) {
    const float cx = f->f.disp_w * .5f, cy = f->f.disp_h * .5f;
    const float ax = f->f.disp_w > 0 ? (4.f / 3.f) * f->f.disp_h / f->f.disp_w : 1;  /* pixel shape */
    f->h = main_h(f, last_h); f->nworld = 0;
    fg_prims_reset(&f->prims);
    int seen = 0;
    const uint32_t own = f->f.ntris - (f->f.nadded < f->f.ntris ? f->f.nadded : f->f.ntris);
    for (uint32_t i = 0; i < f->f.ntris; i++) {
        VrsTri *t = &f->t[i];
        V3 *p = &f->p[3 * i];
        if (i >= own) {
            f->kind[i] = t->kind & 64 ? K_SKY : K_ADD;
            for (int k = 0; k < 3; k++) {
                p[k] = v3(t->p[k][0] * ax, t->p[k][1], t->p[k][2]);
                memset(&f->verts[3 * i + k], 0, sizeof(FgVert)); f->verts[3 * i + k].mode = FG_PLACE_CAMERA; f->verts[3 * i + k].view = -1;
            }
            continue;
        }
        int has = 0; float zs = 0, h = f->h;
        for (int k = 0; k < 3; k++) {
            float z = t->z[k] > 0 ? t->z[k] : t->vid[k] && t->p[k][2] > 0 ? t->p[k][2] : 0;
            p[k].z = z; if (z > 0) { has++; zs += z; }
            if (t->vid[k] && t->h[k] > 0) h = t->h[k];
        }
        if ((t->kind & 80) && t->vid[0] && t->vid[1] && t->vid[2]) {     /* scenery: known exactly, behind the camera too */
            f->kind[i] = t->kind & 64 ? K_SKY : K_WORLD; f->nworld++; seen = 1;
            for (int k = 0; k < 3; k++) p[k] = v3(t->p[k][0] * ax, t->p[k][1], t->p[k][2]);
        } else if (has == 2 && f->f.nadded && !(t->vid[0] && t->vid[1] && t->vid[2])) {
            f->kind[i] = K_SKIP;             /* cut by the camera; the added scenery has the whole of it */
            for (int k = 0; k < 3; k++) p[k] = v3(0, 0, 1);
        } else if (has >= 2 && h > 0) {
            f->kind[i] = t->kind & 64 ? K_SKY : K_WORLD; f->nworld++; seen = 1;
            for (int k = 0; k < 3; k++) {
                if (p[k].z <= 0) p[k].z = zs / has;
                p[k].x = (t->x[k] - cx) * ax * p[k].z / h;
                p[k].y = (t->y[k] - cy) * p[k].z / h;
            }
        } else if (seen && is_spark(t)) {
            f->kind[i] = K_SKIP;
            for (int k = 0; k < 3; k++) p[k] = v3(0, 0, 1);
        } else {
            float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
            for (int k = 0; k < 3; k++) {
                x0 = fminf(x0, t->x[k]); x1 = fmaxf(x1, t->x[k]); y0 = fminf(y0, t->y[k]); y1 = fmaxf(y1, t->y[k]);
                p[k] = v3((t->x[k] - cx) * ax, t->y[k] - cy, 0);
            }
            const int wide = x1 - x0 >= f->f.disp_w * .95f, tall = y1 - y0 >= f->f.disp_h * .9f;
            if (wide && tall) f->kind[i] = K_FULL;                       /* fades and flashes */
            else if (wide && t->depth == 3 && (y0 <= 1 || y1 >= f->f.disp_h - 1)) f->kind[i] = K_SKIP;  /* film bars */
            else f->kind[i] = seen ? K_HUD : K_BACK;
        }
        FgPrim q; memset(&q, 0, sizeof q);
        q.rec = i; q.key = t->key; q.view = t->view;
        memcpy(q.area, t->area, sizeof q.area); memcpy(q.vid, t->vid, sizeof q.vid);
        memcpy(q.x, t->x, sizeof q.x); memcpy(q.y, t->y, sizeof q.y);
        memcpy(q.p, t->p, sizeof q.p); memcpy(q.h, t->h, sizeof q.h); memcpy(q.pz, t->z, sizeof q.pz);
        fg_prims_add(&f->prims, &q);
    }
}

/* Vertices at one point stay together while they move. */
static void weld(Frame *f) {
    static int32_t *tab; const uint32_t cap = 1u << 18;
    if (!tab && !(tab = malloc(cap * sizeof *tab))) return;
    memset(tab, 0xff, cap * sizeof *tab);
    for (uint32_t i = 0; i < f->f.ntris * 3; i++) {
        f->weld[i] = i;
        if (!SOLID(f->kind[i / 3])) continue;
        const V3 p = f->p[i];
        const int32_t a = (int32_t)lrintf(p.x), b = (int32_t)lrintf(p.y), c = (int32_t)lrintf(p.z);
        uint32_t h = ((uint32_t)a * 73856093u ^ (uint32_t)b * 19349663u ^ (uint32_t)c * 83492791u) & (cap - 1);
        for (; tab[h] >= 0; h = (h + 1) & (cap - 1)) {
            const V3 q = f->p[tab[h]];
            if (((f->t[tab[h] / 3].kind ^ f->t[i / 3].kind) & 80) == 0 && lrintf(q.x) == a && lrintf(q.y) == b && lrintf(q.z) == c) break;
        }
        if (tab[h] < 0) tab[h] = (int32_t)i;
        f->weld[i] = (uint32_t)tab[h];
    }
}

/* The motion between two known cameras: P_new = D P_old + v, D = Rn Ro^-1. */
static void exact_motion(const Frame *a, Frame *o) {
    memset(&o->exact, 0, sizeof o->exact); o->exact.nviews = 2; o->moved = 0;
    for (int w = 0; w < 2; w++) {
        FgView *v = &o->exact.v[w];
        if (!(a->cam_ok & o->cam_ok & 1u << w)) continue;
        const float *n = o->cam_r[w], *m = a->cam_r[w];
        double D[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
        v->q[0] = 1; v->q[1] = v->q[2] = v->q[3] = 0;
        if (memcmp(n, m, sizeof o->cam_r[w])) {          /* still: exactly still */
            const double c0 = (double)m[4] * m[8] - (double)m[5] * m[7], c1 = (double)m[5] * m[6] - (double)m[3] * m[8], c2 = (double)m[3] * m[7] - (double)m[4] * m[6];
            const double det = m[0] * c0 + m[1] * c1 + m[2] * c2;
            if (fabs(det) < .5) continue;
            const double I[9] = { c0, (double)m[2] * m[7] - (double)m[1] * m[8], (double)m[1] * m[5] - (double)m[2] * m[4],
                                  c1, (double)m[0] * m[8] - (double)m[2] * m[6], (double)m[2] * m[3] - (double)m[0] * m[5],
                                  c2, (double)m[1] * m[6] - (double)m[0] * m[7], (double)m[0] * m[4] - (double)m[1] * m[3] };
            for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) D[3 * r + c] = (n[3 * r] * I[c] + n[3 * r + 1] * I[3 + c] + n[3 * r + 2] * I[6 + c]) / det;
            const double tr = D[0] + D[4] + D[8];
            if (tr < 2.7) continue;                      /* over 30 degrees: a cut */
            const double k = 2 * sqrt(tr + 1);
            v->q[0] = k / 4; v->q[1] = (D[7] - D[5]) / k; v->q[2] = (D[2] - D[6]) / k; v->q[3] = (D[3] - D[1]) / k;
            const double l = sqrt(v->q[0] * v->q[0] + v->q[1] * v->q[1] + v->q[2] * v->q[2] + v->q[3] * v->q[3]);
            for (int i = 0; i < 4; i++) v->q[i] /= l;
        }
        for (int r = 0; r < 3; r++) v->t[r] = o->cam_t[w][r] - (D[3 * r] * a->cam_t[w][0] + D[3 * r + 1] * a->cam_t[w][1] + D[3 * r + 2] * a->cam_t[w][2]);
        if (w == 0 && v->t[0] * v->t[0] + v->t[1] * v->t[1] + v->t[2] * v->t[2] > 600. * 600.) continue;
        v->ok = 1; o->moved |= 1u << w;
    }
}

static float s_last_h = 488;
static struct { uint32_t frames, moved; char why[64]; double fit_ms, period; } s_stat;

static void take(int prev, int to) {
    Frame *o = &s_f[to], *a = prev >= 0 ? &s_f[prev] : NULL;
    prepare(o, s_last_h); s_last_h = o->h;
    const double t = (double)o->f.qpc / s_qpf, n = now_s();
    o->moves = 0; o->span = 2 / 59.94;
    if (a) {
        const double d = t - (double)a->f.qpc / s_qpf;
        int v = (int)lrint(d * 59.94); if (v < 1) v = 1;
        o->span = (v > 4 ? 4 : v) / 59.94;
        s_stat.period = d;
        if (a->nworld > 40 && o->nworld > 40 && v <= 6 && o->f.frame == a->f.frame + 1) {
            FgCamParams cp; fg_cam_defaults(&cp);
            o->moves = fg_cam_fit(&a->prims, &o->prims, &cp, &o->fit, o->verts);
            exact_motion(a, o);
            if (o->moves && (o->moved & 1)) {        /* the stage's view: known, not estimated */
                uint32_t i = 0;
                while (i < o->f.ntris && !(o->t[i].kind & 16)) i++;
                for (uint32_t v = 0; i < o->f.ntris && v < o->fit.nviews; v++) if (o->fit.v[v].view == o->t[i].view) {
                    memcpy(o->fit.v[v].q, o->exact.v[0].q, sizeof o->fit.v[v].q); memcpy(o->fit.v[v].t, o->exact.v[0].t, sizeof o->fit.v[v].t); o->fit.v[v].ok = 1;
                }
            }
            for (uint32_t v = 0; v < o->fit.nviews; v++) {      /* an estimate this small is only its noise */
                FgView *w = &o->fit.v[v];
                if (fabs(w->q[1]) + fabs(w->q[2]) + fabs(w->q[3]) < 2e-4 && fabs(w->t[0]) + fabs(w->t[1]) + fabs(w->t[2]) < 2) { w->q[0] = 1; w->q[1] = w->q[2] = w->q[3] = 0; w->t[0] = w->t[1] = w->t[2] = 0; }
            }
            /* With the camera known, that is what counts: a cut is a cut, and a view
             * the estimate gives up on still moves. */
            if (a->cam_ok & o->cam_ok & 1) o->moves = o->moved & 1;
            if (o->moves) weld(o);
            snprintf(s_stat.why, sizeof s_stat.why, "%s", o->fit.why ? o->fit.why : "");
        }
        /* Follow the game's own beat; late arrivals are caught up smoothly. */
        const double due = a->start + a->span;
        o->start = due > n + .012 ? n + .012 : due < n - .008 ? n : due;
    } else o->start = n;
    s_stat.fit_ms = (now_s() - n) * 1000; s_stat.frames++; s_stat.moved += o->moves;
}

static DWORD WINAPI worker(void *arg) {
    (void)arg;
    uint32_t seen = 0; int prev = -1;
    timeBeginPeriod(1);
    while (!s_quit) {
        const uint32_t n = __atomic_load_n(&s_shm->frame, __ATOMIC_ACQUIRE);
        if (n == seen || !n) { Sleep(1); continue; }
        EnterCriticalSection(&s_lock);
        int to = -1;
        for (int i = 0; i < NF && to < 0; i++) if (i != s_cur && i != s_busy && i != prev) to = i;
        if (to >= 0) s_f[to].ready = 0;
        LeaveCriticalSection(&s_lock);
        if (to < 0 || !copy_frame(&s_f[to])) { Sleep(1); continue; }
        seen = s_f[to].f.frame;
        take(prev, to);
        /* Each shot blanks the picture for a frame, which a real light gun needs
           and a headset must not show: keep the last world meanwhile. */
        if (s_f[to].nworld < 60 && prev >= 0 && s_f[prev].nworld >= 60 && s_f[to].f.qpc - s_f[prev].f.qpc < (int64_t)(s_qpf * .15)) continue;
        EnterCriticalSection(&s_lock); s_f[to].ready = 1; s_cur = to; LeaveCriticalSection(&s_lock);
        prev = to;
    }
    return 0;
}

API int tcvr_open(void) {
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_qpf = (double)f.QuadPart;
    HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, (DWORD)VRS_TOTAL_BYTES, vrs_name());
    if (!h || !(s_shm = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, VRS_TOTAL_BYTES))) return fail("shared memory");
    for (int i = 0; i < NF; i++) if (!frame_alloc(&s_f[i])) return fail("out of memory");
    InitializeCriticalSection(&s_lock);
    s_thread = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    return s_thread != NULL;
}

static void fire(uint32_t shot);
static void follow_rays(void);

/* Once per headset frame: keeps the link alive and passes on the gun. */
API void tcvr_feed(int enable, int pause, int gun_on, float x, float y, int held, unsigned shots) {
    s_shm->enable = (uint32_t)enable; s_shm->pause = (uint32_t)pause;
    static unsigned was;
    if (shots != was && gun_on) fire(shots);
    was = shots;
    follow_rays();
    s_shm->gun_x = x; s_shm->gun_y = y; s_shm->gun_held = (uint32_t)held;
    __atomic_store_n(&s_shm->gun_shots, shots, __ATOMIC_RELEASE);
    s_shm->gun_on = (uint32_t)gun_on; s_shm->wide = s_p.wide;
    __atomic_add_fetch(&s_shm->heartbeat, 1u, __ATOMIC_RELEASE);
}

/* Asks the game to save (load = 0) or load a slot. */
API void tcvr_continues(int unlimited) { s_shm->limited = !unlimited; }

API void tcvr_state_ask(int slot, int load_it) {
    const uint32_t n = (s_shm->state_ask >> 4) + 1;
    __atomic_store_n(&s_shm->state_ask, n << 4 | (load_it ? 8u : 0u) | (uint32_t)(slot & 7), __ATOMIC_RELEASE);
}
/* 0 still at it, 1 worked, 2 did not; times: when each slot was written. */
API int tcvr_state(long long times[3]) {
    for (int i = 0; i < 3; i++) times[i] = s_shm->state_time[i];
    if (__atomic_load_n(&s_shm->state_done, __ATOMIC_ACQUIRE) != s_shm->state_ask) return 0;
    return s_shm->state_ok ? 1 : 2;
}

/* ---- the scene at this moment ---- */
static Vtx *s_vtx; static uint32_t s_nv;
static V3 *s_now;                         /* world points of the drawn frame, metres */
static struct { int first, count, mode2, kind, extra; } *s_batch; static int s_nb;
static float s_tan[2];                    /* half the game's own picture, as slopes */
static int s_mode;                        /* 0 nothing, 1 world, 2 the game's picture on a screen, 3 movie */

static V3 to_world(V3 g, const Params *p) {
    const float s = p->world_scale / p->units_per_m;
    return v3(g.x * s, -g.y * s, -g.z * s - p->view_dist);
}

/* Where a limb's corner was in the picture before, from here. */
static int limb_shift(const Frame *f, uint32_t i, V3 *d) {
    const uint32_t l = f->t[i / 3].limb[i % 3];
    if (!l || l > VRS_MOTIONS) return 0;
    const VrsMotion *m = &f->motion[l - 1]; const V3 q = f->p[i];
    *d = v3(m->r[0] * q.x + m->r[1] * q.y + m->r[2] * q.z + m->t[0] - q.x, m->r[3] * q.x + m->r[4] * q.y + m->r[5] * q.z + m->t[1] - q.y,
            m->r[6] * q.x + m->r[7] * q.y + m->r[8] * q.z + m->t[2] - q.z);
    return d->x * d->x + d->y * d->y + d->z * d->z < 700.f * 700.f;      /* over 3 m: somebody new in his place */
}

static void move_points(const Frame *f, double t, V3 *out) {
    const uint32_t n = f->f.ntris * 3;
    float A[FG_MAX_VIEWS][9], b[FG_MAX_VIEWS][3]; int ok[FG_MAX_VIEWS] = { 0 };
    for (uint32_t v = 0; v < f->fit.nviews && v < FG_MAX_VIEWS; v++) ok[v] = f->fit.v[v].ok && fg_view_affine(&f->fit, (int)v, t, A[v], b[v]);
    float EA[2][9], Eb[2][3]; int eok[2];       /* scenery and sky */
    for (int w = 0; w < 2; w++) eok[w] = (f->moved >> w & 1) && fg_view_affine(&f->exact, w, t, EA[w], Eb[w]);
    static V3 *sum; static uint16_t *cnt;
    if (!sum) { sum = malloc(VRS_MAX_TRIS * 3 * sizeof *sum); cnt = malloc(VRS_MAX_TRIS * 3 * sizeof *cnt); }
    memset(sum, 0, n * sizeof *sum); memset(cnt, 0, n * sizeof *cnt);
    for (uint32_t i = 0; i < n; i++) {
        if (!SOLID(f->kind[i / 3])) continue;
        const FgVert *v = &f->verts[i]; const V3 q = f->p[i]; V3 d;
        const int fixed = f->t[i / 3].kind & 64 ? 1 : f->t[i / 3].kind & 16 ? 0 : -1;
        if (fixed >= 0 && eok[fixed]) {
            const float *a = EA[fixed], *c = Eb[fixed];
            d = v3(a[0] * q.x + a[1] * q.y + a[2] * q.z + c[0] - q.x, a[3] * q.x + a[4] * q.y + a[5] * q.z + c[1] - q.y,
                   a[6] * q.x + a[7] * q.y + a[8] * q.z + c[2] - q.z);
        } else if (limb_shift(f, i, &d)) {
            d = mul(d, (float)(1 - t));
        } else if (v->mode == FG_PLACE_OBJECT) {
            const float *pn = f->t[i / 3].p[i % 3];
            d = mul(v3(v->a[0] - pn[0], v->a[1] - pn[1], v->a[2] - pn[2]), (float)(1 - t));
        } else if (v->mode == FG_PLACE_CAMERA && v->view >= 0 && v->view < FG_MAX_VIEWS && ok[v->view]) {
            const float *a = A[v->view], *c = b[v->view];
            d = v3(a[0] * q.x + a[1] * q.y + a[2] * q.z + c[0] - q.x, a[3] * q.x + a[4] * q.y + a[5] * q.z + c[1] - q.y,
                   a[6] * q.x + a[7] * q.y + a[8] * q.z + c[2] - q.z);
        } else continue;
        const uint32_t w = f->weld[i];
        sum[w] = add(sum[w], d); cnt[w]++;
    }
    for (uint32_t i = 0; i < n; i++) {
        out[i] = f->p[i];
        if (!SOLID(f->kind[i / 3])) continue;
        const uint32_t w = f->weld[i];
        if (cnt[w]) out[i] = add(out[i], mul(sum[w], 1.f / cnt[w]));
        else if (eok[0] || ok[0]) {
            const V3 q = f->p[i];
            if (eok[0]) { memcpy(A[0], EA[0], sizeof A[0]); memcpy(b[0], Eb[0], sizeof b[0]); ok[0] = 1; }
            out[i] = v3(A[0][0] * q.x + A[0][1] * q.y + A[0][2] * q.z + b[0][0], A[0][3] * q.x + A[0][4] * q.y + A[0][5] * q.z + b[0][1],
                        A[0][6] * q.x + A[0][7] * q.y + A[0][8] * q.z + b[0][2]);
        }
    }
}

/* For tests: the points as drawn, and as the game gave them. */
API int tcvr_points(const float **now, const float **game, const uint8_t **kind, const VrsTri **t) {
    if (s_busy < 0) return 0;
    const Frame *f = &s_f[s_busy];
    *now = &s_now[0].x; *game = &f->p[0].x; *kind = f->kind; *t = f->t;
    return (int)f->f.ntris;
}

static void put(const Frame *f, uint32_t i, const V3 q[3], int kind) {
    const VrsTri *t = &f->t[i];
    const int semi = t->semi != 255, m2 = semi && t->semi == 2;
    const int extra = kind == K_ADD ? (t->kind & 32 ? 1 : 0) | (semi ? 2 : 0) : 0;
    if (!s_nb || s_batch[s_nb - 1].mode2 != m2 || s_batch[s_nb - 1].kind != kind || s_batch[s_nb - 1].extra != extra) {
        s_batch[s_nb].extra = extra; s_batch[s_nb].first = (int)s_nv; s_batch[s_nb].count = 0; s_batch[s_nb].mode2 = m2; s_batch[s_nb++].kind = kind;
    }
    for (int k = 0; k < 3; k++) {
        Vtx *v = &s_vtx[s_nv++];
        v->p = q[k]; v->u = t->u[k]; v->v = t->v[k];
        memcpy(v->rgb, t->rgb[k], 4); memcpy(v->tp, t->tpage, 4); memcpy(v->cl, t->clut, 4); memcpy(v->lim, t->limits, 8);
        v->twin = t->twin; v->w = 1;
        v->flags = t->depth | (t->raw ? FL_RAW : 0) | (semi ? FL_SEMI | (uint32_t)t->semi << FL_MODE_SHIFT : 0)
                 | (SOLID(kind) ? 64u : 0u);
    }
    s_batch[s_nb - 1].count += 3;
}

static void put_sky(const Frame *f, uint32_t i, int turn) {
    V3 q[3];
    for (int k = 0; k < 3; k++) {
        const V3 a = s_now[3 * i + k]; const float e = turn ? .004f : 0;
        q[k] = v3(a.x + e * a.z, a.y + e * a.x, a.z - e * a.x);
    }
    put(f, i, q, K_SKY);
}

/* Picks what to show and builds it. Returns s_mode. */
API int tcvr_update(const Params *p) {
    s_p = *p;
    EnterCriticalSection(&s_lock); s_busy = s_cur; LeaveCriticalSection(&s_lock);
    s_nv = 0; s_nb = 0;
    const Frame *f = s_busy >= 0 ? &s_f[s_busy] : NULL;
    const double n = now_s(), ft = f ? (double)f->f.qpc / s_qpf : 0, flat = (double)s_shm->flat_qpc / s_qpf;
    if (s_shm->flat && (!f || flat > ft + .1)) return s_mode = 3;
    if (!f) return s_mode = 0;
    if (f->nworld < 60 || f->f.film) {
        s_mode = 2;
        const float s = p->screen_width / f->f.disp_w, hh = p->screen_width * .75f / f->f.disp_h;
        for (uint32_t i = 0; i < f->f.ntris; i++) {
            const VrsTri *t = &f->t[i]; V3 q[3];
            for (int k = 0; k < 3; k++) q[k] = v3((t->x[k] - f->f.disp_w * .5f) * s, p->screen_y - (t->y[k] - f->f.disp_h * .5f) * hh, -p->screen_dist);
            put(f, i, q, K_HUD);
            /* The film's own depth, so that textures do not bend on large faces. */
            if (t->z[0] > 0 && t->z[1] > 0 && t->z[2] > 0) for (int k = 0; k < 3; k++) s_vtx[s_nv - 3 + k].w = t->z[k];
        }
        return s_mode;
    }
    s_mode = 1;
    const float own_h = f->h * (p->wide > 1 ? p->wide : 1);
    s_tan[0] = .5f * f->f.disp_w * ((4.f / 3.f) * f->f.disp_h / f->f.disp_w) / own_h; s_tan[1] = .5f * f->f.disp_h / own_h;
    double t = f->moves && p->smooth ? (n - f->start) / f->span : 1;
    if (t < 0) t = 0;
    if (t < 1) move_points(f, t, s_now); else memcpy(s_now, f->p, f->f.ntris * 3 * sizeof(V3));
    const float hud = p->hud_width / 320.f, back = 300.f / f->h;
    const uint32_t own = f->f.ntris - (f->f.nadded < f->f.ntris ? f->f.nadded : f->f.ntris);
    int under = 0;
    for (uint32_t i = 0; i < f->f.ntris; i++) {
        /* What the game left out goes under everything but the sky. */
        if (!under && (i >= own || SOLID(f->kind[i]) || f->kind[i] == K_HUD)) {
            under = 1;
            for (uint32_t j = own; j < f->f.ntris; j++) for (int k = 0; k < 3; k++) s_now[3 * j + k] = to_world(s_now[3 * j + k], p);
            /* The sky first, the added half and then the game's. Once turned by a
               hair before that, so that cracks between its pieces show sky. */
            for (int turn = 1; turn >= 0; turn--) {
            for (uint32_t j = own; j < f->f.ntris; j++) if (f->kind[j] == K_SKY) put_sky(f, j, turn);
            for (uint32_t j = i; j < own; j++) if (f->kind[j] == K_SKY) {
                if (turn) for (int k = 0; k < 3; k++) s_now[3 * j + k] = to_world(s_now[3 * j + k], p);
                put_sky(f, j, turn);
            } }
            for (int e = 0; e < 4; e++) for (uint32_t j = own; j < f->f.ntris; j++) {
                const VrsTri *t = &f->t[j];
                if (f->kind[j] == K_ADD && ((t->kind & 32 ? 1 : 0) | (t->semi != 255 ? 2 : 0)) == e) put(f, j, &s_now[3 * j], K_ADD);
            }
        }
        if (i >= own) break;
        V3 q[3]; const int kind = f->kind[i];
        for (int k = 0; k < 3; k++) {
            const V3 g = s_now[3 * i + k];
            if (kind == K_SKY) q[k] = s_now[3 * i + k]; else if (kind == K_WORLD) q[k] = s_now[3 * i + k] = to_world(g, p);
            else if (kind == K_HUD) q[k] = v3(g.x * hud, -g.y * hud, -p->hud_dist);
            else if (kind == K_BACK) q[k] = v3(g.x * back, -g.y * back, -300);
            else q[k] = v3(k == 1 ? 3 : -1, k == 2 ? 3 : -1, 0);
        }
        if (kind == K_SKIP || kind == K_SKY) continue;
        if (kind == K_FULL && i && f->kind[i - 1] == K_FULL && !memcmp(f->t[i].rgb, f->t[i - 1].rgb, 12)) continue;  /* other half */
        put(f, i, q, kind);
    }
    return s_mode;
}

/* Where a ray from the gun points. out: x, y as a fraction of the game's
 * picture, hit point (metres). Returns 1 on the scene or screen, 2 when the ray
 * only passes through the picture (sky), 0 when it misses. */
/* Is this direction from the game's camera inside the game's own picture? */
static int in_picture(const Frame *f, float x, float y, float z) {
    (void)f; return z > 0 && fabsf(x) <= s_tan[0] * z && fabsf(y) <= s_tan[1] * z;
}

/* A hole in the texture there? */
static int see_through(const Frame *f, const VrsTri *t, float bu, float bv) {
    if (t->depth == 3) return 0;
    int p[2]; const int lo[2] = { t->limits[0], t->limits[1] }, hi[2] = { t->limits[2], t->limits[3] };
    p[0] = (int)floorf(t->u[0] * (1 - bu - bv) + t->u[1] * bu + t->u[2] * bv);
    p[1] = (int)floorf(t->v[0] * (1 - bu - bv) + t->v[1] * bu + t->v[2] * bv);
    const int m[2] = { (int)(t->twin & 31), (int)(t->twin >> 5 & 31) }, w[2] = { (int)(t->twin >> 10 & 31), (int)(t->twin >> 15 & 31) };
    for (int i = 0; i < 2; i++) {
        if (m[0] | m[1]) { p[i] &= 255; p[i] = (p[i] & ~(m[i] * 8)) | ((w[i] & m[i]) * 8); }
        else p[i] = p[i] < lo[i] ? lo[i] : p[i] > hi[i] ? hi[i] : p[i];
    }
#define AT(x, y) f->vram[(size_t)((y) & 511) * 1024 + ((x) & 1023)]
    const int tx = t->tpage[0], ty = t->tpage[1] + p[1];
    int c;
    if (t->depth == 0) c = AT(t->clut[0] + (AT(tx + (p[0] >> 2), ty) >> (p[0] & 3) * 4 & 15), t->clut[1]);
    else if (t->depth == 1) c = AT(t->clut[0] + (AT(tx + (p[0] >> 1), ty) >> (p[0] & 1) * 8 & 255), t->clut[1]);
    else c = AT(tx + p[0], ty);
#undef AT
    return c == 0;
}

/* What the laser points at right now, and the last shots on their way. The game
 * tests a shot some ten frames after the trigger, so the spot that was hit is
 * followed until then, on whatever it belongs to. */
typedef struct { int ok, solid; uint32_t vid[3]; float bu, bv; V3 from, to; } Aim;
static Aim s_aim;
static struct { Aim a; V3 lead; uint32_t shot, frame; double t; } s_ray[VRS_RAYS];

static void send_ray(int i) {
    VrsRay *r = &s_shm->ray[i]; const Aim *a = &s_ray[i].a;
    r->from[0] = a->from.x; r->from[1] = a->from.y; r->from[2] = a->from.z;
    const V3 to = add(a->to, s_ray[i].lead);
    r->to[0] = to.x; r->to[1] = to.y; r->to[2] = to.z; r->solid = (uint32_t)a->solid;
    __atomic_store_n(&r->shot, a->ok ? s_ray[i].shot : 0u, __ATOMIC_RELEASE);
}

static void follow_rays(void) {
    const double n = now_s();
    EnterCriticalSection(&s_lock);
    const Frame *f = s_cur >= 0 ? &s_f[s_cur] : NULL;
    for (int i = 0; f && i < (int)VRS_RAYS; i++) {
        Aim *a = &s_ray[i].a;
        if (!s_ray[i].shot || !a->ok || !a->vid[0] || s_ray[i].frame == f->f.frame || n - s_ray[i].t > 1) continue;
        const uint32_t was = s_ray[i].frame;
        s_ray[i].frame = f->f.frame;
        float near_ = 1e30f; V3 to = a->to;
        for (uint32_t k = 0; k < f->f.ntris; k++) {
            const VrsTri *t = &f->t[k]; int turn = -1;
            for (int c = 0; c < 3 && turn < 0; c++) if (t->vid[c] == a->vid[0] && t->vid[(c + 1) % 3] == a->vid[1] && t->vid[(c + 2) % 3] == a->vid[2]) turn = c;
            if (turn < 0) continue;
            const float w[3] = { 1 - a->bu - a->bv, a->bu, a->bv }; float q[3] = { 0 };
            for (int c = 0; c < 3; c++) for (int x = 0; x < 3; x++) q[x] += w[c] * t->p[(turn + c) % 3][x];
            const V3 g = v3(q[0], q[1], q[2]), e = sub(g, a->to);
            if (dot(e, e) < near_) { near_ = dot(e, e); to = g; }
        }
        if (near_ < 300.f * 300.f) {          /* two soldiers can share a model */
            /* The game is a frame or two ahead of what has arrived here. */
            const uint32_t n = f->f.frame - was;
            if (was && n <= 4) s_ray[i].lead = mul(sub(to, a->to), 1.5f / (float)n);
            a->to = to; send_ray(i);
        }
    }
    LeaveCriticalSection(&s_lock);
}

static void fire(uint32_t shot) {
    const int i = (int)(shot % VRS_RAYS);
    s_ray[i].a = s_aim; s_ray[i].shot = shot; s_ray[i].t = now_s(); s_ray[i].frame = 0; s_ray[i].lead = v3(0, 0, 0);
    send_ray(i);
}

API int tcvr_aim(const float o_[3], const float d_[3], float out[5]) {
    const V3 o = v3(o_[0], o_[1], o_[2]), d = norm(v3(d_[0], d_[1], d_[2]));
    const Frame *f = s_busy >= 0 ? &s_f[s_busy] : NULL;
    out[0] = out[1] = -1;
    if (s_mode != 1 || !f) {
        const V3 h = d.z < -1e-3f ? add(o, mul(d, (-s_p.screen_dist - o.z) / d.z)) : add(o, mul(d, 3));
        out[2] = h.x; out[3] = h.y; out[4] = h.z;
        if (d.z >= -1e-3f || o.z < -s_p.screen_dist) return 0;
        out[0] = h.x / s_p.screen_width + .5f; out[1] = .5f - (h.y - s_p.screen_y) / (s_p.screen_width * .75f);
        return out[0] >= 0 && out[0] <= 1 && out[1] >= 0 && out[1] <= 1;
    }
    float best = 1e9f, bu = 0, bv = 0, best2 = 1e9f, bu2 = 0, bv2 = 0; int bi = -1, bi2 = -1;
    const float ax = (4.f / 3.f) * f->f.disp_h / f->f.disp_w;
    for (uint32_t i = 0; i < f->f.ntris; i++) {
        const VrsTri *tri = &f->t[i]; const int add_ = f->kind[i] == K_ADD;
        if ((f->kind[i] != K_WORLD && f->kind[i] != K_ADD) || tri->semi != 255) continue;       /* smoke, glass and flashes let it through */
        const V3 a = s_now[3 * i], e1 = sub(s_now[3 * i + 1], a), e2 = sub(s_now[3 * i + 2], a), pv = cross(d, e2);
        const float det = dot(e1, pv);
        if (fabsf(det) < 1e-12f || (add_ && det > 0)) continue;     /* det > 0: seen from its back */
        const V3 tv = sub(o, a); const float u = dot(tv, pv) / det;
        if (u < 0 || u > 1) continue;
        const V3 qv = cross(tv, e1); const float v = dot(d, qv) / det, t = dot(e2, qv) / det;
        if (v < 0 || u + v > 1 || t < .05f) continue;
        int under = 0;
        if (add_) {        /* drawn underneath where the game itself drew */
            const V3 q = add(o, mul(d, t)); const float z = -(q.z + s_p.view_dist);
            under = in_picture(f, q.x, q.y, z);
        }
        if (t >= (under ? best2 : best) || see_through(f, tri, u, v)) continue;
        if (under) { best2 = t; bi2 = (int)i; bu2 = u; bv2 = v; } else { best = t; bi = (int)i; bu = u; bv = v; }
    }
    if (bi < 0) { best = best2; bi = bi2; bu = bu2; bv = bv2; }
    memset(&s_aim, 0, sizeof s_aim);
    V3 g; float h = f->h; int res = 1;
    if (bi >= 0) {
        const V3 hit = add(o, mul(d, best));
        out[2] = hit.x; out[3] = hit.y; out[4] = hit.z;
        /* The same spot on the newest frame, which is what the game tests. */
        const V3 *p = &f->p[3 * bi];
        g = add(mul(p[0], 1 - bu - bv), add(mul(p[1], bu), mul(p[2], bv)));
        const VrsTri *t = &f->t[bi];
        if (t->vid[0] && t->h[0] > 0) h = t->h[0];
        if (t->vid[0] && t->vid[1] && t->vid[2]) { memcpy(s_aim.vid, t->vid, sizeof s_aim.vid); s_aim.bu = bu; s_aim.bv = bv; }
        s_aim.solid = t->kind >> 4 & 1;
    } else {
        const V3 far_ = add(o, mul(d, 200)); const float s = s_p.units_per_m / s_p.world_scale;
        out[2] = far_.x; out[3] = far_.y; out[4] = far_.z;
        g = v3(far_.x * s, -far_.y * s, -(far_.z + s_p.view_dist) * s); res = 2;
    }
    { const float s = s_p.units_per_m / s_p.world_scale;
      s_aim.ok = 1; s_aim.to = v3(g.x / ax, g.y, g.z);
      s_aim.from = v3(o.x * s / ax, -o.y * s, -(o.z + s_p.view_dist) * s); }
    if (g.z <= 1) {       /* beside or behind the game's camera: over the edge on that side */
        const float l = fmaxf(fmaxf(fabsf(g.x), fabsf(g.y)), 1); g.x *= 1e4f / l; g.y *= 1e4f / l; g.z = 1;
    }
    /* The game was asked for a wider picture than its own (wide times), but it
       still aims through its own lens. Some enemies already use that one. */
    if (s_p.wide > 1 && h < f->h * (1 + s_p.wide) / 2) h *= s_p.wide;
    out[0] = .5f + g.x / g.z * h / ax / f->f.disp_w; out[1] = .5f + g.y / g.z * h / f->f.disp_h;
    /* Past its edge the shot still goes off, at the edge: the laser decides what
       it hits. The game cannot read a position in the top few lines. */
    out[0] = fminf(fmaxf(out[0], .01f), .99f); out[1] = fminf(fmaxf(out[1], .06f), .97f);
    return res;
}

/* ---- drawing ---- */
static const char *VS =
"#version 330\n"
"layout(location=0) in vec3 a_pos; layout(location=1) in vec2 a_uv; layout(location=2) in vec4 a_col;\n"
"layout(location=3) in ivec4 a_page; layout(location=4) in ivec4 a_lim; layout(location=5) in uvec2 a_flags; layout(location=6) in float a_w;\n"
"uniform vec4 u_frame; out float gl_ClipDistance[4];\n"
"uniform mat4 u_mvp; uniform int u_full; out vec3 v_at;\n"
"smooth out vec2 v_uv; smooth out vec3 v_col; flat out ivec4 v_page, v_lim; flat out uvec2 v_flags;\n"
"void main(){ v_at=a_pos; v_uv=a_uv; v_col=a_col.rgb; v_page=a_page; v_lim=a_lim; v_flags=a_flags;\n"
"  gl_Position = u_full!=0 ? vec4(a_pos.xy,0,1) : u_mvp*vec4(a_pos,1)*a_w;\n"
"  gl_ClipDistance[0]=(u_frame.x+a_pos.x)*a_w; gl_ClipDistance[1]=(u_frame.x-a_pos.x)*a_w;\n"
"  gl_ClipDistance[2]=(a_pos.y-u_frame.y)*a_w; gl_ClipDistance[3]=(u_frame.z-a_pos.y)*a_w; }\n";
static const char *FS =
"#version 330\n"
"smooth in vec2 v_uv; smooth in vec3 v_col; flat in ivec4 v_page, v_lim; flat in uvec2 v_flags;\n"
"in vec3 v_at; uniform vec3 u_cam;\n"
"uniform usampler2D u_vram; uniform int u_filter, u_pass, u_side;\n"
"layout(location=0,index=0) out vec4 o_col; layout(location=0,index=1) out vec4 o_keep;\n"
"int at(int x,int y){ return int(texelFetch(u_vram,ivec2(x&1023,y&511),0).r); }\n"
"int texel(ivec2 p){\n"
"  int w=int(v_flags.x); ivec4 tw=ivec4(w&31,(w>>5)&31,(w>>10)&31,(w>>15)&31);\n"
"  if((tw.x|tw.y)!=0){ p&=255; p=(p&~(tw.xy*8))|((tw.zw&tw.xy)*8); } else p=clamp(p,v_lim.xy,v_lim.zw);\n"
"  int d=int(v_flags.y&3u);\n"
"  if(d==0) return at(v_page.z+((at(v_page.x+(p.x>>2),v_page.y+p.y)>>((p.x&3)*4))&15),v_page.w);\n"
"  if(d==1) return at(v_page.z+((at(v_page.x+(p.x>>1),v_page.y+p.y)>>((p.x&1)*8))&255),v_page.w);\n"
"  return at(v_page.x+p.x,v_page.y+p.y); }\n"
"vec3 rgb(int c){ return vec3(c&31,(c>>5)&31,(c>>10)&31)/31.0; }\n"
"void main(){\n"
"  if(u_side!=0){ float z=-(v_at.z+u_cam.z); if(z>0.0&&abs(v_at.x)<=u_cam.x*z&&abs(v_at.y)<=u_cam.y*z) discard; }\n"
"  uint f=v_flags.y; bool semi=(f&8u)!=0u; int mode=int((f>>4)&3u), stp=1; vec3 c;\n"
"  if((f&3u)==3u) c=v_col/255.0;\n"
"  else {\n"
"    vec2 dx=dFdx(v_uv), dy=dFdy(v_uv); int raw=texel(ivec2(floor(v_uv)));\n"
"    c=rgb(raw); stp=(raw>>15)&1;\n"
"    if(u_filter!=0 && (f&64u)!=0u){\n"
/*     Far away: average the texels under the pixel. Close up: blend neighbours. */
"      vec4 s=vec4(0); float sp=0.0;\n"
"      ivec2 n=clamp(ivec2(ceil(vec2(length(dx),length(dy)))),ivec2(1),ivec2(6));\n"
"      if(n.x*n.y>1){\n"
"        for(int j=0;j<n.y;j++) for(int i=0;i<n.x;i++){\n"
"          int r=texel(ivec2(floor(v_uv+dx*((float(i)+.5)/float(n.x)-.5)+dy*((float(j)+.5)/float(n.y)-.5))));\n"
"          if(r!=0){ s+=vec4(rgb(r),1); sp+=float((r>>15)&1); } }\n"
"        s/=float(n.x*n.y); sp/=float(n.x*n.y);\n"
"      } else {\n"
"        vec2 p=v_uv-.5, q=fract(p); ivec2 b=ivec2(floor(p));\n"
"        for(int j=0;j<2;j++) for(int i=0;i<2;i++){\n"
"          int r=texel(b+ivec2(i,j)); float w=(i==0?1.0-q.x:q.x)*(j==0?1.0-q.y:q.y);\n"
"          if(r!=0){ s+=vec4(rgb(r),1)*w; sp+=w*float((r>>15)&1); } }\n"
"      }\n"
"      if(s.a<.5) discard; c=s.rgb/s.a; stp=sp*2.0>=s.a?1:0;\n"
"    } else if(raw==0) discard;\n"
"    if((f&4u)==0u) c=min(c*v_col/128.0,1.0);\n"
"  }\n"
"  bool blend=semi&&stp==1;\n"
"  if(u_pass==1&&blend) discard; if(u_pass==2&&!blend) discard;\n"
"  float k=blend?(mode==0?.5:mode==3?.25:1.0):1.0, keep=blend?(mode==0?.5:1.0):0.0;\n"
"  o_col=vec4(c*k,1); o_keep=vec4(vec3(keep),0); }\n";
static const char *GUN_VS =
"#version 330\n"
"layout(location=0) in vec3 a_pos; layout(location=1) in vec3 a_n; layout(location=2) in vec2 a_uv;\n"
"uniform mat4 u_mvp, u_mv; out vec3 n, p; out vec2 uv;\n"
"void main(){ vec4 v=u_mv*vec4(a_pos,1); p=v.xyz; n=mat3(u_mv)*a_n; uv=a_uv; gl_Position=u_mvp*vec4(a_pos,1); }\n";
static const char *GUN_FS =
"#version 330\n"
"in vec3 n,p; in vec2 uv; uniform sampler2D u_tex; out vec4 o;\n"
"void main(){ vec3 N=normalize(n); if(!gl_FrontFacing) N=-N; vec3 L=normalize(vec3(-.4,.8,.6)), H=normalize(L+normalize(-p));\n"
"  vec3 b=texture(u_tex,uv).rgb; o=vec4(pow(clamp(b*(.48+.52*max(dot(N,L),0.))+.16*pow(max(dot(N,H),0.),40.),0.,1.),vec3(1./2.2)),1); }\n";
static const char *FLAT_VS =
"#version 330\n"
"layout(location=0) in vec3 a_pos; layout(location=1) in vec2 a_uv; uniform mat4 u_mvp; out vec2 uv;\n"
"void main(){ uv=a_uv; gl_Position=u_mvp*vec4(a_pos,1); }\n";
static const char *FLAT_FS =
"#version 330\n"
"in vec2 uv; uniform sampler2D u_tex; uniform vec4 u_col; uniform int u_use; out vec4 o;\n"
"void main(){ o=u_use!=0?texture(u_tex,uv)*u_col:u_col; }\n";

static GLuint s_prog, s_gun_prog, s_flat_prog, s_vao, s_vbo, s_gvao, s_gvbo, s_gibo, s_fvao, s_fvbo;
static GLuint s_vram_tex, s_gun_tex, s_movie_tex, s_panel_tex;
static GLint u_side, u_frame, u_cam, u_mvp, u_full, u_filter, u_pass, ug_mvp, ug_mv, uf_mvp, uf_col, uf_use;
static GLuint s_ms_fbo, s_ms_col, s_ms_dep, s_eye_tex[2], s_eye_fbo[2];
static int s_w, s_h, s_gun_n; static float s_muzzle[3];
static int s_movie_w, s_movie_h; static uint32_t s_movie_seen;
static HWND s_wnd; static HDC s_dc; static HGLRC s_rc;

static GLuint program(const char *vs, const char *fs) {
    GLuint p = p_glCreateProgram(); GLint ok;
    for (int i = 0; i < 2; i++) {
        GLuint s = p_glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        const char *src = i ? fs : vs;
        p_glShaderSource(s, 1, &src, NULL); p_glCompileShader(s); p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) { p_glGetShaderInfoLog(s, sizeof s_error, NULL, s_error); return 0; }
        p_glAttachShader(p, s);
    }
    p_glLinkProgram(p); p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { p_glGetProgramInfoLog(p, sizeof s_error, NULL, s_error); return 0; }
    return p;
}

API int tcvr_size(int w, int h) {
    GLint mx = 0; glGetIntegerv(GL_MAX_TEXTURE_SIZE, &mx);
    if (w > mx) w = mx;
    if (h > mx) h = mx;
    if (w == s_w && h == s_h) return 1;
    if (s_w) {
        glDeleteTextures(2, s_eye_tex); p_glDeleteFramebuffers(2, s_eye_fbo); p_glDeleteFramebuffers(1, &s_ms_fbo);
        p_glDeleteRenderbuffers(1, &s_ms_col); p_glDeleteRenderbuffers(1, &s_ms_dep);
    }
    s_w = w; s_h = h;
    p_glGenRenderbuffers(1, &s_ms_col); p_glBindRenderbuffer(GL_RENDERBUFFER, s_ms_col);
    p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, w, h);
    p_glGenRenderbuffers(1, &s_ms_dep); p_glBindRenderbuffer(GL_RENDERBUFFER, s_ms_dep);
    p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_DEPTH_COMPONENT24, w, h);
    p_glGenFramebuffers(1, &s_ms_fbo); p_glBindFramebuffer(GL_FRAMEBUFFER, s_ms_fbo);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, s_ms_col);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, s_ms_dep);
    int ok = p_glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glGenTextures(2, s_eye_tex); p_glGenFramebuffers(2, s_eye_fbo);
    for (int i = 0; i < 2; i++) {
        glBindTexture(GL_TEXTURE_2D, s_eye_tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        p_glBindFramebuffer(GL_FRAMEBUFFER, s_eye_fbo[i]);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_eye_tex[i], 0);
        ok &= p_glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }
    return ok ? 1 : fail("eye pictures");
}

static int load_gun(const char *path) {
    FILE *f = fopen(path, "rb"); char magic[8]; uint32_t n[4]; int ok = 0;
    if (!f) return fail("pistol model missing");
    float *v = NULL; uint32_t *ix = NULL; uint8_t *px = NULL;
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, "TCGUN001", 8) || fread(n, 4, 4, f) != 4 || fread(s_muzzle, 4, 3, f) != 3) goto done;
    if (!n[0] || n[0] > 100000 || !n[1] || n[1] > 300000 || !n[2] || n[2] > 2048 || !n[3] || n[3] > 2048) goto done;
    v = malloc(n[0] * 32); ix = malloc(n[1] * 4); px = malloc((size_t)n[2] * n[3] * 4);
    if (!v || !ix || !px || fread(v, 32, n[0], f) != n[0] || fread(ix, 4, n[1], f) != n[1] || fread(px, 4, (size_t)n[2] * n[3], f) != (size_t)n[2] * n[3]) goto done;
    for (uint32_t i = 0; i < n[1]; i++) if (ix[i] >= n[0]) goto done;
    p_glGenVertexArrays(1, &s_gvao); p_glBindVertexArray(s_gvao);
    p_glGenBuffers(1, &s_gvbo); p_glBindBuffer(GL_ARRAY_BUFFER, s_gvbo); p_glBufferData(GL_ARRAY_BUFFER, n[0] * 32, v, GL_STATIC_DRAW);
    p_glGenBuffers(1, &s_gibo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_gibo); p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, n[1] * 4, ix, GL_STATIC_DRAW);
    for (int i = 0; i < 3; i++) { p_glEnableVertexAttribArray(i); p_glVertexAttribPointer(i, i == 2 ? 2 : 3, GL_FLOAT, GL_FALSE, 32, (void *)(size_t)(12 * i)); }
    p_glBindVertexArray(0);
    glGenTextures(1, &s_gun_tex); glBindTexture(GL_TEXTURE_2D, s_gun_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8_ALPHA8, n[2], n[3], 0, GL_RGBA, GL_UNSIGNED_BYTE, px); p_glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    s_gun_n = (int)n[1]; ok = 1;
done:
    fclose(f); free(v); free(ix); free(px);
    return ok ? 1 : fail("pistol model unreadable");
}
API void tcvr_muzzle(float o[3]) { memcpy(o, s_muzzle, 12); }

API int tcvr_init(int w, int h, const char *gun) {
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = DefWindowProcA; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "tcvr"; wc.style = CS_OWNDC;
    RegisterClassA(&wc);
    s_wnd = CreateWindowA("tcvr", "Time Crisis VR viewer", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, NULL, NULL, wc.hInstance, NULL);
    s_dc = GetDC(s_wnd);
    PIXELFORMATDESCRIPTOR pf = { sizeof pf, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32 };
    if (!SetPixelFormat(s_dc, ChoosePixelFormat(s_dc, &pf), &pf)) return fail("pixel format");
    HGLRC tmp = wglCreateContext(s_dc); wglMakeCurrent(s_dc, tmp);
    PFNWGLCREATECONTEXTATTRIBSARBPROC mk = (void *)wglGetProcAddress("wglCreateContextAttribsARB");
    const int at[] = { WGL_CONTEXT_MAJOR_VERSION_ARB, 4, WGL_CONTEXT_MINOR_VERSION_ARB, 3, WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB, 0 };
    s_rc = mk ? mk(s_dc, NULL, at) : NULL;
    if (!s_rc || !wglMakeCurrent(s_dc, s_rc)) return fail("OpenGL 4.3 is not available");
    wglDeleteContext(tmp);
#define X(t,n) if (!(p_##n = (t)wglGetProcAddress(#n))) return fail("OpenGL function missing: " #n);
    GLF(X)
#undef X
    PFNWGLSWAPINTERVALEXTPROC si = (void *)wglGetProcAddress("wglSwapIntervalEXT"); if (si) si(0);
    if (!(s_prog = program(VS, FS)) || !(s_gun_prog = program(GUN_VS, GUN_FS)) || !(s_flat_prog = program(FLAT_VS, FLAT_FS))) return 0;
    u_mvp = p_glGetUniformLocation(s_prog, "u_mvp"); u_full = p_glGetUniformLocation(s_prog, "u_full");
    u_filter = p_glGetUniformLocation(s_prog, "u_filter"); u_pass = p_glGetUniformLocation(s_prog, "u_pass");
    u_side = p_glGetUniformLocation(s_prog, "u_side");  u_frame = p_glGetUniformLocation(s_prog, "u_frame"); u_cam = p_glGetUniformLocation(s_prog, "u_cam");
    ug_mvp = p_glGetUniformLocation(s_gun_prog, "u_mvp"); ug_mv = p_glGetUniformLocation(s_gun_prog, "u_mv");
    uf_mvp = p_glGetUniformLocation(s_flat_prog, "u_mvp"); uf_col = p_glGetUniformLocation(s_flat_prog, "u_col"); uf_use = p_glGetUniformLocation(s_flat_prog, "u_use");
    s_vtx = malloc(VRS_MAX_TRIS * 6 * sizeof *s_vtx); s_now = malloc(VRS_MAX_TRIS * 3 * sizeof *s_now); s_batch = malloc((VRS_MAX_TRIS + 1) * sizeof *s_batch);
    if (!s_vtx || !s_now || !s_batch) return fail("out of memory");
    p_glGenVertexArrays(1, &s_vao); p_glBindVertexArray(s_vao); p_glGenBuffers(1, &s_vbo); p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    const GLsizei st = sizeof(Vtx);
    for (int i = 0; i < 6; i++) p_glEnableVertexAttribArray(i);
    p_glVertexAttribPointer(0, 3, GL_FLOAT, 0, st, (void *)offsetof(Vtx, p)); p_glVertexAttribPointer(1, 2, GL_FLOAT, 0, st, (void *)offsetof(Vtx, u));
    p_glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, 0, st, (void *)offsetof(Vtx, rgb)); p_glVertexAttribIPointer(3, 4, GL_SHORT, st, (void *)offsetof(Vtx, tp));
    p_glEnableVertexAttribArray(6); p_glVertexAttribPointer(6, 1, GL_FLOAT, 0, st, (void *)offsetof(Vtx, w));
    p_glVertexAttribIPointer(4, 4, GL_SHORT, st, (void *)offsetof(Vtx, lim)); p_glVertexAttribIPointer(5, 2, GL_UNSIGNED_INT, st, (void *)offsetof(Vtx, twin));
    p_glGenVertexArrays(1, &s_fvao); p_glBindVertexArray(s_fvao); p_glGenBuffers(1, &s_fvbo); p_glBindBuffer(GL_ARRAY_BUFFER, s_fvbo);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1);
    p_glVertexAttribPointer(0, 3, GL_FLOAT, 0, 20, (void *)0); p_glVertexAttribPointer(1, 2, GL_FLOAT, 0, 20, (void *)12);
    p_glBindVertexArray(0);
    glGenTextures(1, &s_vram_tex); glBindTexture(GL_TEXTURE_2D, s_vram_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R16UI, VRS_VRAM_W, VRS_VRAM_H, 0, GL_RED_INTEGER, GL_UNSIGNED_SHORT, NULL);
    GLuint *tx[2] = { &s_movie_tex, &s_panel_tex };
    for (int i = 0; i < 2; i++) {
        glGenTextures(1, tx[i]); glBindTexture(GL_TEXTURE_2D, *tx[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    if (!load_gun(gun) || !tcvr_size(w, h)) return 0;
    while (glGetError()) {}
    return 1;
}
API unsigned tcvr_eye(int i) { return s_eye_tex[i]; }

/* The options panel: rows of "left\tright", the chosen one lit. */
API void tcvr_panel(const wchar_t *title, const wchar_t *rows, int chosen, const wchar_t *foot) {
    enum { W = 1024, H = 1024 };
    static HDC dc; static HBITMAP bm; static uint32_t *px; static HFONT big, mid, small_;
    if (!dc) {
        BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB } };
        dc = CreateCompatibleDC(NULL); bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0); SelectObject(dc, bm);
        big = CreateFontW(-58, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
        mid = CreateFontW(-40, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
        small_ = CreateFontW(-29, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
        SetBkMode(dc, TRANSPARENT);
    }
    RECT r = { 0, 0, W, H }; HBRUSH b = CreateSolidBrush(RGB(16, 20, 30)); FillRect(dc, &r, b); DeleteObject(b);
    SelectObject(dc, big); SetTextColor(dc, RGB(255, 255, 255)); r = (RECT){ 50, 26, W - 50, 110 }; DrawTextW(dc, title, -1, &r, DT_LEFT | DT_SINGLELINE);
    SelectObject(dc, mid);
    int y = 118, i = 0, lines = 0;
    for (const wchar_t *s = rows; *s; s++) lines += *s == L'\n';
    const int step = lines > 12 ? (H - 118 - 96) / lines : 62;    /* all of them, and the foot */
    for (const wchar_t *s = rows; *s; i++, y += step) {
        const wchar_t *e = wcschr(s, L'\n'), *t = wcschr(s, L'\t'); if (!e) e = s + wcslen(s);
        if (i == chosen) { RECT q = { 30, y + 29 - step / 2, W - 30, y + 29 + step / 2 }; b = CreateSolidBrush(RGB(190, 40, 40)); FillRect(dc, &q, b); DeleteObject(b); }
        SetTextColor(dc, i == chosen ? RGB(255, 255, 255) : RGB(190, 200, 215));
        r = (RECT){ 50, y, W - 50, y + 58 }; DrawTextW(dc, s, (int)((t && t < e ? t : e) - s), &r, DT_LEFT | DT_SINGLELINE);
        if (t && t < e) DrawTextW(dc, t + 1, (int)(e - t - 1), &r, DT_RIGHT | DT_SINGLELINE);
        s = *e ? e + 1 : e;
    }
    SelectObject(dc, small_); SetTextColor(dc, RGB(150, 165, 185)); r = (RECT){ 50, y + 12, W - 50, H - 6 }; DrawTextW(dc, foot, -1, &r, DT_LEFT | DT_WORDBREAK);
    GdiFlush();
    for (int k = 0; k < W * H; k++) px[k] |= 0xff000000u;
    glBindTexture(GL_TEXTURE_2D, s_panel_tex); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_BGRA, GL_UNSIGNED_BYTE, px);
}

static void quad(const float *mvp, const V3 c[4], GLuint tex, float r, float g, float b, float a) {
    const float v[] = { c[0].x, c[0].y, c[0].z, 0, 0, c[1].x, c[1].y, c[1].z, 1, 0, c[2].x, c[2].y, c[2].z, 0, 1, c[3].x, c[3].y, c[3].z, 1, 1 };
    p_glUseProgram(s_flat_prog); p_glUniformMatrix4fv(uf_mvp, 1, GL_FALSE, mvp); p_glUniform4f(uf_col, r, g, b, a); p_glUniform1i(uf_use, tex != 0);
    if (tex) glBindTexture(GL_TEXTURE_2D, tex);
    p_glBindVertexArray(s_fvao); p_glBindBuffer(GL_ARRAY_BUFFER, s_fvbo); p_glBufferData(GL_ARRAY_BUFFER, sizeof v, v, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* Draws both eyes of what tcvr_update built. */
API int tcvr_render(const Params *p) {
    const Frame *f = s_busy >= 0 ? &s_f[s_busy] : NULL;
    p_glActiveTexture(GL_TEXTURE0);
    glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST); glDisable(GL_FRAMEBUFFER_SRGB);
    static uint32_t have = 0;
    if ((s_mode == 1 || s_mode == 2) && f && f->f.frame != have) {
        have = f->f.frame; glBindTexture(GL_TEXTURE_2D, s_vram_tex); glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, VRS_VRAM_W, VRS_VRAM_H, GL_RED_INTEGER, GL_UNSIGNED_SHORT, f->vram);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }
    if (s_mode == 3 && s_shm->flat != s_movie_seen) {
        s_movie_seen = s_shm->flat; s_movie_w = s_shm->flat_w; s_movie_h = s_shm->flat_h;
        if (s_movie_w > 0 && s_movie_h > 0 && (size_t)s_movie_w * s_movie_h * 4 <= VRS_FLAT_BYTES) {
            glBindTexture(GL_TEXTURE_2D, s_movie_tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, s_movie_w, s_movie_h, 0, GL_BGRA, GL_UNSIGNED_BYTE, (uint8_t *)s_shm + VRS_FLAT_OFFSET);
        } else s_movie_w = 0;
    }
    if (s_nv) { p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo); p_glBufferData(GL_ARRAY_BUFFER, s_nv * sizeof(Vtx), s_vtx, GL_STREAM_DRAW); }
    for (int e = 0; e < 2; e++) {
        float vp[16], m[16], mv[16]; mat_mul(vp, p->proj[e], p->view[e]);
        p_glBindFramebuffer(GL_FRAMEBUFFER, s_ms_fbo); glViewport(0, 0, s_w, s_h); glEnable(GL_MULTISAMPLE);
        const uint32_t cc = s_mode == 1 && f ? f->f.clear_rgb : 0;
        glClearColor((cc & 255) / 255.f, (cc >> 8 & 255) / 255.f, (cc >> 16 & 255) / 255.f, 1); glDepthMask(GL_TRUE);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDisable(GL_DEPTH_TEST);           /* the game sorts its own polygons, far to near */
        if (s_nv) {
            p_glUseProgram(s_prog); p_glUniformMatrix4fv(u_mvp, 1, GL_FALSE, vp); p_glUniform1i(u_filter, p->filter);
            glBindTexture(GL_TEXTURE_2D, s_vram_tex); p_glBindVertexArray(s_vao); glEnable(GL_BLEND);
            p_glUniform1i(u_side, 0); p_glUniform3f(u_cam, s_tan[0], s_tan[1], p->view_dist);
            glDepthFunc(GL_LEQUAL); glFrontFace(GL_CW); glCullFace(GL_BACK);
            if (s_mode == 2) {              /* a flat screen has edges */
                for (int i = 0; i < 4; i++) glEnable(GL_CLIP_DISTANCE0 + i);
                p_glUniform4f(u_frame, p->screen_width * .5f, p->screen_y - p->screen_width * .375f, p->screen_y + p->screen_width * .375f, 0);
            }
            int stage = 0;                  /* 1 in the added scenery, 2 past it */
            for (int i = 0; i < s_nb; i++) {
                const int kind = s_batch[i].kind, ex = s_batch[i].extra;
                if (kind == K_ADD) {
                    if (!stage) { stage = 1; glEnable(GL_DEPTH_TEST); glEnable(GL_CULL_FACE); glEnable(GL_POLYGON_OFFSET_FILL); }
                    glDepthMask(ex & 2 ? GL_FALSE : GL_TRUE); glPolygonOffset(ex ? -1.f : 0.f, ex ? -8.f : 0.f);
                } else {
                    if (stage == 1) {
                        /* Now only their depth, and only beside the game's own picture: there
                           they hide what is behind them; inside it the game knows best. */
                        stage = 2;
                        glDepthMask(GL_TRUE); glClear(GL_DEPTH_BUFFER_BIT); glPolygonOffset(0, 0);
                        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE); p_glUniform1i(u_side, 1); p_glUniform1i(u_full, 0); p_glUniform1i(u_pass, 0);
                        for (int k = 0; k < i; k++) if (s_batch[k].kind == K_ADD && !(s_batch[k].extra & 2)) glDrawArrays(GL_TRIANGLES, s_batch[k].first, s_batch[k].count);
                        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE); p_glUniform1i(u_side, 0);
                        glDisable(GL_CULL_FACE); glDepthMask(GL_FALSE); glPolygonOffset(-2.f, -16.f);
                    }
                    if (kind == K_WORLD && stage == 2) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
                }
                p_glUniform1i(u_full, kind == K_FULL);
                p_glBlendEquation(GL_FUNC_ADD); glBlendFunc(GL_ONE, GL_SRC1_COLOR);
                p_glUniform1i(u_pass, s_batch[i].mode2 ? 1 : 0); glDrawArrays(GL_TRIANGLES, s_batch[i].first, s_batch[i].count);
                if (s_batch[i].mode2) {
                    p_glBlendEquation(GL_FUNC_REVERSE_SUBTRACT); glBlendFunc(GL_ONE, GL_ONE); p_glUniform1i(u_pass, 2);
                    glDrawArrays(GL_TRIANGLES, s_batch[i].first, s_batch[i].count);
                    p_glBlendEquation(GL_FUNC_ADD);
                }
            }
            for (int i = 0; i < 4; i++) glDisable(GL_CLIP_DISTANCE0 + i);
            glDisable(GL_CULL_FACE); glDisable(GL_POLYGON_OFFSET_FILL); glDisable(GL_DEPTH_TEST); glDepthMask(GL_TRUE); glFrontFace(GL_CCW);
        }
        glDisable(GL_BLEND);
        if (s_mode == 3 && s_movie_w > 0) {
            const float w = p->screen_width * .5f, h = w * .75f, y = p->screen_y, z = -p->screen_dist;
            const V3 c[4] = { v3(-w, y + h, z), v3(w, y + h, z), v3(-w, y - h, z), v3(w, y - h, z) };
            quad(vp, c, s_movie_tex, 1, 1, 1, 1);
        }
        if (p->fade > 0) {
            static const float id[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
            const V3 c[4] = { v3(-1, -1, 0), v3(1, -1, 0), v3(-1, 1, 0), v3(1, 1, 0) };
            glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); quad(id, c, 0, 0, 0, 0, p->fade); glDisable(GL_BLEND);
        }
        if (p->panel_visible) {
            const V3 c[4] = { v3(-.5f, .5f, 0), v3(.5f, .5f, 0), v3(-.5f, -.5f, 0), v3(.5f, -.5f, 0) };
            mat_mul(m, vp, p->panel); quad(m, c, s_panel_tex, 1, 1, 1, 1);
        }
        if (p->laser || p->laser_hit) {
            /* A ribbon turned towards the eye, and a dot where it lands. */
            const float *w = p->view[e];
            const V3 eye = v3(-(w[0] * w[12] + w[1] * w[13] + w[2] * w[14]), -(w[4] * w[12] + w[5] * w[13] + w[6] * w[14]), -(w[8] * w[12] + w[9] * w[13] + w[10] * w[14]));
            const V3 a = v3(p->laser_from[0], p->laser_from[1], p->laser_from[2]), b = v3(p->laser_to[0], p->laser_to[1], p->laser_to[2]);
            glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            if (p->laser) {
                const V3 d = norm(sub(b, a)), sa = norm(cross(d, sub(eye, a))), sb = norm(cross(d, sub(eye, b)));
                const float wa = .0012f, wb = fmaxf(.0012f, .0012f * sqrtf(dot(sub(b, eye), sub(b, eye))));
                const V3 c[4] = { sub(a, mul(sa, wa)), add(a, mul(sa, wa)), sub(b, mul(sb, wb)), add(b, mul(sb, wb)) };
                quad(vp, c, 0, 1, .12f, .08f, .55f);
            }
            if (p->laser && p->laser_hit) {
                const float r = .006f * sqrtf(dot(sub(b, eye), sub(b, eye)));
                const V3 x = v3(w[0] * r, w[4] * r, w[8] * r), y = v3(w[1] * r, w[5] * r, w[9] * r);
                const V3 c[4] = { sub(b, x), add(b, y), sub(b, y), add(b, x) };
                quad(vp, c, 0, 1, .2f, .15f, .95f);
            }
            glDisable(GL_BLEND);
        }
        if (p->gun_visible) {
            const float k = p->recoil < 0 ? 0 : p->recoil > 1 ? 1 : p->recoil, s = sinf(.09f * k), c = cosf(.09f * k);
            const float kick[16] = { 1, 0, 0, 0, 0, c, s, 0, 0, -s, c, 0, 0, 0, .014f * k, 1 };
            glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL); glClear(GL_DEPTH_BUFFER_BIT);
            mat_mul(m, p->gun, kick); mat_mul(mv, p->view[e], m); mat_mul(m, p->proj[e], mv);
            p_glUseProgram(s_gun_prog); p_glUniformMatrix4fv(ug_mv, 1, GL_FALSE, mv); p_glUniformMatrix4fv(ug_mvp, 1, GL_FALSE, m);
            glBindTexture(GL_TEXTURE_2D, s_gun_tex); p_glBindVertexArray(s_gvao); glDrawElements(GL_TRIANGLES, s_gun_n, GL_UNSIGNED_INT, NULL);
            glDisable(GL_DEPTH_TEST);
        }
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, s_ms_fbo); p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_eye_fbo[e]);
        p_glBlitFramebuffer(0, 0, s_w, s_h, 0, 0, s_w, s_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0); p_glBindVertexArray(0);
    MSG msg; while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&msg);
    return (int)glGetError();
}
API void tcvr_flush(void) { glFlush(); }
/* One eye's pixels, RGBA, bottom row first (tests and screenshots). */
API void tcvr_read(int e, void *px) {
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER, s_eye_fbo[e]); glReadPixels(0, 0, s_w, s_h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
}
/* frame, triangles with depth, projection distance, frames in all, frames with motion, fit ms, period s, mode */
API void tcvr_stats(double o[8]) {
    const Frame *f = s_busy >= 0 ? &s_f[s_busy] : NULL;
    o[0] = f ? f->f.frame : 0; o[1] = f ? f->nworld : 0; o[2] = f ? f->h : 0; o[3] = s_stat.frames; o[4] = s_stat.moved;
    o[5] = s_stat.fit_ms; o[6] = s_stat.period; o[7] = s_mode;
}
API const char *tcvr_why(void) { return s_stat.why; }
API void tcvr_close(void) {
    s_quit = 1; if (s_thread) WaitForSingleObject(s_thread, 2000);
    if (s_shm) { s_shm->enable = 0; s_shm->pause = 0; s_shm->gun_on = 0; }
    if (s_rc) { wglMakeCurrent(NULL, NULL); wglDeleteContext(s_rc); }
    if (s_wnd) DestroyWindow(s_wnd);
}
