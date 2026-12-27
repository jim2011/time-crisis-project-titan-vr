/* gl_vr_scene.inc -- hands each game frame's 3D scene to the VR viewer.
 *
 * Included by gpu_gl_renderer.c. Needs a PSX_PGXP build with the render thread
 * and frame generation on: it copies what the frame-generation recorder sees
 * (fg_capture), so one list here is one game frame. Off, at no cost, unless a
 * viewer keeps its heartbeat going. Nothing here changes what the game draws. */
#include "vr_scene.h"
#include "cpu_state.h"
#include "savestate.h"
#include "pgxp.h"
extern int (*g_psx_projection_command)(struct CPUState *, uint32_t);   /* gte.cpp */
static int vrs_projection(struct CPUState *cpu, uint32_t cmd);
#define VRS_RA_SCENERY  0x80010478u        /* the stage itself */

static struct {
    VrsHeader *shm;
    uint32_t foe;            /* the enemy last looked at */
    int tried;
    _Atomic int on;
    uint32_t beat;
    uint64_t beat_ms;
    int saved_geometry, culling;
    VrsTri *tri;             /* the frame being drawn, absolute coordinates */
    int (*area)[4];
    uint32_t n;
    uint32_t clear_rgb;
    int pause_held;          /* emulation thread */
    uint32_t pause_beat;
    uint64_t pause_beat_ms;
} s_vrs;

static int vrs_wanted(void) { return atomic_load_explicit(&s_vrs.on, memory_order_relaxed); }

static void vrs_open(void) {
    if (s_vrs.tried) return;
    s_vrs.tried = 1;
#if defined(_WIN32) && defined(PSX_PGXP) && PSX_PGXP
    HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                  (DWORD)VRS_TOTAL_BYTES, vrs_name());
    if (!h) return;
    VrsHeader *m = (VrsHeader *)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, VRS_TOTAL_BYTES);
    if (!m) { CloseHandle(h); return; }
    s_vrs.tri = (VrsTri *)malloc(VRS_MAX_TRIS * sizeof(VrsTri));
    s_vrs.area = malloc(VRS_MAX_TRIS * sizeof *s_vrs.area);
    if (!s_vrs.tri || !s_vrs.area) return;
    m->version = VRS_VERSION; m->total_bytes = (uint32_t)VRS_TOTAL_BYTES;
    m->slot_bytes = (uint32_t)VRS_SLOT_BYTES; m->pid = (uint32_t)GetCurrentProcessId();
    m->flat = 0; m->paused = 0;
    s_vrs.beat = m->heartbeat;
    __atomic_store_n(&m->magic, VRS_MAGIC, __ATOMIC_RELEASE);
    s_vrs.shm = m;
#endif
}

static int64_t vrs_qpc(void) {
#if defined(_WIN32)
    LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart;
#else
    return 0;
#endif
}

/* Once per present (render thread, or whichever thread owns the context). */
static void vrs_poll(void) {
    vrs_open();
    VrsHeader *m = s_vrs.shm;
    if (!m) return;
    const uint64_t now = SDL_GetTicks();
    const uint32_t beat = __atomic_load_n(&m->heartbeat, __ATOMIC_ACQUIRE);
    if (beat != s_vrs.beat) { s_vrs.beat = beat; s_vrs.beat_ms = now; }
    const int want = s_vrs.beat_ms && now - s_vrs.beat_ms < 2000 && m->enable;
    if (want && !g_psx_projection_command) g_psx_projection_command = vrs_projection;   /* loading a state clears it */
    /* The game drops faces whose corners, in whole pixels, are in a line or the wrong
     * way round. Through the wider lens that took parts off distant soldiers. */
    if (want && !pgxp_culling()) { pgxp_set_culling(1); s_vrs.culling = 1; }
    if (want == vrs_wanted()) return;
    if (!want && s_vrs.culling) { pgxp_set_culling(0); s_vrs.culling = 0; }
    if (want) {
        s_vrs.saved_geometry = gte_geometry_correction_enabled();
        s_vrs.n = 0;
    }
    atomic_store(&s_vrs.on, want);
    if (want) { if (!s_vrs.saved_geometry) eye_geometry_request(1); }
    else if (!s_eye.on) eye_geometry_request(s_vrs.saved_geometry);
    pgxp_render_wanted_update();
    fprintf(stdout, "psxrecomp: VR scene %s\n", want ? "on" : "off");
}

static void vrs_texture(VrsTri *t, int tp, int cx, int cy, int raw, const int lim[4]) {
    t->tpage[0] = (int16_t)((tp & 15) * 64); t->tpage[1] = (int16_t)(((tp >> 4) & 1) * 256);
    t->clut[0] = (int16_t)cx; t->clut[1] = (int16_t)cy;
    const int d = (tp >> 7) & 3;
    t->depth = (uint8_t)(d > 2 ? 2 : d);
    t->raw = raw ? 1 : 0;
    t->twin = (uint32_t)(s_tw_mask_x | (s_tw_mask_y << 5) | (s_tw_off_x << 10) | (s_tw_off_y << 15));
    for (int i = 0; i < 4; i++) t->limits[i] = (int16_t)lim[i];
}

/* ---- the game's memory ---- */
#define VRS_GP 0x8007D1C0u
extern uint8_t *g_psx_ram;
static uint32_t vrs_w(uint32_t a) { uint32_t v; memcpy(&v, g_psx_ram + (a & 0x1FFFFCu), 4); return v; }
static uint32_t vrs_hu(uint32_t a) { uint16_t v; memcpy(&v, g_psx_ram + (a & 0x1FFFFEu), 2); return v; }
/* What the game is doing: 0 title and menus, 1 to 5 a stage, 6 the opening film. */
#define VRS_SCENE   0x8007D774u
#define VRS_CREDITS 0x8007D408u          /* byte: continues left */
static int vrs_film(void) { return g_psx_ram && vrs_w(VRS_SCENE) == 6u; }
static int vrs_in_ram(uint32_t a) { return (a >> 24) == 0x80 && (a & 0xFFFFFFu) >= 0x10000u && (a & 0xFFFFFFu) < 0x1FF000u && !(a & 3); }

/* ---- the whole stage area ----
 *
 * The stage is stored as up to about a hundred pieces, and for each place on
 * the camera's path the game draws only the few its narrow lens can see. All of
 * them are in memory, so each frame carries every face, and vrs_publish adds
 * the ones the game did not draw.
 *
 * Area (gp+1184): +4 pieces, +24 piece table (128 bytes each), +28 vertices
 * (16 bytes each), +32 faces. Piece: +0 flags (1 = its faces are listed by
 * offset; such pieces only repeat faces of the others), +4 faces, +10 how many.
 * Faces: two layers (details, then surfaces) of eight lists, each a count and
 * then that many of one PS1 polygon type. */
#define VRS_MAX_FACES 9000u
#define VRS_SNAPS     8u
typedef struct {
    uint32_t vid[4];
    int16_t  v[4][3];
    uint32_t rgb[4];
    uint32_t uv[4];          /* uv[0] >> 16 palette, uv[1] >> 16 texture page */
    uint8_t  n, tex, layer;
} VrsFace;
typedef struct { int32_t r[3][3], tr[3]; float h; } VrsCam;
#define VRS_MAX_SKY 1000u
typedef struct {
    uint32_t nface;
    _Atomic uint32_t nsky;
    VrsCam   cam, skycam;
    VrsFace  face[VRS_MAX_FACES], sky[VRS_MAX_SKY];
} VrsSnap;
static VrsSnap *s_vsnap;                 /* ring: written by the emulation thread */
static _Atomic uint32_t s_vsnap_n;       /* how many were ever written */

static uint32_t vrs_vertex_id(uint32_t ra, const int16_t v[3]) {      /* as gte.cpp fgsrc_note */
    uint32_t h = 2166136261u;
    const uint32_t w[4] = { ra & 0x1FFFFFFFu, (uint16_t)v[0], (uint16_t)v[1], (uint16_t)v[2] };
    for (int i = 0; i < 4; i++) for (int k = 0; k < 4; k++) h = (h ^ ((w[i] >> (8 * k)) & 0xFFu)) * 16777619u;
    return h ? h : 1;
}

static void vrs_camera(const struct CPUState *cpu, VrsCam *o) {
    const uint32_t *c = cpu->gte_ctrl;
    const int16_t m[9] = { (int16_t)c[0], (int16_t)(c[0] >> 16), (int16_t)c[1], (int16_t)(c[1] >> 16), (int16_t)c[2],
                           (int16_t)(c[2] >> 16), (int16_t)c[3], (int16_t)(c[3] >> 16), (int16_t)c[4] };
    for (int i = 0; i < 9; i++) o->r[i / 3][i % 3] = m[i];
    for (int i = 0; i < 3; i++) o->tr[i] = (int32_t)c[5 + i];
    o->h = (float)(c[26] & 0xFFFFu);
}

/* Eight lists of faces from *at. Corners are numbers of vertices, step bytes
 * apart, counted in units of unit. Returns 0 when it is not what this expects. */
static int vrs_faces(uint32_t *at, uint32_t verts, uint32_t nv, uint32_t step, uint32_t unit, uint32_t ra, int layer,
                     VrsFace *face, uint32_t *count, uint32_t max) {
    static const struct { uint8_t size, n, tex, shaded; } T[8] = {
        { 44, 4, 1, 1 }, { 36, 3, 1, 1 }, { 32, 4, 1, 0 }, { 28, 3, 1, 0 },
        { 28, 4, 0, 1 }, { 24, 3, 0, 1 }, { 16, 4, 0, 0 }, { 16, 3, 0, 0 } };
    uint32_t a = *at, n = *count;
    for (int k = 0; k < 8; k++) {
        if (!vrs_in_ram(a)) return 0;
        const uint32_t c = vrs_w(a); a += 4;
        if (c > max || n + c > max) return 0;
        for (uint32_t j = 0; j < c; j++, a += T[k].size) {
            if (!vrs_in_ram(a)) return 0;
            const uint32_t w0 = vrs_w(a), w1 = vrs_w(a + 4);
            const uint32_t ix[4] = { w0 & 0xFFFFu, T[k].n == 4 ? w0 >> 16 : w1 & 0xFFFFu, T[k].n == 4 ? w1 & 0xFFFFu : w0 >> 16, w1 >> 16 };
            VrsFace *f = &face[n];
            f->n = T[k].n; f->tex = T[k].tex; f->layer = (uint8_t)layer;
            uint32_t q = a + 16, bad = 0;
            f->rgb[0] = vrs_w(a + 8);
            for (int v = 0; v < f->n; v++) {
                if (ix[v] / unit >= nv) { bad = 1; break; }
                const uint32_t p = verts + step * (ix[v] / unit);
                for (int x = 0; x < 3; x++) f->v[v][x] = (int16_t)vrs_hu(p + 2 * (uint32_t)x);
                f->vid[v] = vrs_vertex_id(ra, f->v[v]);
                if (v) { f->rgb[v] = f->rgb[0]; if (T[k].shaded) { f->rgb[v] = vrs_w(q); q += 4; } }
                if (f->tex) { f->uv[v] = vrs_w(q); q += 4; }
            }
            if (!bad) n++;
        }
    }
    *at = a; *count = n;
    return 1;
}

/* The camera now loaded is the one the scenery is about to be drawn with. */
static void vrs_snapshot(const struct CPUState *cpu) {
    if (!s_vsnap && !(s_vsnap = calloc(VRS_SNAPS, sizeof *s_vsnap))) return;
    const uint32_t area = vrs_w(VRS_GP + 1184);
    if (!vrs_in_ram(area)) return;
    const uint32_t np = vrs_w(area + 4), pieces = vrs_w(area + 24), verts = vrs_w(area + 28), end = vrs_w(area + 36);
    if (!np || np > 512 || !vrs_in_ram(pieces) || !vrs_in_ram(verts) || !vrs_in_ram(end) || verts <= pieces || end <= verts) return;
    const uint32_t seq = atomic_load_explicit(&s_vsnap_n, memory_order_relaxed);
    VrsSnap *s = &s_vsnap[seq % VRS_SNAPS];
    vrs_camera(cpu, &s->cam);
    atomic_store(&s->nsky, 0);
    uint32_t n = 0;
    for (uint32_t i = 0; i < np; i++) {
        const uint32_t p = pieces + 128 * i;
        uint32_t a = vrs_w(p + 4);
        if (!vrs_in_ram(p) || (vrs_hu(p) & 1) || !vrs_hu(p + 10)) continue;
        for (int l = 0; l < 2; l++)
            if (!vrs_faces(&a, verts, (end - verts) / 16, 16, 1, VRS_RA_SCENERY, l, s->face, &n, VRS_MAX_FACES)) return;
    }
    s->nface = n;
    atomic_store_explicit(&s_vsnap_n, seq + 1, memory_order_release);
}

/* The sky, a model of its own around the camera, drawn right after the scenery:
 * +0 parts, +4 vertices (8 bytes each), +20 a word for each part
 * (vertices << 16 | flags), then its faces. */
#define VRS_SKY_OBJ  0x800B85B8u
#define VRS_RA_LIMB  0x000164BCu
#define VRS_RA_MODEL 0x800164BCu
/* The sky and sea stop some 27 degrees below the horizon, where the game never
 * looks. Carries the lowest strip on, level, to right below the camera, its
 * texture and colours mirrored each time so that no seam shows. */
static uint32_t vrs_close_sky(VrsFace *face, uint32_t n, uint32_t max) {
    int low = -32768;
    for (uint32_t i = 0; i < n; i++) for (int v = 0; v < face[i].n; v++) if (face[i].v[v][1] > low) low = face[i].v[v][1];
    if (low <= 0) return n;
    const uint32_t own = n;
    for (uint32_t i = 0; i < own; i++) {
        int rim[4], nr = 0;
        for (int v = 0; v < face[i].n; v++) if (face[i].v[v][1] == low) rim[nr++] = v;
        if (face[i].n != 4 || nr != 2 || (rim[0] ^ rim[1]) == 3) continue;     /* wants a side on the edge */
        const int over = 3 - (rim[0] ^ rim[1]);          /* from a corner on the edge to the one above it */
        static const float part[3] = { .6f, .28f, 0.f };
        uint32_t from = i;
        for (int k = 0; k < 3 && n < max; k++) {
            const VrsFace *f = &face[from]; VrsFace *g = &face[n];
            *g = *f;
            for (int c = 0; c < 2; c++) {
                const int e = rim[c], t = e ^ over;
                memcpy(g->v[t], f->v[e], sizeof g->v[t]);
                g->v[e][0] = (int16_t)lrintf((float)face[i].v[e][0] * part[k]);
                g->v[e][2] = (int16_t)lrintf((float)face[i].v[e][2] * part[k]);
                g->rgb[t] = (f->rgb[t] & 0xFF000000u) | (f->rgb[e] & 0xFFFFFFu); g->rgb[e] = (f->rgb[e] & 0xFF000000u) | (f->rgb[t] & 0xFFFFFFu);
                g->uv[t] = (f->uv[t] & 0xFFFF0000u) | (f->uv[e] & 0xFFFFu); g->uv[e] = (f->uv[e] & 0xFFFF0000u) | (f->uv[t] & 0xFFFFu);
            }
            for (int v = 0; v < 4; v++) g->vid[v] = vrs_vertex_id(VRS_RA_MODEL, g->v[v]);
            from = n++;
        }
    }
    return n;
}

static void vrs_snapshot_sky(const struct CPUState *cpu) {
    const uint32_t seq = atomic_load_explicit(&s_vsnap_n, memory_order_relaxed), m = vrs_w(cpu->gpr[4] + 76);
    if (!seq || !vrs_in_ram(m) || vrs_w(m) != 1) return;
    const uint32_t part = vrs_w(m + 20), verts = m + vrs_w(m + 4);
    uint32_t a = m + 24, n = 0;
    if ((part & 0xFFFFu) || !vrs_in_ram(verts)) return;
    VrsSnap *s = &s_vsnap[(seq - 1) % VRS_SNAPS];
    vrs_camera(cpu, &s->skycam);
    if (!vrs_faces(&a, verts, part >> 16, 8, 8, VRS_RA_MODEL, 1, s->sky, &n, VRS_MAX_SKY)) return;
    atomic_store_explicit(&s->nsky, vrs_close_sky(s->sky, n, VRS_MAX_SKY), memory_order_release);
}

static uint32_t vrs_tri_key(uint32_t a, uint32_t b, uint32_t c) {     /* whatever order the corners come in */
    const uint32_t k = (a ^ b ^ c) * 2654435761u ^ (a + b + c);
    return k ? k : 1;
}

enum { VRS_TAB = 1 << 16 };
static struct { uint32_t key, tri; } *s_vtab;       /* the frame's triangles by their corners */

/* Marks the faces the frame has. Returns how many, *fits = seen by this camera. */
static uint32_t vrs_mark(VrsTri *out, const VrsFace *face, uint32_t n, const VrsCam *cam, int mark, uint8_t *drawn, uint32_t *fits, const VrsTri **any) {
    uint32_t found = 0; *fits = 0;
    for (uint32_t i = 0; i < n; i++) {
        const VrsFace *f = &face[i];
        for (int k = 0; k < f->n - 2; k++) {
            const uint32_t key = vrs_tri_key(f->vid[k], f->vid[k + 1], f->vid[k + 2]);
            drawn[2 * i + (uint32_t)k] = 0;
            for (uint32_t h = key >> 16; s_vtab[h].key; h = (h + 1) & (VRS_TAB - 1)) {
                if (s_vtab[h].key != key) continue;
                VrsTri *t = &out[s_vtab[h].tri];
                drawn[2 * i + (uint32_t)k] = 1; t->kind |= (uint8_t)mark;
                *any = t; found++;
                for (int c = k; c < k + 3; c++) {
                    if (f->vid[c] != t->vid[0]) continue;
                    int ok = 1;
                    for (int x = 0; x < 3; x++) {
                        const int64_t g = ((int64_t)cam->tr[x] * 4096 + (int64_t)cam->r[x][0] * f->v[c][0] + (int64_t)cam->r[x][1] * f->v[c][1] + (int64_t)cam->r[x][2] * f->v[c][2]) >> 12;
                        if (fabsf((float)g - t->p[0][x]) > 2.f) ok = 0;
                    }
                    *fits += (uint32_t)ok; break;
                }
            }
        }
    }
    return found;
}

/* Adds the faces the frame does not have. PS1 order: of two faces at one depth
 * the later one is under the other. */
static uint32_t vrs_add(VrsTri *out, uint32_t n, const VrsFace *face, uint32_t nface, const VrsCam *cam, const VrsTri *like, int mark, const uint8_t *drawn) {
    for (uint32_t r = nface; r-- > 0;) {
        const VrsFace *f = &face[r];
        for (int k = 0; k < f->n - 2; k++) {
            if (drawn[2 * r + (uint32_t)k] || n >= VRS_MAX_TRIS) continue;
            VrsTri *t = &out[n++];
            memset(t, 0, sizeof *t);
            int us[3], vs[3], xs[3] = { 0 }, ys[3] = { 0 }, lim[4];
            for (int c = 0; c < 3; c++) {
                const int j = k ? (c == 2 ? 3 : 2 - c) : c;      /* the same way round as the first half */
                for (int x = 0; x < 3; x++)
                    t->p[c][x] = cam->tr[x] + (cam->r[x][0] * (float)f->v[j][0] + cam->r[x][1] * (float)f->v[j][1] + cam->r[x][2] * (float)f->v[j][2]) / 4096.f;
                t->vid[c] = f->vid[j]; t->h[c] = like->h[0];
                t->rgb[c][0] = (uint8_t)f->rgb[j]; t->rgb[c][1] = (uint8_t)(f->rgb[j] >> 8); t->rgb[c][2] = (uint8_t)(f->rgb[j] >> 16);
                us[c] = (int)(f->uv[j] & 255u); vs[c] = (int)(f->uv[j] >> 8 & 255u);
            }
            t->kind = (uint8_t)(3 | mark | (f->layer ? 0 : 32));
            memcpy(t->area, like->area, sizeof t->area); t->view = like->view;
            t->depth = 3; t->semi = f->rgb[0] >> 24 & 2 ? 0 : 255;
            if (f->tex) {
                const uint32_t cl = f->uv[0] >> 16, tp = f->uv[1] >> 16;
                psx_uv_tri_center_sample(xs, ys, us, vs, 1, lim);
                for (int c = 0; c < 3; c++) { t->u[c] = (float)us[c]; t->v[c] = (float)vs[c]; }
                vrs_texture(t, (int)tp, (int)(cl & 63u) * 16, (int)(cl >> 6 & 511u), (int)(f->rgb[0] >> 24 & 1u), lim);
                t->twin = 0;
                if (t->semi != 255) t->semi = (uint8_t)(tp >> 5 & 3u);
            }
        }
    }
    return n;
}

/* Completes the stage and the sky of a finished frame. Returns how many triangles it added. */
static void vrs_tell_camera(uint32_t slot, int which, const VrsCam *c) {
    for (int i = 0; i < 9; i++) s_vrs.shm->cam[slot].r[which][i] = (float)c->r[i / 3][i % 3] / 4096.f;
    for (int i = 0; i < 3; i++) s_vrs.shm->cam[slot].t[which][i] = (float)c->tr[i];
    s_vrs.shm->cam[slot].ok |= 1u << which;
}

static uint32_t vrs_complete(VrsTri *out, uint32_t n, uint32_t slot) {
    static uint8_t *drawn;
    const uint32_t have = atomic_load_explicit(&s_vsnap_n, memory_order_acquire);
    if (!have || (!s_vtab && !(s_vtab = malloc(VRS_TAB * sizeof *s_vtab))) || (!drawn && !(drawn = malloc(VRS_MAX_FACES * 2)))) return 0;
    memset(s_vtab, 0, VRS_TAB * sizeof *s_vtab);
    for (uint32_t i = 0; i < n; i++) {
        const VrsTri *t = &out[i];
        if (!t->vid[0] || !t->vid[1] || !t->vid[2]) continue;
        const uint32_t key = vrs_tri_key(t->vid[0], t->vid[1], t->vid[2]);
        uint32_t h = key >> 16;
        while (s_vtab[h].key) h = (h + 1) & (VRS_TAB - 1);
        s_vtab[h].key = key; s_vtab[h].tri = i;
    }
    for (uint32_t back = 1; back <= VRS_SNAPS - 2 && back <= have; back++) {
        const VrsSnap *s = &s_vsnap[(have - back) % VRS_SNAPS];
        const VrsTri *like = NULL; uint32_t fits;
        const uint32_t found = vrs_mark(out, s->face, s->nface, &s->cam, 16, drawn, &fits, &like);
        if (!found) return 0;                       /* a menu, or no scenery this time */
        if (fits * 10 < found * 8) continue;        /* another frame's camera */
        vrs_tell_camera(slot, 0, &s->cam);
        uint32_t m = vrs_add(out, n, s->face, s->nface, &s->cam, like, 16, drawn);
        const uint32_t nsky = atomic_load_explicit(&s->nsky, memory_order_acquire);
        if (nsky && vrs_mark(out, s->sky, nsky, &s->skycam, 64, drawn, &fits, &like)) vrs_tell_camera(slot, 1, &s->skycam), m = vrs_add(out, m, s->sky, nsky, &s->skycam, like, 64, drawn);
        return m - n;
    }
    return 0;
}

/* ---- the wide lens, and shots along the laser ----
 *
 * The headset sees far more than the game's narrow lens, so its drawing is asked
 * for through a wider one. Called just before every projection.
 *
 * A shot is tested on one frame, about ten after the trigger: the game projects
 * the hit boxes and looks which one covers the gun's position on the picture.
 * That only works for a player whose eye is the game's camera. So for those
 * projections alone the camera is moved into the pistol and turned so that the
 * laser runs through the gun's position: a box covers it exactly when the laser
 * passes through the box. The runtime puts the camera back after each one
 * (gte.cpp: a hook returning 1). Everything drawn keeps its own camera. */
#define VRS_ENEMIES     0x800B6378u        /* 12 of 288 bytes */
#define VRS_FLAGS       0x8007D4F8u
#define VRS_GUN         0x8007D530u        /* x, y on the picture; ffff = none */
#define VRS_GUN_DROP    0x8007D470u        /* added to y */
extern uint64_t s_frame_count;
extern void gte_set_fov_scale(int num, int den);
static struct { uint32_t shot; uint64_t frame; } s_vrs_shots[VRS_RAYS];

typedef struct { float o[3], d[3], g[3], reach, gx, gy; int solid; } VrsAim;

static int vrs_shot_ray(const struct CPUState *cpu, VrsAim *a) {
    const uint32_t gun = vrs_w(VRS_GUN);
    if ((gun & 0xFFFFu) == 0xFFFFu) return 0;
    const VrsRay *best = NULL; uint64_t when = 0;
    for (uint32_t i = 0; i < VRS_RAYS; i++) {      /* the newest one that had time to get here */
        const VrsRay *r = &s_vrs.shm->ray[i];
        if (!r->shot || r->shot != s_vrs_shots[i].shot) continue;
        const uint64_t age = s_frame_count - s_vrs_shots[i].frame;
        if (age > 40 || (best && (age < 4 || s_vrs_shots[i].frame < when))) continue;
        best = r; when = s_vrs_shots[i].frame; s_vrs.shm->seen[5] = (uint32_t)age;
    }
    if (!best) return 0;
    float l = 0;
    for (int i = 0; i < 3; i++) { a->o[i] = best->from[i]; a->d[i] = best->to[i] - best->from[i]; l += a->d[i] * a->d[i]; }
    l = sqrtf(l);
    if (!(l > 1.f)) return 0;
    a->reach = l; a->solid = best->solid != 0;
    const float h = (float)(cpu->gte_ctrl[26] & 0xFFFFu);
    if (h < 1) return 0;
    a->gx = (float)(gun & 0xFFFFu); a->gy = (float)((int16_t)(gun >> 16) + (int16_t)vrs_hu(VRS_GUN_DROP));
    a->g[0] = (a->gx - (int32_t)cpu->gte_ctrl[24] / 65536.f) / h; a->g[1] = (a->gy - (int32_t)cpu->gte_ctrl[25] / 65536.f) / h; a->g[2] = 1;
    const float gl = sqrtf(a->g[0] * a->g[0] + a->g[1] * a->g[1] + 1);
    for (int i = 0; i < 3; i++) { a->d[i] /= l; a->g[i] /= gl; }
    return 1;
}

static void vrs_get_camera(const struct CPUState *cpu, float m[9], float t[3]) {
    const uint32_t *c = cpu->gte_ctrl;
    const int16_t r[9] = { (int16_t)c[0], (int16_t)(c[0] >> 16), (int16_t)c[1], (int16_t)(c[1] >> 16), (int16_t)c[2],
                           (int16_t)(c[2] >> 16), (int16_t)c[3], (int16_t)(c[3] >> 16), (int16_t)c[4] };
    for (int i = 0; i < 9; i++) m[i] = r[i];
    for (int i = 0; i < 3; i++) t[i] = (float)(int32_t)c[5 + i];
}

static void vrs_set_camera(struct CPUState *cpu, const float m[9], const float t[3]) {
    int32_t r[9];
    for (int i = 0; i < 9; i++) { r[i] = (int32_t)lrintf(m[i]); r[i] = r[i] < -32768 ? -32768 : r[i] > 32767 ? 32767 : r[i]; }
    uint32_t *c = cpu->gte_ctrl;
#define PK(a, b) ((uint32_t)(uint16_t)(a) | (uint32_t)(uint16_t)(b) << 16)
    c[0] = PK(r[0], r[1]); c[1] = PK(r[2], r[3]); c[2] = PK(r[4], r[5]); c[3] = PK(r[6], r[7]);
    c[4] = (uint32_t)r[8];
#undef PK
    for (int i = 0; i < 3; i++) c[5 + i] = (uint32_t)(int32_t)lrintf(t[i]);
}

/* The camera in the pistol, the laser through the gun's position. */
static void vrs_look_along(struct CPUState *cpu, const VrsAim *a) {
    float m[9], t[3], q[9], n[9], u[3];
    vrs_get_camera(cpu, m, t);
    /* the shortest turn from d to g */
    const float *d = a->d, *g = a->g;
    const float x[3] = { d[1] * g[2] - d[2] * g[1], d[2] * g[0] - d[0] * g[2], d[0] * g[1] - d[1] * g[0] };
    const float c = d[0] * g[0] + d[1] * g[1] + d[2] * g[2];
    if (c < -.9999f) { const float half[9] = { -1, 0, 0, 0, 1, 0, 0, 0, -1 }; memcpy(q, half, sizeof q); }
    else {
        const float k = 1 / (1 + c);
        const float r[9] = { c + k * x[0] * x[0], k * x[0] * x[1] - x[2], k * x[0] * x[2] + x[1],
                             k * x[0] * x[1] + x[2], c + k * x[1] * x[1], k * x[1] * x[2] - x[0],
                             k * x[0] * x[2] - x[1], k * x[1] * x[2] + x[0], c + k * x[2] * x[2] };
        memcpy(q, r, sizeof q);
    }
    for (int i = 0; i < 3; i++) {
        u[i] = 0;
        for (int j = 0; j < 3; j++) {
            u[i] += q[3 * i + j] * (t[j] - a->o[j]);
            n[3 * i + j] = q[3 * i] * m[j] + q[3 * i + 1] * m[3 + j] + q[3 * i + 2] * m[6 + j];
        }
    }
    vrs_set_camera(cpu, n, u);
}

/* Distance from the laser of the point about to be projected; *along it. */
static float vrs_off_laser(const struct CPUState *cpu, const VrsAim *a, float *along, float at[3]) {
    float m[9], t[3], w[3], s = 0, o = 0;
    vrs_get_camera(cpu, m, t);
    const uint32_t *d = cpu->gte_data;
    const float v[3] = { (float)(int16_t)d[0], (float)(int16_t)(d[0] >> 16), (float)(int16_t)d[1] };
    for (int i = 0; i < 3; i++) {
        at[i] = t[i] + (m[3 * i] * v[0] + m[3 * i + 1] * v[1] + m[3 * i + 2] * v[2]) / 4096.f;
        w[i] = at[i] - a->o[i]; s += w[i] * a->d[i];
    }
    for (int i = 0; i < 3; i++) { const float e = w[i] - s * a->d[i]; o += e * e; }
    *along = s;
    return sqrtf(o);
}

/* Which of the game's tests a projection belongs to. Told by the routine that was
 * called, not by the caller: some stages test a soldier of their own from code
 * loaded with the stage (the lounge in stage 1: 0x800E2CFC). */
/* The burst on a hit. The game puts it at the joint of the limb that was hit, up to
 * 80 cm from the shot (0x8002789C writes the place, in camera space, and 0x80020AEC
 * makes the burst there soon after). Put it where the laser met the body instead. */
#define VRS_BURST 0x800CEC30u
static struct { VrsAim a; uint32_t was[3]; uint64_t frame; int on; } s_burst;

static void vrs_burst_look(uint32_t w[3]) { for (uint32_t i = 0; i < 3; i++) w[i] = vrs_w(VRS_BURST + 4 * i); }

/* Before a test: one unit off, so that the same place written again is noticed too. */
static void vrs_burst_arm(const VrsAim *a) {
    if (!s_burst.on || s_burst.frame != s_frame_count) {
        for (uint32_t i = 0; i < 3; i++) g_psx_ram[(VRS_BURST & 0x1FFFFFu) + 4 * i] ^= 1u;
        vrs_burst_look(s_burst.was);
    }
    s_burst.a = *a; s_burst.frame = s_frame_count; s_burst.on = 1;
}

/* The game may have made the burst already, from the place it wrote: move that one too.
 * Things in the air: 19 of 112 bytes, +0 in use (0x800), +4 place in the world * 256,
 * +92 their routine. 0x80020AEC places it by this matrix and camera. */
static void vrs_burst_move(const uint32_t old[3], const float to[3]) {
    float m[9], was[3], by[3];
    for (uint32_t i = 0; i < 9; i++) m[i] = (float)(int16_t)vrs_hu(0x800CA270u + 2 * i) / 4096.f;
    for (int i = 0; i < 3; i++) {
        was[i] = (float)((int32_t)vrs_w(0x800CA238u + 4 * (uint32_t)i) >> 11); by[i] = 0;
        for (int j = 0; j < 3; j++) { was[i] += m[3 * i + j] * (float)(int32_t)old[j]; by[i] += m[3 * i + j] * (to[j] - (float)(int32_t)old[j]); }
    }
    for (uint32_t k = 0; k < 19; k++) {
        const uint32_t o = 0x800B5B28u + 112u * k;
        if (!(vrs_hu(o) & 0x800u) || vrs_w(o + 92) != 0x80020C48u || vrs_w(o + 104) > 2) continue;
        int32_t at[3]; float d = 0;
        for (int i = 0; i < 3; i++) { at[i] = (int32_t)vrs_w(o + 4 + 4 * (uint32_t)i); d = fmaxf(d, fabsf((float)at[i] / 256.f - was[i])); }
        if (d > 60.f) continue;
        for (int i = 0; i < 3; i++) at[i] += (int32_t)lrintf(by[i] * 256.f);
        memcpy(g_psx_ram + ((o + 4) & 0x1FFFFFu), at, sizeof at);
    }
}

static void vrs_burst(void) {
    uint32_t w[3];
    if (!s_burst.on) return;
    if (s_frame_count > s_burst.frame + 8) { s_burst.on = 0; return; }
    vrs_burst_look(w);
    if (!memcmp(w, s_burst.was, sizeof w)) return;
    const VrsAim *a = &s_burst.a;
    float s = 0;
    for (int i = 0; i < 3; i++) s += ((float)(int32_t)w[i] - a->o[i]) * a->d[i];
    if (!a->solid && fabsf(a->reach - s) < 150.f) s = a->reach;      /* the body's surface, as aimed at */
    s -= 10.f;
    if (s > 0) {
        float to[3];
        for (int i = 0; i < 3; i++) {
            to[i] = a->o[i] + a->d[i] * s;
            const int32_t v = (int32_t)lrintf(to[i]);
            memcpy(g_psx_ram + ((VRS_BURST & 0x1FFFFFu) + 4u * (uint32_t)i), &v, 4);
        }
        vrs_burst_move(w, to);
    }
    vrs_burst_look(s_burst.was);         /* a nearer body may still take the hit */
}

enum { VRS_OTHER, VRS_PLACE, VRS_BODY, VRS_THING, VRS_FLYING };
static int vrs_what(uint32_t ra, uint32_t obj) {
    if (!vrs_in_ram(ra)) return VRS_OTHER;
    switch (vrs_w(ra - 8)) {                  /* the jal */
    case 0x0C000000u | (0x80015EC0u & 0xFFFFFFFu) >> 2: return obj == VRS_SKY_OBJ ? VRS_OTHER : VRS_PLACE;   /* place and size */
    case 0x0C000000u | (0x80017AB8u & 0xFFFFFFFu) >> 2: return VRS_BODY;    /* body boxes */
    case 0x0C000000u | (0x80017934u & 0xFFFFFFFu) >> 2: return VRS_THING;   /* a thing's box */
    case 0x0C000000u | (0x8001828Cu & 0xFFFFFFFu) >> 2: return VRS_FLYING;  /* things in the air */
    }
    return VRS_OTHER;
}

/* The points projected lately, found again by their exact depth. gte.cpp keeps them
 * by screen pixel, where a corner of a soldier can be taken for a point of the
 * sky or of a wall behind him that landed on the same pixel. Emulation thread only. */
#define VRS_PTS 65536u
typedef struct { uint32_t seq, prev, id, ra; uint64_t frame; int32_t p[3], h; float x, y; uint32_t limb; } VrsPt;
static VrsPt    *s_vpt;
static uint32_t  s_vpt_head[16384], s_vpt_seq;
static uint32_t  s_vpt_obj;                /* whose model 0x80015EC0 is drawing */

/* Every limb's place in the picture before, so that its motion is known and not guessed. */
typedef struct { uint32_t obj, limb, call, motion; uint64_t frame; VrsCam at; } VrsLimb;
static VrsLimb   s_limb[1024];
static VrsMotion s_motion[VRS_MOTIONS];
static uint32_t  s_nmotion, s_vpt_call;

static int vrs_motion(const VrsCam *a, const VrsCam *b, VrsMotion *o) {      /* b now, a before */
    double n[9], m[9], I[9];
    for (int i = 0; i < 9; i++) { n[i] = b->r[i / 3][i % 3] / 4096.; m[i] = a->r[i / 3][i % 3] / 4096.; }
    I[0] = n[4] * n[8] - n[5] * n[7]; I[1] = n[2] * n[7] - n[1] * n[8]; I[2] = n[1] * n[5] - n[2] * n[4];
    I[3] = n[5] * n[6] - n[3] * n[8]; I[4] = n[0] * n[8] - n[2] * n[6]; I[5] = n[2] * n[3] - n[0] * n[5];
    I[6] = n[3] * n[7] - n[4] * n[6]; I[7] = n[1] * n[6] - n[0] * n[7]; I[8] = n[0] * n[4] - n[1] * n[3];
    const double det = n[0] * I[0] + n[1] * I[3] + n[2] * I[6];
    if (fabs(det) < 1e-4) return 0;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) o->r[3 * r + c] = (float)((m[3 * r] * I[c] + m[3 * r + 1] * I[3 + c] + m[3 * r + 2] * I[6 + c]) / det);
        o->t[r] = (float)a->tr[r];
        for (int c = 0; c < 3; c++) o->t[r] -= o->r[3 * r + c] * (float)b->tr[c];
    }
    return 1;
}

/* 1 + the motion of the limb being projected (s0 counts the limbs), 0 = new here. */
static uint32_t vrs_limb(uint32_t obj, uint32_t limb, const VrsCam *c) {
    uint32_t h = (obj * 2654435761u ^ limb * 40503u) >> 7;
    VrsLimb *l = NULL, *old = NULL;
    for (uint32_t i = 0; i < 8; i++) {
        VrsLimb *q = &s_limb[(h + i) % 1024u];
        if (q->obj == obj && q->limb == limb) { l = q; break; }
        if (!old || q->frame < old->frame) old = q;
    }
    if (l && l->call == s_vpt_call) return l->motion;
    if (l && l->frame == s_frame_count && !memcmp(&l->at, c, sizeof *c)) { l->call = s_vpt_call; return l->motion; }   /* drawn again */
    const int known = l && l->frame < s_frame_count && l->frame + 4 >= s_frame_count;
    if (!l) { l = old; l->obj = obj; l->limb = limb; }
    l->motion = 0;
    if (known && vrs_motion(&l->at, c, &s_motion[s_nmotion])) { l->motion = 1 + s_nmotion; s_nmotion = (s_nmotion + 1) % VRS_MOTIONS; }
    l->call = s_vpt_call; l->frame = s_frame_count; l->at = *c;
    return l->motion;
}

static void vrs_remember(const struct CPUState *cpu, uint32_t cmd, float wide) {
    if (!s_vpt && !(s_vpt = calloc(VRS_PTS, sizeof *s_vpt))) return;
    VrsCam c; memset(&c, 0, sizeof c); vrs_camera(cpu, &c);
    const int limbs = (cpu->gpr[31] & 0x1FFFFFFFu) == VRS_RA_LIMB && s_vpt_obj != VRS_SKY_OBJ;
    const uint32_t limb = limbs ? vrs_limb(s_vpt_obj, cpu->gpr[16], &c) : 0;
    const int32_t h = (int32_t)((int64_t)(cpu->gte_ctrl[26] & 0xFFFFu) * 1000 / (int)(wide * 1000.f + .5f));
    const float ox = (int32_t)cpu->gte_ctrl[24] / 65536.f, oy = (int32_t)cpu->gte_ctrl[25] / 65536.f;
    for (int k = 0; k < ((cmd & 63) == 0x30 ? 3 : 1); k++) {
        const uint32_t xy = cpu->gte_data[2 * k];
        const int16_t v[3] = { (int16_t)xy, (int16_t)(xy >> 16), (int16_t)cpu->gte_data[2 * k + 1] };
        if (!++s_vpt_seq) ++s_vpt_seq;
        VrsPt *q = &s_vpt[s_vpt_seq % VRS_PTS];
        for (int i = 0; i < 3; i++) {
            int64_t m = (int64_t)c.tr[i] * 4096;
            for (int j = 0; j < 3; j++) m += (int64_t)c.r[i][j] * v[j];
            q->p[i] = (int32_t)(m >> 12);
        }
        uint32_t *head = &s_vpt_head[(uint32_t)q->p[2] % 16384u];
        q->seq = s_vpt_seq; q->prev = *head; *head = s_vpt_seq;
        q->ra = cpu->gpr[31] & 0x1FFFFFFFu; q->id = vrs_vertex_id(cpu->gpr[31], v);
        q->limb = limb;
        if (limbs) {
            /* Soldiers share models, and limbs share corners: say whose and which limb (s0). */
            const int32_t who[3] = { (int32_t)q->id, (int32_t)s_vpt_obj, (int32_t)cpu->gpr[16] };
            q->id = fg_hash(FG_HASH_INIT, who, 3); if (!q->id) q->id = 1;
        }
        q->frame = s_frame_count; q->h = h;
        const float z = q->p[2] > 0 ? (float)q->p[2] : 1.f;
        q->x = ox + (float)q->p[0] * h / z; q->y = oy + (float)q->p[1] * h / z;
    }
}

int gl_vr_scene_wanted(void) { return vrs_wanted(); }

/* The point drawn at x, y (as the GTE put it, before draw offsets) with depth z. */
int gl_vr_scene_source(float z, float x, float y, GteFgSrc *out) {
    if (!s_vpt || !vrs_wanted() || z <= 0) return 0;
    const int32_t iz = (int32_t)lrintf(z);
    const VrsPt *best = NULL; float d = 1.6f;
    for (uint32_t at = s_vpt_head[(uint32_t)iz % 16384u], left = 4096; at && left; left--) {
        const VrsPt *q = &s_vpt[at % VRS_PTS];
        if (q->seq != at || q->frame + 4 < s_frame_count || (best && q->frame + 1 < best->frame)) break;
        at = q->prev;
        if (q->p[2] != iz) continue;
        const float e = fmaxf(fabsf(q->x - x), fabsf(q->y - y));
        /* One point projected by several routines keeps the smallest identity, as in gte.cpp. */
        if (e < d - .02f || (best && e < d + .02f && q->id < best->id)) { best = q; d = fminf(d, e); }
    }
    if (!best) return 0;
    out->id = best->id; out->ra = best->ra; out->h = best->h < 4096 ? best->h | (int32_t)(best->limb << 12) : best->h;
    for (int i = 0; i < 3; i++) out->p[i] = best->p[i];
    return 1;
}

static int vrs_projection(struct CPUState *cpu, uint32_t cmd) {
    static float was = 1.f;
    static uint64_t snapped = ~0ull;
    static struct { uint32_t obj; uint64_t frame; float along, size; } last;
    (void)cmd;
    const int on = s_vrs.shm && vrs_wanted();
    const int film = on && vrs_film();      /* keeps its own lens and its own scenery */
    float wide = on && !film ? s_vrs.shm->wide : 1.f;
    int moved = 0;
    if (!(wide >= 1.f && wide <= 6.f)) wide = 1.f;
    const uint32_t ra = cpu->gpr[31];
    if (on) vrs_burst();
    if (on && !film && ra == VRS_RA_SCENERY && snapped != s_frame_count) { snapped = s_frame_count; vrs_snapshot(cpu); }
    const int place = on && vrs_in_ram(ra) && vrs_w(ra - 8) == (0x0C000000u | (0x80015EC0u & 0xFFFFFFFu) >> 2);
    if (place) { s_vpt_obj = cpu->gpr[4]; s_vpt_call++; }
    if (place && cpu->gpr[4] == VRS_SKY_OBJ && snapped == s_frame_count) vrs_snapshot_sky(cpu);
    const int what = on ? vrs_what(ra, cpu->gpr[4]) : VRS_OTHER;
    if (what) {
        const uint32_t flags = vrs_w(VRS_FLAGS);
        const uint32_t who = what == VRS_PLACE ? (cpu->gpr[4] - VRS_ENEMIES) / 288u : 12;
        const int enemy = what == VRS_BODY || who < 12;
        VrsAim a; uint32_t *seen = s_vrs.shm->seen;
        if (who < 12) { float al; VrsAim z; memset(&z, 0, sizeof z); s_vrs.foe = who; s_vrs.shm->foe[who].frame = (uint32_t)s_frame_count; vrs_off_laser(cpu, &z, &al, s_vrs.shm->foe[who].at); }
        const int test = (flags & (enemy ? 0x400000u : 0x800u)) != 0, ray = test && vrs_shot_ray(cpu, &a);
        if (test && !ray) seen[1]++;
        if (ray) {
            float along, at[3];
            const float off = vrs_off_laser(cpu, &a, &along, at);
            if (what == VRS_BODY || what == VRS_THING) {
                /* Behind the wall the laser ended on: no hit. */
                if (what == VRS_BODY && last.frame == s_frame_count && a.solid && last.along - last.size > a.reach + 110.f) {
                    float m[9], t[3]; vrs_get_camera(cpu, m, t); t[0] += 20000.f; vrs_set_camera(cpu, m, t); seen[4]++; s_vrs.shm->foe[s_vrs.foe].blocked++;
                } else {
                    if (what == VRS_BODY) vrs_burst_arm(&a);
                    vrs_look_along(cpu, &a);
                    if (what == VRS_BODY && !a.solid) {      /* the laser is on somebody: sleeves and hips count too */
                        float m[9], t[3]; vrs_get_camera(cpu, m, t);
                        for (int i = 0; i < 9; i++) m[i] *= 1.2f;
                        vrs_set_camera(cpu, m, t);
                    }
                }
                wide = 1.f; moved = 1; seen[3]++; if (what == VRS_BODY) s_vrs.shm->foe[s_vrs.foe].bodies++;
            } else {
                const uint32_t obj = cpu->gpr[4], loose = what == VRS_FLYING;
                const float rx = loose ? (float)(int16_t)vrs_hu(obj + 72) : (float)vrs_hu(obj + 80);
                const float ry = loose ? (float)(int16_t)vrs_hu(obj + 74) : (float)(int16_t)vrs_hu(obj + 82);
                last.obj = obj; last.frame = s_frame_count; last.along = along; last.size = fmaxf(rx, fabsf(ry));
                if (enemy) { s_vrs.shm->foe[s_vrs.foe].along = along; s_vrs.shm->foe[s_vrs.foe].off = off; s_vrs.shm->foe[s_vrs.foe].near_++; }
                if (along > 0 && off <= 1.1f * sqrtf(rx * rx + 4 * ry * ry) + 20.f) {
                    vrs_look_along(cpu, &a); wide = 1.f; moved = 1; seen[2]++; s_vrs.shm->look[0] = off; s_vrs.shm->look[1] = along; s_vrs.shm->look[2] = rx; s_vrs.shm->look[3] = ry; s_vrs.shm->look[4] = a.reach; s_vrs.shm->look[5] = a.gx; s_vrs.shm->look[6] = a.gy;
                } else if (!enemy && at[2] > 1) {
                    /* Not aimed at: only its rectangle would be tested, so keep that off the gun. */
                    const float h = (float)(cpu->gte_ctrl[26] & 0xFFFFu) / wide, x = (int32_t)cpu->gte_ctrl[24] / 65536.f + at[0] * h / at[2], r = rx * h / at[2] + 3;
                    if (fabsf(x - a.gx) <= r) {
                        float m[9], t[3]; vrs_get_camera(cpu, m, t);
                        t[0] += ((a.gx > 160 ? a.gx - r - 1 : a.gx + r + 1) - x) * at[2] / h;
                        vrs_set_camera(cpu, m, t); moved = 1;
                    }
                }
            }
            seen[0]++;
        }
    }
    if (wide != 1.f || was != 1.f) gte_set_fov_scale(1000, (int)(wide * 1000.f + .5f));
    was = wide;
    if (on && !moved) vrs_remember(cpu, cmd, wide);
    return moved;
}

/* The window shows a plain picture (a movie), or nothing (px NULL). */
static void vrs_flat(const uint32_t *px, int w, int h, int show_w) {
    vrs_poll();
    if (!s_vrs.shm || !vrs_wanted()) return;
    if (show_w <= 0 || show_w > w) show_w = w;
    if (!px || w <= 0 || h <= 0 || (size_t)show_w * h * 4u > VRS_FLAT_BYTES) s_vrs.shm->flat_w = s_vrs.shm->flat_h = 0;
    else {
        uint8_t *o = (uint8_t *)s_vrs.shm + VRS_FLAT_OFFSET;
        for (int y = 0; y < h; y++) memcpy(o + (size_t)y * show_w * 4u, px + (size_t)y * w, (size_t)show_w * 4u);
        s_vrs.shm->flat_w = show_w; s_vrs.shm->flat_h = h;
    }
    s_vrs.shm->flat_qpc = vrs_qpc();
    __atomic_add_fetch(&s_vrs.shm->flat, 1u, __ATOMIC_RELEASE);
}

/* Emulation thread, once per frame and while paused: 1 = hold the game. */
/* Saves or loads the whole game when the VR options ask (main thread). The state is
 * taken at the next safe point, so the viewer lets the game run until it is done. */
void gl_vr_scene_state_service(void) {
    static uint32_t seen, doing, ticks; static int on;
    VrsHeader *m = s_vrs.shm;
    if (!m) return;
    const uint32_t ask = __atomic_load_n(&m->state_ask, __ATOMIC_ACQUIRE);
    if (!on) { on = 1; seen = ask; m->state_done = ask; }
    /* Unlimited continues: the counter stays full during a stage. Turned off, it goes
     * back to what the game had. The check is the game's own instruction that takes
     * one away. */
    static uint8_t own;
    if (vrs_wanted() && g_psx_ram && vrs_w(0x8002CEE4u) == 0xA022D408u) {
        const uint32_t scene = vrs_w(VRS_SCENE);
        uint8_t *left = &g_psx_ram[VRS_CREDITS & 0x1FFFFFu];
        if (scene < 1 || scene > 5) own = 0;
        else if (m->limited) { if (own && *left == 9) *left = own; own = 0; }
        else if (*left < 9) { if (!own) own = *left ? *left : 1; *left = 9; }
    }
    int done = 0;
    if (doing && !savestate_pending()) {
        PSXSavestateStatus st; memset(&st, 0, sizeof st); savestate_get_status(&st);
        m->state_ok = st.last_ok != 0; done = 1;
    } else if (!doing && ask != seen) {
        const int slot = (int)(ask & 7u);
        seen = ask;
        if (slot < 3 && (ask & 8u ? savestate_slot_exists(slot) && savestate_request_load(slot) : savestate_request_save(slot))) doing = ask;
        else { m->state_ok = 0; doing = ask; done = 1; }
    }
    if (done || ticks++ % 60 == 0)
        for (int i = 0; i < 3; i++) {
            int64_t t = 0;
            m->state_time[i] = savestate_slot_exists(i) && savestate_slot_mtime(i, &t) ? t : 0;
        }
    if (done) { __atomic_store_n(&m->state_done, doing, __ATOMIC_RELEASE); doing = 0; }
}

int gl_vr_scene_pause_wanted(void) {
    VrsHeader *m = s_vrs.shm;
    if (!m) return 0;
    const uint64_t now = SDL_GetTicks();
    const uint32_t beat = __atomic_load_n(&m->heartbeat, __ATOMIC_ACQUIRE);
    if (beat != s_vrs.pause_beat) { s_vrs.pause_beat = beat; s_vrs.pause_beat_ms = now; }
    const int want = m->pause && s_vrs.pause_beat_ms && now - s_vrs.pause_beat_ms < 2000;
    m->paused = (uint32_t)want;
    return want;
}

/* Emulation thread, per input sample: the viewer's gun. Returns 0 to use the
 * mouse. *held as VrsHeader.gun_held. */
int gl_vr_scene_gun(double *x, double *y, uint32_t *held) {
    static uint32_t shots; static int primed;
    VrsHeader *m = s_vrs.shm;
    if (!m || !vrs_wanted() || !m->gun_on) { primed = 0; return 0; }
    *x = m->gun_x; *y = m->gun_y; *held = m->gun_held;
    const uint32_t n = __atomic_load_n(&m->gun_shots, __ATOMIC_ACQUIRE);
    if (primed && n != shots) { *held |= 1u; s_vrs_shots[n % VRS_RAYS].shot = n; s_vrs_shots[n % VRS_RAYS].frame = s_frame_count; }
    shots = n; primed = 1;
    return 1;
}

static void vrs_list_open(void) { s_vrs.n = 0; s_vrs.clear_rgb = 0; }

static void vrs_col15(uint8_t o[4], uint32_t c) {
    o[0] = (uint8_t)((c & 31) << 3); o[1] = (uint8_t)(((c >> 5) & 31) << 3);
    o[2] = (uint8_t)(((c >> 10) & 31) << 3); o[3] = 0;
}

static VrsTri *vrs_new(int kind) {
    if (s_vrs.n >= VRS_MAX_TRIS) return NULL;
    VrsTri *t = &s_vrs.tri[s_vrs.n];
    memset(t, 0, sizeof *t);
    int *a = s_vrs.area[s_vrs.n++];
    a[0] = s_area_x1; a[1] = s_area_y1; a[2] = s_area_x2; a[3] = s_area_y2;
    t->depth = 3; t->semi = s_semi_en ? (uint8_t)s_semi_mode : 255; t->kind = (uint8_t)kind;
    return t;
}

static void vrs_quad(int kind, const float x[4], const float y[4], const int u[4], const int v[4],
                     const uint8_t rgb[4], int tex, int tp, int cx, int cy, int raw, const int lim[4]) {
    static const int ix[2][3] = { { 0, 1, 2 }, { 1, 2, 3 } };
    for (int k = 0; k < 2; k++) {
        VrsTri *t = vrs_new(kind);
        if (!t) return;
        for (int i = 0; i < 3; i++) {
            const int j = ix[k][i];
            t->x[i] = x[j]; t->y[i] = y[j];
            memcpy(t->rgb[i], rgb, 4);
            if (tex) { t->u[i] = (float)u[j]; t->v[i] = (float)v[j]; }
        }
        if (tex) vrs_texture(t, tp, cx, cy, raw, lim);
    }
}

/* A recorded draw, before it executes; r is its triangle when it is one. */
static void vrs_note(uint16_t op, const int32_t *v, const FgRaw *r) {
    if (!vrs_wanted()) return;
    if (op == RTH_FILL) {
        if (v[2] >= 256 && v[3] >= 200) {   /* a whole-picture clear starts the frame over */
            uint8_t c[4]; vrs_col15(c, (uint32_t)v[4]);
            s_vrs.clear_rgb = c[0] | (uint32_t)c[1] << 8 | (uint32_t)c[2] << 16;
        }
        return;
    }
    const uint8_t mod[4] = { (uint8_t)s_mod_r, (uint8_t)s_mod_g, (uint8_t)s_mod_b, 0 };
    if (r) {
        VrsTri *t = vrs_new(0);
        if (!t) return;
        for (int k = 0; k < 3; k++) {
            t->x[k] = r->x[k]; t->y[k] = r->y[k]; t->z[k] = r->pz[k];
            t->vid[k] = r->vid[k]; t->h[k] = r->h[k]; t->limb[k] = r->limb[k];
            memcpy(t->p[k], r->p[k], sizeof t->p[k]);
        }
        t->key = r->key0;
        if (op == RTH_FLAT_TRI) { for (int k = 0; k < 3; k++) vrs_col15(t->rgb[k], (uint32_t)v[6]); return; }
        if (op == RTH_GOURAUD_TRI) { for (int k = 0; k < 3; k++) vrs_col15(t->rgb[k], (uint32_t)v[3 * k + 2]); return; }
        if (op != RTH_TEX_TRI && op != RTH_SHADED_TEX_TRI) { s_vrs.n--; return; }
        const int st = op == RTH_TEX_TRI ? 4 : 5, *q = v + 3 * st;
        int xs[3], ys[3], us[3], vs[3], lim[4];
        for (int k = 0; k < 3; k++) {
            xs[k] = v[st * k]; ys[k] = v[st * k + 1]; us[k] = v[st * k + 2]; vs[k] = v[st * k + 3];
            if (st == 4) memcpy(t->rgb[k], mod, 4);
            else {
                const uint32_t c = (uint32_t)v[st * k + 4];
                t->rgb[k][0] = (uint8_t)c; t->rgb[k][1] = (uint8_t)(c >> 8); t->rgb[k][2] = (uint8_t)(c >> 16);
            }
        }
        const int world = r->pz[0] > 0 && r->pz[1] > 0 && r->pz[2] > 0;
        psx_uv_tri_center_sample(xs, ys, us, vs, world, lim);
        for (int k = 0; k < 3; k++) { t->u[k] = (float)us[k]; t->v[k] = (float)vs[k]; }
        vrs_texture(t, q[2], q[0], q[1], st == 4 ? s_mod_raw : q[3], lim);
        return;
    }
    if (op == RTH_FLAT_RECT || op == RTH_TEX_RECT || op == RTH_TEX_RECT_SCALED) {
        const float x0 = (float)v[0], y0 = (float)v[1], x1 = (float)(v[0] + v[2]), y1 = (float)(v[1] + v[3]);
        const float x[4] = { x0, x1, x0, x1 }, y[4] = { y0, y0, y1, y1 };
        if (v[2] <= 0 || v[3] <= 0) return;
        if (op == RTH_FLAT_RECT) {
            uint8_t c[4]; vrs_col15(c, (uint32_t)v[4]);
            vrs_quad(1, x, y, NULL, NULL, c, 0, 0, 0, 0, 0, NULL);
            return;
        }
        int u0 = v[4], w0 = v[5], u1, w1, cx, cy, tp, lim[4];
        if (op == RTH_TEX_RECT) { u1 = u0 + v[2]; w1 = w0 + v[3]; cx = v[6]; cy = v[7]; tp = v[8]; }
        else { u1 = v[6]; w1 = v[7]; cx = v[8]; cy = v[9]; tp = v[10]; }
        psx_uv_rect_limits(u0, w0, u1, w1, lim);
        psx_uv_rect_mirror_offset(&u0, &w0, &u1, &w1);
        const int u[4] = { u0, u1, u0, u1 }, w[4] = { w0, w0, w1, w1 };
        vrs_quad(1, x, y, u, w, mod, 1, tp, cx, cy, s_mod_raw, lim);
        return;
    }
    if (op == RTH_LINE || op == RTH_SHADED_LINE) {
        const int s = op == RTH_SHADED_LINE;
        const float ax = v[0] + .5f, ay = v[1] + .5f, bx = v[s ? 3 : 2] + .5f, by = v[s ? 4 : 3] + .5f;
        float dx = bx - ax, dy = by - ay, l = sqrtf(dx * dx + dy * dy);
        if (l < 1e-3f) { dx = 1; dy = 0; l = 1; }
        const float nx = -dy / l * .5f, ny = dx / l * .5f;
        const float x[4] = { ax + nx, bx + nx, ax - nx, bx - nx }, y[4] = { ay + ny, by + ny, ay - ny, by - ny };
        uint8_t c[4]; vrs_col15(c, (uint32_t)v[s ? 2 : 4]);
        vrs_quad(2, x, y, NULL, NULL, c, 0, 0, 0, 0, 0, NULL);
    }
}

/* The frame drawn into disp (x, y, w, h) is complete. */
static void vrs_publish(const int disp[4]) {
    VrsHeader *m = s_vrs.shm;
    if (!vrs_wanted() || !m) return;
    const uint32_t slot = (m->latest + 1) % VRS_SLOTS;
    VrsFrame *f = (VrsFrame *)((uint8_t *)m + VRS_HEADER_BYTES + (size_t)slot * VRS_SLOT_BYTES);
    VrsTri *out = (VrsTri *)(f + 1);
    __atomic_store_n(&f->seq, f->seq | 1u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t n = 0;
    for (uint32_t i = 0; i < s_vrs.n; i++) {
        const int *a = s_vrs.area[i];
        if (!fg_area_meets(a, disp)) continue;
        VrsTri *t = &out[n++];
        *t = s_vrs.tri[i];
        const int32_t aw[4] = { a[0] - disp[0], a[1] - disp[1], a[2] - disp[0], a[3] - disp[1] };
        t->key = fg_hash(t->key, aw, 4);
        t->view = fg_hash(FG_HASH_INIT, aw, 4);
        for (int k = 0; k < 4; k++) t->area[k] = (float)aw[k];
        for (int k = 0; k < 3; k++) { t->x[k] -= (float)disp[0]; t->y[k] -= (float)disp[1]; }
    }
    memcpy((uint8_t *)f + sizeof *f + VRS_MAX_TRIS * sizeof(VrsTri), s_vram, VRS_VRAM_W * VRS_VRAM_H * 2u);
    VrsMotion *mo = (VrsMotion *)((uint8_t *)f + sizeof *f + VRS_MAX_TRIS * sizeof(VrsTri) + VRS_VRAM_W * VRS_VRAM_H * 2u);
    for (uint32_t i = 0, was = 0; i < n; i++) for (int k = 0; k < 3; k++) {
        const uint32_t l = out[i].limb[k];
        if (l && l != was && l <= VRS_MOTIONS) { mo[l - 1] = s_motion[l - 1]; was = l; }
    }
    m->cam[slot].ok = 0; f->nadded = vrs_complete(out, n, slot); n += f->nadded;
    f->film = (uint32_t)vrs_film();
    f->ntris = n; f->disp_w = disp[2]; f->disp_h = disp[3]; f->clear_rgb = s_vrs.clear_rgb;
    f->frame = m->frame + 1; f->qpc = vrs_qpc();
    __atomic_store_n(&f->seq, (f->seq | 1u) + 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&m->latest, slot, __ATOMIC_RELEASE);
    __atomic_store_n(&m->frame, f->frame, __ATOMIC_RELEASE);
}
