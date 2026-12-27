/* gl_stereo_pair.inc -- experimental left/right images for an external VR viewer.
 *
 * Included by gpu_gl_renderer.c. Off unless a viewer asks for it through the
 * shared memory below; while off, nothing here draws.
 *
 * Each eye is a full VRAM-sized surface at its own scale, kept current by
 * repeating every draw, upload, fill and copy that reaches the hr surface.
 * Only a triangle with a proven depth (SZ) on all three vertices moves: x is
 * shifted by u_eye * (u_conv / SZ - 1), which is what an eye moved sideways
 * would see, with SZ == u_conv landing on the screen surface. Everything else
 * (HUD, text, sprites) is identical in both eyes. The hr surface, and so the
 * game window and everything the game can read back, never sees the shift.
 *
 * Needs a PSX_PGXP build for the depth, and no present thread. With the render
 * thread and frame generation on, each in-between frame is drawn for both eyes
 * as well (eye_fg_*), into its own surfaces. */

#define EYE_SCALE      4
#define EYE_OUT_W      1280
#define EYE_OUT_MAX_H  1280
#define EYE_SLOTS      3
#define EYE_HDR_BYTES  4096
#define EYE_SLOT_BYTES (EYE_OUT_W * 2 * EYE_OUT_MAX_H * 4)
#define EYE_SHM_NAME   "Local\\psxrecomp_stereo_pair"

typedef struct {
    /* written by the game */
    uint32_t magic, version, total_bytes, slots, slot_bytes, header_bytes;
    uint32_t frame;       /* increases with every published pair */
    uint32_t latest;      /* slot holding that pair */
    uint32_t live;        /* 0: no pair for what the window shows (movies) */
    uint32_t eye_w, eye_h;/* one eye; a row is left then right, BGRA, top first */
    uint32_t pid;
    uint32_t pad[52];
    /* written by the viewer */
    uint32_t heartbeat;   /* must keep changing, or stereo switches off */
    uint32_t enable;
    float    separation;  /* left/right distance of the far background, native px */
    float    convergence; /* SZ that sits on the screen surface */
} EyeShared;

static struct {
    int on;                      /* surfaces exist and are kept current */
    int failed;
    int scale;
    int stencil_valid;
    int saved_geometry;
    float sep, conv, shift;
    GLuint tex[2], rb[2], fbo[2];
    GLuint gen_tex[2], gen_rb[2], gen_fbo[2];   /* an in-between frame's eyes */
    int gen_active, gen_stencil;
    GLuint out_tex, out_fbo, pbo[2];            /* [0] real frames, [1] in-between */
    int out_w, out_h, pending[2];
    EyeShared *shm;
    int shm_tried;
    uint32_t last_beat;
    uint64_t last_beat_ms;
} s_eye;
static GLint s_eye_u[2][2] = { { -1, -1 }, { -1, -1 } };  /* [geo, tex][u_eye, u_conv] */
static GLint s_eye_blit_shift = -1;

extern int  gte_geometry_correction_enabled(void);
extern void gte_geometry_correction_set(int enabled);

static int eye_wanted(void) { return s_eye.on; }

/* The geometry setting belongs to the emulation thread; stereo may start and
 * stop on the render thread, so it only asks. */
static _Atomic int s_eye_geometry_req = -1;
static void eye_geometry_apply(void) {
    if (rt_on_render_thread()) return;
    const int want = atomic_exchange(&s_eye_geometry_req, -1);
    if (want >= 0) gte_geometry_correction_set(want);
}
static void eye_geometry_request(int on) {
    atomic_store(&s_eye_geometry_req, on ? 1 : 0);
    eye_geometry_apply();
}

static void eye_shm_open(void) {
    if (s_eye.shm_tried) return;
    s_eye.shm_tried = 1;
#if defined(_WIN32) && defined(PSX_PGXP) && PSX_PGXP
    const DWORD total = EYE_HDR_BYTES + EYE_SLOTS * EYE_SLOT_BYTES;
    HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, total, EYE_SHM_NAME);
    if (!h) return;
    EyeShared *m = (EyeShared *)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, total);
    if (!m) { CloseHandle(h); return; }
    m->live = 0;
    m->version = 1; m->total_bytes = total; m->slots = EYE_SLOTS;
    m->slot_bytes = EYE_SLOT_BYTES; m->header_bytes = EYE_HDR_BYTES;
    m->pid = (uint32_t)GetCurrentProcessId();
    __atomic_store_n(&m->magic, 0x52545350u, __ATOMIC_RELEASE);
    s_eye.shm = m;
    s_eye.last_beat = m->heartbeat;
#endif
}

static void eye_free(void) {
    for (int i = 0; i < 2; i++) {
        if (s_eye.fbo[i]) p_glDeleteFramebuffers(1, &s_eye.fbo[i]);
        if (s_eye.tex[i]) glDeleteTextures(1, &s_eye.tex[i]);
        if (s_eye.rb[i])  p_glDeleteRenderbuffers(1, &s_eye.rb[i]);
        s_eye.fbo[i] = s_eye.tex[i] = s_eye.rb[i] = 0;
        if (s_eye.gen_fbo[i]) p_glDeleteFramebuffers(1, &s_eye.gen_fbo[i]);
        if (s_eye.gen_tex[i]) glDeleteTextures(1, &s_eye.gen_tex[i]);
        if (s_eye.gen_rb[i])  p_glDeleteRenderbuffers(1, &s_eye.gen_rb[i]);
        s_eye.gen_fbo[i] = s_eye.gen_tex[i] = s_eye.gen_rb[i] = 0;
        if (s_eye.pbo[i]) p_glDeleteBuffers(1, &s_eye.pbo[i]);
        s_eye.pbo[i] = 0;
        s_eye.pending[i] = 0;
    }
    if (s_eye.out_fbo) p_glDeleteFramebuffers(1, &s_eye.out_fbo);
    if (s_eye.out_tex) glDeleteTextures(1, &s_eye.out_tex);
    s_eye.out_fbo = s_eye.out_tex = 0;
    s_eye.out_w = s_eye.out_h = 0;
}

/* A new GL context took every object with it. */
static void eye_context_reset(void) {
    if (s_eye.on) eye_geometry_request(s_eye.saved_geometry);
    s_eye.on = s_eye.failed = 0;
    memset(s_eye.tex, 0, sizeof s_eye.tex);
    memset(s_eye.rb, 0, sizeof s_eye.rb);
    memset(s_eye.fbo, 0, sizeof s_eye.fbo);
    memset(s_eye.gen_tex, 0, sizeof s_eye.gen_tex);
    memset(s_eye.gen_rb, 0, sizeof s_eye.gen_rb);
    memset(s_eye.gen_fbo, 0, sizeof s_eye.gen_fbo);
    memset(s_eye.pbo, 0, sizeof s_eye.pbo);
    memset(s_eye.pending, 0, sizeof s_eye.pending);
    s_eye.gen_active = 0;
    s_eye.out_tex = s_eye.out_fbo = 0;
    s_eye.out_w = s_eye.out_h = 0;
    s_eye_u[0][0] = p_glGetUniformLocation(s_geo_prog, "u_eye");
    s_eye_u[0][1] = p_glGetUniformLocation(s_geo_prog, "u_conv");
    s_eye_u[1][0] = p_glGetUniformLocation(s_tex_prog, "u_eye");
    s_eye_u[1][1] = p_glGetUniformLocation(s_tex_prog, "u_conv");
    s_eye_blit_shift = p_glGetUniformLocation(s_blit_prog, "u_shift");
    if (s_eye.shm) s_eye.shm->live = 0;
}

static void eye_stop(void) {
    if (!s_eye.on) return;
    s_eye.on = 0;
    pgxp_render_wanted_update();
    eye_geometry_request(s_eye.saved_geometry);
    eye_free();
    if (s_eye.shm) __atomic_store_n(&s_eye.shm->live, 0u, __ATOMIC_RELEASE);
    fprintf(stdout, "psxrecomp: stereo pair off\n");
}

static void eye_start(void) {
    if (s_eye.on || s_eye.failed) return;
    while (glGetError() != GL_NO_ERROR) {}
    s_eye.scale = EYE_SCALE;
    while (s_eye.scale > 1 && s_gl_max_dim > 0 && VRAM_W * s_eye.scale > s_gl_max_dim) s_eye.scale--;
    const int W = VRAM_W * s_eye.scale, H = VRAM_H * s_eye.scale, R = s_hr_scale;
    int ok = 1;
    for (int i = 0; i < 2 && ok; i++) {
        s_eye.tex[i] = make_tex(GL_RGBA8, W, H, GL_RGBA, GL_UNSIGNED_BYTE);
        p_glGenRenderbuffers(1, &s_eye.rb[i]);
        p_glBindRenderbuffer(PSXGL_RENDERBUFFER, s_eye.rb[i]);
        p_glRenderbufferStorage(PSXGL_RENDERBUFFER, PSXGL_DEPTH24_STENCIL8, W, H);
        p_glBindRenderbuffer(PSXGL_RENDERBUFFER, 0);
        ok = glGetError() == GL_NO_ERROR && make_fbo(&s_eye.fbo[i], s_eye.tex[i], s_eye.rb[i]);
        if (!ok) break;
        /* Start from what the game has drawn so far. */
        glDisable(GL_SCISSOR_TEST);
        p_glBindFramebuffer(PSXGL_READ_FRAMEBUFFER, s_hr_fbo);
        p_glBindFramebuffer(PSXGL_DRAW_FRAMEBUFFER, s_eye.fbo[i]);
        p_glBlitFramebuffer(0, 0, VRAM_W * R, VRAM_H * R, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(PSXGL_FRAMEBUFFER, 0);
    }
    if (!ok) {
        eye_free();
        s_eye.failed = 1;
        fprintf(stdout, "psxrecomp: stereo pair surfaces could not be created\n");
        return;
    }
    p_glGenBuffers(2, s_eye.pbo);
    s_eye.shift = 0.5f / (float)s_eye.scale - 1.0f / 64.0f;
    s_eye.stencil_valid = 0;
    s_eye.saved_geometry = gte_geometry_correction_enabled();
    if (!s_eye.saved_geometry) eye_geometry_request(1);
    s_eye.on = 1;
    pgxp_render_wanted_update();
    fprintf(stdout, "psxrecomp: stereo pair on (%dx per eye)\n", s_eye.scale);
}

/* Once per present: follow the viewer's request. */
static void eye_poll(void) {
    eye_geometry_apply();
    eye_shm_open();
    EyeShared *m = s_eye.shm;
    if (!m || !s_raster_ok) return;
    const uint64_t now = SDL_GetTicks();
    const uint32_t beat = __atomic_load_n(&m->heartbeat, __ATOMIC_ACQUIRE);
    if (beat != s_eye.last_beat) { s_eye.last_beat = beat; s_eye.last_beat_ms = now; }
    const int alive = s_eye.last_beat_ms && now - s_eye.last_beat_ms < 2000;
    if (!(alive && m->enable) || s_pt_on) { eye_stop(); return; }
    float sep = m->separation, conv = m->convergence;
    if (!(sep >= -40.0f && sep <= 40.0f)) sep = 0.0f;
    if (!(conv >= 1.0f && conv <= 65535.0f)) conv = 900.0f;
    s_eye.sep = sep; s_eye.conv = conv;
    eye_start();
}

/* Before a batch sets any GL state: the mask bits an eye tests must be current. */
static void eye_stencil_ready(void) {
    if (!s_eye.on || !s_mask_check || s_eye.stencil_valid) return;
    for (int i = 0; i < 2; i++)
        rebuild_target_stencil(s_eye.fbo[i], VRAM_W * s_eye.scale, VRAM_H * s_eye.scale);
    s_eye.stencil_valid = 1;
}

/* Point the bound program (tex or geo) at one eye, clipped to the draw area. */
static void eye_begin(int eye, int tex) {
    const int S = s_eye.scale;
    int w = s_area_x2 - s_area_x1 + 1, h = s_area_y2 - s_area_y1 + 1;
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    p_glBindFramebuffer(PSXGL_FRAMEBUFFER, s_eye.fbo[eye]);
    glViewport(0, 0, VRAM_W * S, VRAM_H * S);
    glEnable(GL_SCISSOR_TEST);
    glScissor(s_area_x1 * S, s_area_y1 * S, w * S, h * S);
    p_glUniform1f(tex ? s_tex_uShift : s_geo_uShift, s_eye.shift);
    p_glUniform1f(s_eye_u[tex][0], (eye ? -0.5f : 0.5f) * s_eye.sep);
    p_glUniform1f(s_eye_u[tex][1], s_eye.conv);
}
static void eye_end(int tex) {
    p_glUniform1f(tex ? s_tex_uShift : s_geo_uShift, s_shift_hr);
    p_glUniform1f(s_eye_u[tex][0], 0.0f);
    hr_begin(1);
}

/* The textured batch just drawn into hr, again for each eye. */
static void eye_draw_tex(int nverts, int semi, int dmode) {
    if (!s_eye.on) return;
    const int hr_valid = s_stencil_valid;
    for (int i = 0; i < 2; i++) {
        eye_begin(i, 1);
        depth_apply_ex(dmode, 1);
        tex_draw_passes_ex(nverts, semi, s_tb_mask, s_mask_check, 0, s_tb_b3d);
        depth_restore_ex(dmode, 1, nverts);
    }
    s_stencil_valid = hr_valid;
    if (!s_mask_check) s_eye.stencil_valid = 0;
    eye_end(1);
}
/* The same for untextured triangles; blend and stencil state are already set. */
static void eye_draw_geo(int nverts, int semi, int dmode, int mask, int b3d) {
    if (!s_eye.on) return;
    for (int i = 0; i < 2; i++) {
        eye_begin(i, 0);
        depth_apply_ex(dmode, 0);
        BCLS_DRAW(semi, dmode, mask, s_mask_check, b3d, glDrawArrays(GL_TRIANGLES, 0, nverts));
        depth_restore_ex(dmode, 0, nverts);
    }
    eye_end(0);
}

static void eye_blit_quad(int x, int y, int w, int h) {
    const int S = s_eye.scale;
    const float a = (float)x, b = (float)y, c = (float)(x + w), d = (float)(y + h);
    const float v[12] = { a, b, c, b, a, d, c, b, a, d, c, d };
    glScissor(x * S, y * S, w * S, h * S);
    p_glBufferData(PSXGL_ARRAY_BUFFER, sizeof v, v, PSXGL_STREAM_DRAW);
}
static void eye_blit_begin(int eye, GLuint src, int maskset, int div, int ox, int oy) {
    p_glBindFramebuffer(PSXGL_FRAMEBUFFER, s_eye.fbo[eye]);
    glViewport(0, 0, VRAM_W * s_eye.scale, VRAM_H * s_eye.scale);
    glEnable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    p_glUseProgram(s_blit_prog);
    p_glUniform1f(s_eye_blit_shift, s_eye.shift);
    p_glActiveTexture(PSXGL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, src);
    p_glUniform1i(s_uBlitSrc, 0);
    p_glUniform1i(s_uBlitMaskset, maskset);
    p_glUniform1i(s_uBlitSrcDiv, div);
    p_glUniform2i(s_uBlitSrcOff, ox, oy);
    p_glBindVertexArray(s_blit_vao);
    p_glBindBuffer(PSXGL_ARRAY_BUFFER, s_blit_vbo);
}
static void eye_blit_end(void) {
    p_glUniform1f(s_eye_blit_shift, s_shift_hr);
    hr_end();
}

/* CPU->VRAM uploads: s_up_tex already holds the pixels. */
static void eye_upload(const DirtyRect *r, int n) {
    if (!s_eye.on) return;
    for (int i = 0; i < 2; i++) {
        eye_blit_begin(i, s_up_tex, 0, s_eye.scale, 0, 0);
        for (int k = 0; k < n; k++) {
            eye_blit_quad(r[k].x0, r[k].y0, r[k].x1 - r[k].x0 + 1, r[k].y1 - r[k].y0 + 1);
            plain_stencil(0); p_glUniform1i(s_uBlitPass, 1); glDrawArrays(GL_TRIANGLES, 0, 6);
            plain_stencil(1); p_glUniform1i(s_uBlitPass, 2); glDrawArrays(GL_TRIANGLES, 0, 6);
        }
    }
    eye_blit_end();
}

/* VRAM->VRAM copy, each eye from its own pixels. Rect already clamped. */
static void eye_copy(int sx, int sy, int dx, int dy, int w, int h) {
    if (!s_eye.on) return;
    const int S = s_eye.scale;
    eye_stencil_ready();
    if (!scratch_ensure(w * S, h * S)) return;
    for (int i = 0; i < 2; i++) {
        glDisable(GL_SCISSOR_TEST);
        p_glBindFramebuffer(PSXGL_READ_FRAMEBUFFER, s_eye.fbo[i]);
        p_glBindFramebuffer(PSXGL_DRAW_FRAMEBUFFER, s_scratch_fbo);
        p_glBlitFramebuffer(sx * S, sy * S, (sx + w) * S, (sy + h) * S, 0, 0, w * S, h * S,
                            GL_COLOR_BUFFER_BIT, GL_NEAREST);
        eye_blit_begin(i, s_scratch_tex, s_mask_set, 1, -dx * S, -dy * S);
        eye_blit_quad(dx, dy, w, h);
        mask_stencil(s_mask_set); p_glUniform1i(s_uBlitPass, 1); glDrawArrays(GL_TRIANGLES, 0, 6);
        mask_stencil(1);          p_glUniform1i(s_uBlitPass, 2); glDrawArrays(GL_TRIANGLES, 0, 6);
    }
    eye_blit_end();
}

/* Fill of one unwrapped rect. Leaves an eye bound; callers rebind. */
static void eye_fill(int x, int y, int w, int h, float r, float g, float b) {
    if (!s_eye.on || w <= 0 || h <= 0) return;
    const int S = s_eye.scale;
    for (int i = 0; i < 2; i++) {
        p_glBindFramebuffer(PSXGL_FRAMEBUFFER, s_eye.fbo[i]);
        glEnable(GL_SCISSOR_TEST);
        glScissor(x * S, y * S, w * S, h * S);
        glClearColor(r, g, b, 0.0f);
        glClearStencil(0);
        glStencilMask(0xFF);
        glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    }
}

/* Before the swap: compose both eyes exactly as the window shows the picture
 * (same letterbox), so a point on the pair is the same point in the window. */
static void eye_compose(int gen, int dx, int dy, int w, int h, int ww, int wh,
                        int lx, int ly, int lw, int lh) {
    if (!s_eye.on || !s_eye.shm || ww <= 0 || wh <= 0) return;
    const int S = s_eye.scale, ow = EYE_OUT_W;
    int oh = (int)((int64_t)ow * wh / ww);
    if (oh < 1) oh = 1;
    if (oh > EYE_OUT_MAX_H) oh = EYE_OUT_MAX_H;
    if (!s_eye.out_fbo || s_eye.out_w != ow || s_eye.out_h != oh) {
        if (s_eye.out_fbo) p_glDeleteFramebuffers(1, &s_eye.out_fbo);
        if (s_eye.out_tex) glDeleteTextures(1, &s_eye.out_tex);
        s_eye.out_fbo = 0;
        s_eye.out_tex = make_tex(GL_RGBA8, ow * 2, oh, GL_RGBA, GL_UNSIGNED_BYTE);
        if (!make_fbo(&s_eye.out_fbo, s_eye.out_tex, 0)) { s_eye.out_fbo = 0; return; }
        s_eye.out_w = ow; s_eye.out_h = oh;
        for (int k = 0; k < 2; k++) {
            p_glBindBuffer(0x88EB /* PIXEL_PACK_BUFFER */, s_eye.pbo[k]);
            p_glBufferData(0x88EB, (ptrdiff_t)ow * 2 * oh * 4, NULL, 0x88E1 /* STREAM_READ */);
            s_eye.pending[k] = 0;
        }
        p_glBindBuffer(0x88EB, 0);
    }
    const int x0 = (int)((int64_t)lx * ow / ww), x1 = (int)((int64_t)(lx + lw) * ow / ww);
    const int y0 = (int)((int64_t)ly * oh / wh), y1 = (int)((int64_t)(ly + lh) * oh / wh);
    glDisable(GL_SCISSOR_TEST);
    p_glBindFramebuffer(PSXGL_DRAW_FRAMEBUFFER, s_eye.out_fbo);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);
    for (int i = 0; i < 2; i++) {
        p_glBindFramebuffer(PSXGL_READ_FRAMEBUFFER, s_eye.fbo[i]);
        p_glBlitFramebuffer(dx * S, dy * S, (dx + w) * S, (dy + h) * S,
                            ow * i + x0, y0, ow * i + x1, y1, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    }
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);   /* alpha held the PS1 mask bit */
    glClear(GL_COLOR_BUFFER_BIT);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    /* Row 0 is the PS1's top row, so the bytes come out top first. */
    p_glBindFramebuffer(PSXGL_READ_FRAMEBUFFER, s_eye.out_fbo);
    p_glBindBuffer(0x88EB, s_eye.pbo[gen]);
    glReadPixels(0, 0, ow * 2, oh, GL_BGRA, GL_UNSIGNED_BYTE, (void *)0);
    p_glBindBuffer(0x88EB, 0);
    p_glBindFramebuffer(PSXGL_READ_FRAMEBUFFER, 0);
    p_glBindFramebuffer(PSXGL_DRAW_FRAMEBUFFER, 0);
    s_eye.pending[gen] = 1;
}

/* After the swap: hand the pair to the viewer. */
static void eye_publish(int gen) {
    EyeShared *m = s_eye.shm;
    if (!s_eye.on || !m || !s_eye.pending[gen]) return;
    s_eye.pending[gen] = 0;
    const size_t bytes = (size_t)s_eye.out_w * 2 * (size_t)s_eye.out_h * 4;
    const uint32_t slot = (m->latest + 1) % EYE_SLOTS;
    p_glBindBuffer(0x88EB, s_eye.pbo[gen]);
    const void *px = p_glMapBuffer(0x88EB, 0x88B8 /* READ_ONLY */);
    if (px) {
        memcpy((uint8_t *)m + EYE_HDR_BYTES + (size_t)slot * EYE_SLOT_BYTES, px, bytes);
        p_glUnmapBuffer(0x88EB);
        m->eye_w = (uint32_t)s_eye.out_w; m->eye_h = (uint32_t)s_eye.out_h;
        __atomic_store_n(&m->latest, slot, __ATOMIC_RELEASE);
        __atomic_store_n(&m->frame, m->frame + 1, __ATOMIC_RELEASE);
        __atomic_store_n(&m->live, 1u, __ATOMIC_RELEASE);
    }
    p_glBindBuffer(0x88EB, 0);
}

/* ---- in-between frames (frame generation, render thread) ----
 * fg_generate redraws a recorded frame from an in-between camera through the
 * normal batches, so pointing the eyes at spare surfaces for that long draws
 * the in-between pair too. The real eyes are not touched. */
static int eye_fg_ensure(void) {
    if (s_eye.gen_fbo[0] && s_eye.gen_fbo[1]) return 1;
    const int W = VRAM_W * s_eye.scale, H = VRAM_H * s_eye.scale;
    while (glGetError() != GL_NO_ERROR) {}
    for (int i = 0; i < 2; i++) {
        s_eye.gen_tex[i] = make_tex(GL_RGBA8, W, H, GL_RGBA, GL_UNSIGNED_BYTE);
        p_glGenRenderbuffers(1, &s_eye.gen_rb[i]);
        p_glBindRenderbuffer(PSXGL_RENDERBUFFER, s_eye.gen_rb[i]);
        p_glRenderbufferStorage(PSXGL_RENDERBUFFER, PSXGL_DEPTH24_STENCIL8, W, H);
        p_glBindRenderbuffer(PSXGL_RENDERBUFFER, 0);
        if (glGetError() != GL_NO_ERROR || !make_fbo(&s_eye.gen_fbo[i], s_eye.gen_tex[i], s_eye.gen_rb[i])) {
            s_eye.gen_fbo[i] = 0;
            return 0;
        }
        fg_surface_warm(s_eye.gen_fbo[i]);
    }
    return 1;
}
static void eye_fg_swap(void) {
    for (int i = 0; i < 2; i++) {
        GLuint f = s_eye.fbo[i], t = s_eye.tex[i], r = s_eye.rb[i];
        s_eye.fbo[i] = s_eye.gen_fbo[i]; s_eye.tex[i] = s_eye.gen_tex[i]; s_eye.rb[i] = s_eye.gen_rb[i];
        s_eye.gen_fbo[i] = f; s_eye.gen_tex[i] = t; s_eye.gen_rb[i] = r;
    }
}
/* Start from the newer real pair's picture (sx, sy), where the redrawn frame's
 * own buffer is (dx, dy). Returns 0 when no pair can be drawn. */
static int eye_fg_begin(int sx, int sy, int dx, int dy, int w, int h) {
    if (!s_eye.on || !eye_fg_ensure()) return 0;
    const int S = s_eye.scale;
    for (int i = 0; i < 2; i++)
        fg_blit2(s_eye.fbo[i], s_eye.gen_fbo[i], sx * S, sy * S, dx * S, dy * S, w * S, h * S);
    eye_fg_swap();
    s_eye.gen_stencil = s_eye.stencil_valid;
    s_eye.stencil_valid = 0;
    s_eye.gen_active = 1;
    return 1;
}
/* A strip the in-between camera has no picture for: the newer real pair's. */
static void eye_fg_strip(int x, int sy, int dy, int w, int h) {
    if (!s_eye.gen_active) return;
    const int S = s_eye.scale;
    for (int i = 0; i < 2; i++)
        fg_blit2(s_eye.gen_fbo[i], s_eye.fbo[i], x * S, sy * S, x * S, dy * S, w * S, h * S);
}
static void eye_fg_end(void) {
    if (!s_eye.gen_active) return;
    eye_fg_swap();
    s_eye.stencil_valid = s_eye.gen_stencil;
    s_eye.gen_active = 0;
}

/* The window shows something that has no pair (a movie, a blank screen). */
static void eye_present_flat(void) {
    eye_poll();
    if (s_eye.shm) __atomic_store_n(&s_eye.shm->live, 0u, __ATOMIC_RELEASE);
}
