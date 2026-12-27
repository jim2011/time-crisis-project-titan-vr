#ifndef PSX_VR_SCENE_H
#define PSX_VR_SCENE_H
/* The shared memory between the game (gl_vr_scene.inc) and the VR viewer
 * (vr/tcvr.c). Per game frame the game hands over every triangle it drew, in
 * drawing order, with its depth, and the PS1 video memory the textures live
 * in. The viewer rebuilds the 3D scene from that and draws it from the
 * headset's own position at the headset's own rate. */
#include <stdint.h>
#include <stdlib.h>

#define VRS_NAME      "Local\\tc_titan_vr_scene"
#define VRS_MAGIC     0x53525654u   /* "TVRS" */
#define VRS_VERSION   2u
#define VRS_SLOTS     4u
#define VRS_MAX_TRIS  24576u
#define VRS_VRAM_W    1024
#define VRS_VRAM_H    512

typedef struct {
    float    x[3], y[3];     /* native px from the display's top left */
    float    z[3];           /* GTE depth per vertex, 0 = none */
    float    p[3][3];        /* camera-space position, valid where vid != 0 */
    float    h[3];           /* projection distance, valid where vid != 0 */
    uint32_t vid[3];         /* identity of the projected vertex, 0 = none */
    uint32_t key, view;      /* frame_gen.h FgPrim */
    float    area[4];
    float    u[3], v[3];
    uint8_t  rgb[3][4];      /* 0..255; textured: modulation, 128 = 1x */
    int16_t  tpage[2], clut[2];
    int16_t  limits[4];
    uint32_t twin;
    uint8_t  depth;          /* 0 = 4 bit, 1 = 8 bit, 2 = 15 bit, 3 = untextured */
    uint8_t  semi;           /* 0..3 PS1 blend mode, 255 = opaque */
    uint8_t  raw;            /* texture without modulation */
    uint8_t  kind;           /* 0 polygon, 1 rectangle, 2 line, 3 scenery the game left out;
                              | 16 scenery (it does not move), | 32 detail laid over a surface,
                              | 64 sky */
    uint16_t limb[4];        /* per corner: 1 + which VrsMotion moved it since the last picture, 0 = not known */
} VrsTri;

/* How one limb of a soldier (or a door, a crate) moved: where a point of it was in the
 * picture before = r * where it is now + t. As the game placed it, not estimated. */
typedef struct { float r[9], t[3]; } VrsMotion;
#define VRS_MOTIONS 2047u

typedef struct {
    uint32_t seq;            /* odd while being written */
    uint32_t frame;
    uint32_t ntris;
    int32_t  disp_w, disp_h;
    uint32_t clear_rgb;      /* the frame's background fill, 0xBBGGRR */
    int64_t  qpc;            /* when the frame was complete */
    uint32_t nadded;         /* the last so many triangles are kind 3 */
    uint32_t film;           /* the opening film: made for a flat screen, shown on one */
    uint32_t pad[6];
} VrsFrame;

/* Where one shot goes, in the camera space of the newest frame (GTE axes and units). */
typedef struct {
    uint32_t shot;           /* gun_shots when it was fired; 0 = none */
    uint32_t solid;          /* the laser ended on scenery */
    float    from[3], to[3];
} VrsRay;
#define VRS_RAYS 4u

typedef struct {
    /* game */
    uint32_t magic, version, total_bytes, slot_bytes;
    uint32_t pid;
    uint32_t latest;         /* slot of the newest complete frame */
    uint32_t frame;          /* its number; 0 = none yet */
    uint32_t flat;           /* presents of something that is not a scene (movies, blank) */
    int64_t  flat_qpc;
    uint32_t paused;
    int32_t  flat_w, flat_h; /* the flat picture (VRS_FLAT_*), 0 = blank */
    uint32_t state_done;     /* the last state_ask that was finished */
    int64_t  state_time[3];  /* when each save slot was written, seconds since 1970; 0 = empty */
    uint32_t state_ok;       /* whether it worked */
    uint32_t pad0[11];
    /* viewer */
    uint32_t heartbeat, enable, pause;
    uint32_t gun_on;         /* the viewer is the light gun, not the mouse */
    float    gun_x, gun_y;   /* aim as a fraction of the game's picture; outside 0..1 = no light */
    uint32_t gun_held;       /* 1 trigger, 2 A, 4 B */
    uint32_t gun_shots;      /* counts trigger pulls, so a quick one is never missed */
    float    wide;             /* how many times wider than the game's own lens to draw; 0 or 1 = unchanged */
    uint32_t state_ask;      /* save or load the whole game: a running number * 16 + 8 to load + slot */
    uint32_t limited;        /* continues run out, as the game made them */
    uint32_t pad1[21];
    VrsRay   ray[VRS_RAYS];  /* by gun_shots % VRS_RAYS */
    /* game, for tests: shot tests, no ray, near the laser, bodies, blocked, age, hit part; then floats */
    uint32_t seen[8]; float look[8];
    /* game: the exact camera of each slot's picture (stage and sky), written with it.
       Camera space = r * stage + t; ok: 1 = stage, 2 = sky */
    struct { uint32_t ok; float r[2][9], t[2][3]; } cam[VRS_SLOTS];
    struct { uint32_t frame, near_, bodies, blocked; float at[3], along, off, pad; } foe[12];  /* each enemy, by its place in the game's list */
} VrsHeader;

/* Tests run beside a real game under a name of their own. */
static inline const char *vrs_name(void) { const char *n = getenv("TC_VR_SCENE"); return n && *n ? n : VRS_NAME; }

#define VRS_HEADER_BYTES 4096u
#define VRS_SLOT_BYTES   (sizeof(VrsFrame) + VRS_MAX_TRIS * sizeof(VrsTri) + VRS_VRAM_W * VRS_VRAM_H * 2u + VRS_MOTIONS * sizeof(VrsMotion))
#define VRS_FLAT_BYTES   (1024u * 512u * 4u)          /* flat_w * flat_h * 4, top first, tightly packed */
#define VRS_FLAT_OFFSET  (VRS_HEADER_BYTES + VRS_SLOTS * VRS_SLOT_BYTES)
#define VRS_TOTAL_BYTES  (VRS_FLAT_OFFSET + VRS_FLAT_BYTES)
#endif
