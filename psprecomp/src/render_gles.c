/* psprecomp -- OpenGL ES 3.0 render backend (Nintendo Switch).
 *
 * The Switch has no Vulkan driver, and the software rasterizer is far too slow
 * for 60 fps there. This backend implements the same `psp_render_backend`
 * interface on GLES3: every draw is rasterized by the GPU into a 480x272
 * colour/depth FBO, with the GE pixel pipeline (texture function, colour test,
 * alpha test, depth test, blend, clear mode) done by a fragment shader ported
 * from shaders/psp.frag. Textures are decoded on the CPU through the shared
 * psp_tex_fetch() and cached by content.
 *
 * All GL calls run on one worker thread. The GE thread and the guest CPU
 * thread enqueue commands (draws carry a copy of the vertices, state and CLUT).
 *
 * Two presentation modes share that thread:
 *
 *  - Desktop (and any build without PSPRECOMP_GLES_OWN_PRESENT): present()
 *    waits for the frame to be read back into a CPU buffer, so the SDL window
 *    path in window.c is unchanged: it shows the buffer like any other frame.
 *    before a batch of draws the dirty rectangle is uploaded from guest VRAM
 *    into the FBO, and after the batch it is read back to guest VRAM, so the
 *    CPU sees what the GE drew and vice versa. The presented frame is copied
 *    from guest VRAM.
 *
 *  - Switch (PSPRECOMP_GLES_OWN_PRESENT): the worker owns SDL's window surface
 *    with one ES3 context, draws into the FBO and presents by blitting the FBO
 *    to the window and swapping. Nothing is read back to guest VRAM per batch:
 *    the frame exists only on the GPU, which is what the console display wants
 *    anyway, and it keeps GPU readback (slow, and broken in some emulators)
 *    out of the per-draw path.
 */

#include "psprecomp/render.h"
#include "psprecomp/mem.h"
#include "psprecomp/log.h"
#include "psprecomp/perf.h"
#include "psprecomp/hle.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include <pthread.h>
#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#ifdef PSPRECOMP_GLES_OWN_PRESENT
#include <SDL.h>           /* the window and its EGL surface: the direct present */
#include "psprecomp/window.h"
#endif

#define FB_W 480
#define FB_H 272

#define TEX_BPP_GL { 16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8 }

/* ---- colour helpers ------------------------------------------------------ */

static uint32_t gl_color_pack(uint32_t c, int fmt) {
    const uint32_t r = c & 0xFF, g = (c >> 8) & 0xFF, b = (c >> 16) & 0xFF, a = (c >> 24) & 0xFF;
    switch (fmt) {
    case 0:  return (r >> 3) | ((g >> 2) << 5) | ((b >> 3) << 11);
    case 1:  return (r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10) | ((a >> 7) << 15);
    case 2:  return (r >> 4) | ((g >> 4) << 4) | ((b >> 4) << 8) | ((a >> 4) << 12);
    default: return c;
    }
}

static uint64_t gl_fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < n; i++) { h ^= (uint64_t)p[i]; h *= 1099511628211ull; }
    return h;
}

static uint64_t gl_hash_full(const uint8_t *p, size_t n) {
    const uint64_t K = 0x9E3779B97F4A7C15ull;
    uint64_t h0 = 0x243F6A8885A308D3ull, h1 = 0x13198A2E03707344ull,
             h2 = 0xA4093822299F31D0ull, h3 = 0x082EFA98EC4E6C89ull;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w[4];
        memcpy(w, p + i, 32);
        h0 = (h0 ^ w[0]) * K; h0 ^= h0 >> 29;
        h1 = (h1 ^ w[1]) * K; h1 ^= h1 >> 29;
        h2 = (h2 ^ w[2]) * K; h2 ^= h2 >> 29;
        h3 = (h3 ^ w[3]) * K; h3 ^= h3 >> 29;
    }
    uint64_t h = h0 ^ (h1 * 3) ^ (h2 * 5) ^ (h3 * 7);
    for (; i < n; i++) { h = (h ^ p[i]) * K; h ^= h >> 31; }
    return h ^ (uint64_t)n;
}

static uint32_t gl_tex_total_bytes(const psp_draw_state *st) {
    static const int bpp[11] = TEX_BPP_GL;
    if (st->tex_fmt == PSP_TPSM_DXT1 || st->tex_fmt == PSP_TPSM_DXT3 || st->tex_fmt == PSP_TPSM_DXT5) {
        uint32_t bw = st->tex_bw >= 4 ? (uint32_t)st->tex_bw / 4u : 1u;
        uint32_t hb = st->tex_h  >= 4 ? (uint32_t)st->tex_h  / 4u : 1u;
        return bw * hb * (st->tex_fmt == PSP_TPSM_DXT1 ? 8u : 16u);
    }
    if (st->tex_fmt >= 0 && st->tex_fmt <= PSP_TPSM_T32) {
        uint32_t rowb = (uint32_t)st->tex_bw * (uint32_t)bpp[st->tex_fmt] / 8u;
        if (st->tex_swizzle && rowb < 16) rowb = 16;
        uint32_t rows = (uint32_t)st->tex_h;
        if (st->tex_swizzle && (rows & 7u)) rows = (rows + 7u) & ~7u;
        return rowb * rows;
    }
    return 0;
}

/* Hash of the source bytes of a texture. Remembered per (address, format, size, swizzle)
 * with the write stamp of its pages (psp_mem_stamp), as the Vulkan backend does. */
#define GL_HASH_SETS 64
#define GL_HASH_WAYS 4
typedef struct { uint64_t stamp, hash; uint32_t addr; int fmt, bw, h, swz; } gl_hash_entry;
static gl_hash_entry g_hash_cache[GL_HASH_SETS * GL_HASH_WAYS];
static uint8_t g_hash_victim[GL_HASH_SETS];

static uint64_t gl_tex_hash_uncached(const psp_draw_state *st) {
    const uint32_t total = gl_tex_total_bytes(st);
    if (!total) return 0;
    const uint8_t *ptr = (const uint8_t *)psp_mem_ptr(st->tex_addr, total);
    if (ptr) return gl_hash_full(ptr, total);
    /* Straddles a region edge: hash row by row (or word by word). */
    uint64_t h = 14695981039346656037ull;
    static const int bpp[11] = TEX_BPP_GL;
    uint32_t rowb = (st->tex_fmt >= 0 && st->tex_fmt <= PSP_TPSM_T32)
                  ? (uint32_t)st->tex_bw * (uint32_t)bpp[st->tex_fmt] / 8u : 0;
    if (rowb > 0) {
        for (int y = 0; y < st->tex_h; y++) {
            uint32_t ra = st->tex_addr + (uint32_t)y * rowb;
            const uint8_t *rp = (const uint8_t *)psp_mem_ptr(ra, rowb);
            if (rp) { h ^= gl_hash_full(rp, rowb); h *= 1099511628211ull; }
            else for (uint32_t x = 0; x < rowb; x += 4) { h ^= psp_read32(ra + x); h *= 1099511628211ull; }
        }
    } else {
        for (uint32_t off = 0; off + 4 <= total; off += 4) { h ^= psp_read32(st->tex_addr + off); h *= 1099511628211ull; }
    }
    return h;
}

static uint64_t gl_tex_hash(const psp_draw_state *st) {
    const uint32_t total = gl_tex_total_bytes(st);
    if (!total) return 0;
    const uint64_t stamp = psp_mem_stamp(st->tex_addr, total);
    if (stamp == UINT64_MAX) return gl_tex_hash_uncached(st);
    const uint32_t set = (((st->tex_addr >> 4) * 2654435761u) ^ ((uint32_t)st->tex_h * 40503u) ^
                          ((uint32_t)st->tex_bw * 9973u) ^ ((uint32_t)st->tex_fmt * 31u)) >> 7 & (GL_HASH_SETS - 1);
    gl_hash_entry *ways = &g_hash_cache[set * GL_HASH_WAYS];
    for (int w = 0; w < GL_HASH_WAYS; w++) {
        gl_hash_entry *c = &ways[w];
        if (c->stamp == stamp && c->addr == st->tex_addr && c->fmt == st->tex_fmt &&
            c->bw == st->tex_bw && c->h == st->tex_h && c->swz == st->tex_swizzle)
            return c->hash;
    }
    const uint64_t hv = gl_tex_hash_uncached(st);
    gl_hash_entry *c = &ways[g_hash_victim[set]++ % GL_HASH_WAYS];
    c->stamp = stamp; c->hash = hv; c->addr = st->tex_addr;
    c->fmt = st->tex_fmt; c->bw = st->tex_bw; c->h = st->tex_h; c->swz = st->tex_swizzle;
    return hv;
}

/* ---- command queue ------------------------------------------------------- */

enum { CMD_SET_TARGET = 1, CMD_DRAW, CMD_FINISH, CMD_PRESENT, CMD_SHUTDOWN };

typedef struct {
    int prim, count;
    psp_draw_state st;
    int has_clut;
    uint8_t clut[1024];
    psp_vertex v[1];             /* count vertices follow */
} gles_draw_cmd;

typedef struct {
    uint32_t type, len;
} gles_hdr;

typedef struct {
    uint8_t *data;
    size_t len, cap;
} gl_buf;

static pthread_mutex_t g_q_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_q_cv = PTHREAD_COND_INITIALIZER;
static gl_buf g_q_prod, g_q_cons;      /* swapped under g_q_m */
static int g_q_shutdown;
static int g_present_done;
static int g_finish_pending;
static pthread_t g_thr;
static int g_thr_started;
static int g_ready;                    /* init result: 1 ok, -1 failed */

/* ---- shared between producer and GL thread ------------------------------- */

static uint32_t g_frame[FB_W * FB_H] __attribute__((aligned(16)));
static volatile int g_frame_ready;

static void q_push(uint32_t type, const void *payload, size_t len) {
    pthread_mutex_lock(&g_q_m);
    const size_t need = sizeof(gles_hdr) + len;
    if (g_q_prod.len + need > g_q_prod.cap) {
        size_t nc = g_q_prod.cap ? g_q_prod.cap * 2 : (1u << 20);
        while (nc < g_q_prod.len + need) nc *= 2;
        uint8_t *nd = (uint8_t *)realloc(g_q_prod.data, nc);
        if (!nd) { pthread_mutex_unlock(&g_q_m); return; }
        g_q_prod.data = nd; g_q_prod.cap = nc;
    }
    gles_hdr h = { type, (uint32_t)len };
    memcpy(g_q_prod.data + g_q_prod.len, &h, sizeof h);
    if (len) memcpy(g_q_prod.data + g_q_prod.len + sizeof h, payload, len);
    g_q_prod.len += need;
    pthread_cond_signal(&g_q_cv);
    pthread_mutex_unlock(&g_q_m);
}

/* ---- shaders ------------------------------------------------------------- */

static const char *k_vert_src =
"#version 300 es\n"
"precision highp float;\n"
"precision highp int;\n"
"layout(location = 0) in vec3 a_pos;\n"
"layout(location = 1) in vec4 a_color;\n"
"layout(location = 2) in vec2 a_uv;\n"
"out vec4 v_color;\n"
"out vec2 v_uv;\n"
"void main() {\n"
"    float z = clamp(a_pos.z, 0.0, 65535.0) / 65535.0;\n"
"    gl_Position = vec4(a_pos.x * (1.0 / 240.0) - 1.0,\n"
"                       a_pos.y * (1.0 / 136.0) - 1.0,\n"
"                       z * 2.0 - 1.0,\n"
"                       1.0);\n"
"    v_color = a_color;\n"
"    v_uv = a_uv;\n"
"}\n";

/* Port of psprecomp/shaders/psp.frag to GLSL ES 3.00 (uniforms instead of push constants). */
static const char *k_frag_src =
"#version 300 es\n"
"precision highp float;\n"
"precision highp int;\n"
"in vec4 v_color;\n"
"in vec2 v_uv;\n"
"out vec4 o_color;\n"
"uniform int u_tex_w;\n"
"uniform int u_tex_h;\n"
"uniform uint u_flags;\n"
"uniform uint u_tex_env;\n"
"uniform uint u_ctest_ref;\n"
"uniform uint u_ctest_mask;\n"
"uniform sampler2D u_tex;\n"
"const uint F_CLEAR = 1u;\n"
"const uint F_TEX = 2u;\n"
"const uint F_CLAMP_U = 4u;\n"
"const uint F_CLAMP_V = 8u;\n"
"const uint F_ALPHA = 128u;\n"
"const uint F_DOUBLE = 256u;\n"
"const uint F_ATEST = 512u;\n"
"const uint F_BILINEAR = 8192u;\n"
"ivec4 tap(ivec2 p) {\n"
"    if ((u_flags & F_CLAMP_U) != 0u) p.x = clamp(p.x, 0, u_tex_w - 1);\n"
"    else p.x = p.x & (u_tex_w - 1);\n"
"    if ((u_flags & F_CLAMP_V) != 0u) p.y = clamp(p.y, 0, u_tex_h - 1);\n"
"    else p.y = p.y & (u_tex_h - 1);\n"
"    return ivec4(clamp(texelFetch(u_tex, p, 0) * 255.0 + 0.5, 0.0, 255.0));\n"
"}\n"
"int div255(int x) { return (x + 1 + ((x + 1) >> 8)) >> 8; }\n"
"int wrap_x(int x) { return (u_flags & F_CLAMP_U) != 0u ? clamp(x, 0, u_tex_w - 1) : (x & (u_tex_w - 1)); }\n"
"int wrap_y(int y) { return (u_flags & F_CLAMP_V) != 0u ? clamp(y, 0, u_tex_h - 1) : (y & (u_tex_h - 1)); }\n"
"vec4 tapf(int x, int y) {\n"
"    return floor(clamp(texelFetch(u_tex, ivec2(x, y), 0) * 255.0 + 0.5, 0.0, 255.0));\n"
"}\n"
"ivec4 sample_bilinear(vec2 uv) {\n"
"    vec2 p = uv - vec2(0.5);\n"
"    vec2 f0 = floor(p);\n"
"    vec2 f = p - f0;\n"
"    ivec2 i0 = ivec2(f0);\n"
"    int x0 = wrap_x(i0.x), x1 = wrap_x(i0.x + 1);\n"
"    int y0 = wrap_y(i0.y), y1 = wrap_y(i0.y + 1);\n"
"    vec4 c00 = tapf(x0, y0), c10 = tapf(x1, y0), c01 = tapf(x0, y1), c11 = tapf(x1, y1);\n"
"    vec4 top = floor(c00 + (c10 - c00) * f.x + 0.5);\n"
"    vec4 bot = floor(c01 + (c11 - c01) * f.x + 0.5);\n"
"    return ivec4(floor(top + (bot - top) * f.y + 0.5));\n"
"}\n"
"bool is_key(vec4 t) {\n"
"    uint mask = u_ctest_mask & 0x00FFFFFFu;\n"
"    uint rgb = uint(t.r) | (uint(t.g) << 8) | (uint(t.b) << 16);\n"
"    return (rgb & mask) == ((u_ctest_ref & 0x00FFFFFFu) & mask);\n"
"}\n"
"ivec4 sample_keyed(vec2 uv) {\n"
"    vec4 nr = tapf(wrap_x(int(floor(uv.x))), wrap_y(int(floor(uv.y))));\n"
"    if (is_key(nr)) return ivec4(nr);\n"
"    vec2 p = uv - vec2(0.5);\n"
"    vec2 f0 = floor(p);\n"
"    vec2 f = p - f0;\n"
"    ivec2 i0 = ivec2(f0);\n"
"    int x0 = wrap_x(i0.x), x1 = wrap_x(i0.x + 1);\n"
"    int y0 = wrap_y(i0.y), y1 = wrap_y(i0.y + 1);\n"
"    vec4 c00 = tapf(x0, y0), c10 = tapf(x1, y0), c01 = tapf(x0, y1), c11 = tapf(x1, y1);\n"
"    float w00 = is_key(c00) ? 0.0 : (1.0 - f.x) * (1.0 - f.y);\n"
"    float w10 = is_key(c10) ? 0.0 : f.x * (1.0 - f.y);\n"
"    float w01 = is_key(c01) ? 0.0 : (1.0 - f.x) * f.y;\n"
"    float w11 = is_key(c11) ? 0.0 : f.x * f.y;\n"
"    return ivec4(floor((c00 * w00 + c10 * w10 + c01 * w01 + c11 * w11) / (w00 + w10 + w01 + w11) + 0.5));\n"
"}\n"
"ivec4 combine(ivec4 t, ivec4 c) {\n"
"    uint fmt = (u_flags >> 4) & 7u;\n"
"    bool use_alpha = (u_flags & F_ALPHA) != 0u;\n"
"    int r, g, b, a;\n"
"    if (fmt == 0u) {\n"
"        r = div255(t.r * c.r + 127); g = div255(t.g * c.g + 127); b = div255(t.b * c.b + 127);\n"
"        a = use_alpha ? div255(t.a * c.a + 127) : c.a;\n"
"    } else if (fmt == 1u) {\n"
"        if (use_alpha) {\n"
"            r = div255(t.r * t.a + c.r * (255 - t.a) + 127);\n"
"            g = div255(t.g * t.a + c.g * (255 - t.a) + 127);\n"
"            b = div255(t.b * t.a + c.b * (255 - t.a) + 127);\n"
"        } else { r = t.r; g = t.g; b = t.b; }\n"
"        a = c.a;\n"
"    } else if (fmt == 2u) {\n"
"        int er = int(u_tex_env & 255u), eg = int((u_tex_env >> 8) & 255u), eb = int((u_tex_env >> 16) & 255u);\n"
"        r = div255(c.r * (255 - t.r) + er * t.r + 127);\n"
"        g = div255(c.g * (255 - t.g) + eg * t.g + 127);\n"
"        b = div255(c.b * (255 - t.b) + eb * t.b + 127);\n"
"        a = use_alpha ? div255(t.a * c.a + 127) : c.a;\n"
"    } else if (fmt == 3u) {\n"
"        r = t.r; g = t.g; b = t.b; a = use_alpha ? t.a : c.a;\n"
"    } else {\n"
"        r = t.r + c.r; g = t.g + c.g; b = t.b + c.b;\n"
"        a = use_alpha ? div255(t.a * c.a + 127) : c.a;\n"
"    }\n"
"    if ((u_flags & F_DOUBLE) != 0u) { r *= 2; g *= 2; b *= 2; }\n"
"    return ivec4(r, g, b, a);\n"
"}\n"
"void main() {\n"
"    ivec4 c = ivec4(clamp(v_color * 255.0 + 0.5, 0.0, 255.0));\n"
"    ivec4 outc = c;\n"
"    bool textured = (u_flags & F_CLEAR) == 0u && (u_flags & F_TEX) != 0u && u_tex_w > 0 && u_tex_h > 0;\n"
"    if (textured) {\n"
"        ivec4 t;\n"
"        if ((u_flags & F_BILINEAR) == 0u) t = tap(ivec2(floor(v_uv)));\n"
"        else if ((u_ctest_ref & 0x80000000u) != 0u && ((u_ctest_ref >> 24) & 3u) == 3u) t = sample_keyed(v_uv);\n"
"        else t = sample_bilinear(v_uv);\n"
"        outc = clamp(combine(t, c), ivec4(0), ivec4(255));\n"
"    }\n"
"    if ((u_flags & F_CLEAR) == 0u && (u_ctest_ref & 0x80000000u) != 0u) {\n"
"        uint cf = (u_ctest_ref >> 24) & 3u;\n"
"        uint mask = u_ctest_mask & 0x00FFFFFFu;\n"
"        uint rgb = uint(outc.r) | (uint(outc.g) << 8) | (uint(outc.b) << 16);\n"
"        uint msrc = rgb & mask, mref = (u_ctest_ref & 0x00FFFFFFu) & mask;\n"
"        bool cpass;\n"
"        if (cf == 0u) cpass = false; else if (cf == 1u) cpass = true;\n"
"        else if (cf == 2u) cpass = (msrc == mref); else cpass = (msrc != mref);\n"
"        if (!cpass) discard;\n"
"    }\n"
"    if ((u_flags & F_ATEST) != 0u) {\n"
"        uint f = (u_flags >> 10) & 7u;\n"
"        int ref = int((u_flags >> 16) & 255u);\n"
"        int mask = int((u_flags >> 24) & 255u);\n"
"        int a = outc.a & mask, rr = ref & mask;\n"
"        bool pass;\n"
"        if (f == 0u) pass = false; else if (f == 1u) pass = true;\n"
"        else if (f == 2u) pass = (a == rr); else if (f == 3u) pass = (a != rr);\n"
"        else if (f == 4u) pass = (a < rr); else if (f == 5u) pass = (a <= rr);\n"
"        else if (f == 6u) pass = (a > rr); else pass = (a >= rr);\n"
"        if (!pass) discard;\n"
"    }\n"
"    o_color = vec4(outc) * (1.0 / 255.0);\n"
"}\n";

/* ---- GL objects (GL thread only) ----------------------------------------- */

static EGLDisplay g_egl_dpy = EGL_NO_DISPLAY;
static EGLContext g_egl_ctx = EGL_NO_CONTEXT;
static EGLSurface g_egl_surf = EGL_NO_SURFACE;
static int g_egl_surfaceless;

#ifdef PSPRECOMP_GLES_OWN_PRESENT
/* Direct present (Switch). SDL's window surface is made current on the GL
 * thread with an ES3 context and used for both drawing the FBO and swapping
 * the finished frame to the screen. */
static SDL_Window *g_dp_win;
static SDL_GLContext g_dp_ctx;
static GLuint g_dp_prog, g_dp_vao, g_dp_vbo;
static GLint g_dp_u_rect = -1, g_dp_u_tex = -1;
static int g_dp_ok;
static GLuint g_ov_tex;              /* 480x272 overlay / composited frame texture */
static uint64_t g_ov_tex_gen;        /* generation currently uploaded in g_ov_tex (0 = none) */
#endif
static int g_present_owned;        /* the worker presents itself; no readback per batch */

static GLuint g_prog, g_vao, g_vbo, g_fbo, g_color_tex, g_depth_tex;
static int g_depth_tex_ok;
static GLint u_tex_w = -1, u_tex_h = -1, u_flags = -1, u_tex_env = -1, u_ctest_ref = -1, u_ctest_mask = -1, u_tex = -1;


/* current guest target (as last set by set_target) */
static uint32_t g_tgt_addr, g_tgt_stride;
static int g_tgt_fmt = 3;

/* ---- vertex staging ------------------------------------------------------ */

typedef struct { float x, y, z; uint32_t rgba; float u, v; } gl_vertex;
static gl_vertex *g_vbuf;
static int g_vbuf_cap;
static uint8_t *g_rb_tmp;          /* readback scratch: FB_W * FB_H * 4 */
static uint8_t *g_zb_tmp;          /* depth readback scratch: FB_W * FB_H * 2 */

static int vbuf_reserve(int n) {
    if (n <= g_vbuf_cap) return 1;
    int nc = g_vbuf_cap ? g_vbuf_cap * 2 : 4096;
    while (nc < n) nc *= 2;
    gl_vertex *nv = (gl_vertex *)realloc(g_vbuf, (size_t)nc * sizeof *nv);
    if (!nv) return 0;
    g_vbuf = nv; g_vbuf_cap = nc;
    return 1;
}

/* ---- texture cache ------------------------------------------------------- */

#define GL_TEX_CACHE 512

typedef struct {
    int used;
    GLuint tex;
    uint32_t addr;
    int bw, w, h, fmt, swizzle;
    uint32_t clut_meta;
    uint64_t clut_hash, data_hash;
    uint64_t last_used;
    int img_w, img_h;
} gl_tex_entry;

static gl_tex_entry g_tex[GL_TEX_CACHE];
static uint64_t g_use_tick;
static int g_white_slot = -1, g_magenta_slot = -1;

static void gl_tex_set_params(void) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static int gl_tex_make_solid(uint32_t rgba) {
    GLuint t = 0;
    glGenTextures(1, &t);
    if (!t) return -1;
    glBindTexture(GL_TEXTURE_2D, t);
    gl_tex_set_params();
    uint32_t px = rgba;
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &px);
    for (int i = 0; i < GL_TEX_CACHE; i++) {
        if (g_tex[i].used) continue;
        g_tex[i].used = 1; g_tex[i].tex = t;
        g_tex[i].img_w = g_tex[i].img_h = 1;
        g_tex[i].w = g_tex[i].h = 1;
        g_tex[i].last_used = ++g_use_tick;
        return i;
    }
    return -1;
}

/* Resolve the draw's texture: returns the cache slot, uploading/decoding when content changed. */
static int gl_resolve_texture(const psp_draw_state *st) {
    if (st->clear || !st->tex_enable) {
        g_tex[g_white_slot].last_used = ++g_use_tick;
        return g_white_slot;
    }
    if (st->tex_fmt > PSP_TPSM_DXT5 || st->tex_w <= 0 || st->tex_h <= 0 || st->tex_bw <= 0) {
        (void)psp_tex_fetch(st, 0, 0);
        g_tex[g_magenta_slot].last_used = ++g_use_tick;
        return g_magenta_slot;
    }
    const int is_indexed = (st->tex_fmt >= PSP_TPSM_T4 && st->tex_fmt <= PSP_TPSM_T32);
    const uint32_t clut_meta = is_indexed
        ? ((uint32_t)(st->clut_fmt & 3) | ((uint32_t)(st->clut_shift & 0x1F) << 2) |
           ((uint32_t)(st->clut_mask & 0xFF) << 8) | ((uint32_t)(st->clut_start & 0x1F) << 16))
        : 0;
    const uint64_t data_hash = gl_tex_hash(st);
    const uint64_t clut_hash = (is_indexed && st->clut) ? gl_fnv1a(st->clut, 1024) : 0;
    const uint32_t addr = st->tex_addr & PSP_ADDR_MASK;

    int free_slot = -1, lru_slot = 0;
    uint64_t lru_tick = UINT64_MAX;
    for (int i = 0; i < GL_TEX_CACHE; i++) {
        gl_tex_entry *e = &g_tex[i];
        if (!e->used) { if (free_slot < 0) free_slot = i; continue; }
        if (e->addr == addr && e->bw == st->tex_bw && e->w == st->tex_w && e->h == st->tex_h &&
            e->fmt == st->tex_fmt && e->swizzle == st->tex_swizzle &&
            e->clut_meta == clut_meta && e->clut_hash == clut_hash && e->data_hash == data_hash) {
            e->last_used = ++g_use_tick;
            return i;
        }
        if (e->last_used < lru_tick) { lru_tick = e->last_used; lru_slot = i; }
    }
    int slot = free_slot >= 0 ? free_slot : lru_slot;
    gl_tex_entry *e = &g_tex[slot];
    const int w = st->tex_w, h = st->tex_h;
    if (!e->tex) {
        glGenTextures(1, &e->tex);
        if (!e->tex) return g_white_slot;
        e->img_w = e->img_h = 0;
    }
    uint32_t *px = (uint32_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!px) return g_white_slot;
    if (!st->tex_swizzle && st->tex_fmt == PSP_TPSM_8888) {
        for (int y = 0; y < h; y++) {
            uint32_t row_addr = addr + (uint32_t)(y * st->tex_bw) * 4u;
            const void *src = psp_mem_ptr(row_addr, (uint32_t)w * 4u);
            if (src) memcpy(px + (size_t)y * (size_t)w, src, (size_t)w * 4u);
            else for (int x = 0; x < w; x++) px[(size_t)y * (size_t)w + (size_t)x] = psp_tex_fetch(st, x, y);
        }
    } else {
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) px[(size_t)y * (size_t)w + (size_t)x] = psp_tex_fetch(st, x, y);
    }
    glBindTexture(GL_TEXTURE_2D, e->tex);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (e->img_w != w || e->img_h != h) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        gl_tex_set_params();
        e->img_w = w; e->img_h = h;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    }
    free(px);
    e->used = 1;
    e->addr = addr; e->bw = st->tex_bw; e->w = w; e->h = h; e->fmt = st->tex_fmt; e->swizzle = st->tex_swizzle;
    e->clut_meta = clut_meta; e->clut_hash = clut_hash; e->data_hash = data_hash;
    e->last_used = ++g_use_tick;
    return slot;
}

/* ---- GE state -> GL ------------------------------------------------------ */

static GLenum gl_blend_factor(int code, int is_src, uint32_t fix, int *uses_const) {
    switch (code) {
    case 0: return is_src ? GL_DST_COLOR : GL_SRC_COLOR;
    case 1: return is_src ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_SRC_COLOR;
    case 2: case 6: return GL_SRC_ALPHA;
    case 3: case 7: return GL_ONE_MINUS_SRC_ALPHA;
    case 4: case 8: return GL_DST_ALPHA;
    case 5: case 9: return GL_ONE_MINUS_DST_ALPHA;
    default:
        if ((fix & 0xFFFFFFu) == 0) return GL_ZERO;
        if ((fix & 0xFFFFFFu) == 0xFFFFFFu) return GL_ONE;
        if (uses_const) *uses_const = 1;
        return GL_CONSTANT_COLOR;
    }
}

static GLenum gl_blend_op(int op) {
    switch (op) {
    case 1: return GL_FUNC_SUBTRACT;
    case 2: return GL_FUNC_REVERSE_SUBTRACT;
    case 3: return GL_MIN;
    case 4: return GL_MAX;
    default: return GL_FUNC_ADD;
    }
}

static GLenum gl_depth_func(int f) {
    static const GLenum m[8] = { GL_NEVER, GL_ALWAYS, GL_EQUAL, GL_NOTEQUAL, GL_LESS, GL_LEQUAL, GL_GREATER, GL_GEQUAL };
    return m[f & 7];
}

static int g_nv;

static void put_vert(float x, float y, float z, uint32_t rgba, float u, float v) {
    gl_vertex *o = &g_vbuf[g_nv++];
    o->x = x; o->y = y; o->z = z; o->rgba = rgba; o->u = u; o->v = v;
}

static void emit_tri(const psp_vertex *a, const psp_vertex *b, const psp_vertex *c, int gouraud) {
    if (a->behind || b->behind || c->behind) return;
    int area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
    if (area == 0) return;
    uint32_t ca = gouraud ? a->rgba : c->rgba, cb = gouraud ? b->rgba : c->rgba;
    put_vert(a->fx, a->fy, a->z, ca, a->u, a->v);
    put_vert(b->fx, b->fy, b->z, cb, b->u, b->v);
    put_vert(c->fx, c->fy, c->z, c->rgba, c->u, c->v);
}

static void emit_sprite(const psp_vertex *a, const psp_vertex *b) {
    int x0 = a->x < b->x ? a->x : b->x, x1 = a->x > b->x ? a->x : b->x;
    int y0 = a->y < b->y ? a->y : b->y, y1 = a->y > b->y ? a->y : b->y;
    if (x0 == x1 || y0 == y1) return;
    float fx0 = a->x < b->x ? a->fx : b->fx, fx1 = a->x < b->x ? b->fx : a->fx;
    float fy0 = a->y < b->y ? a->fy : b->fy, fy1 = a->y < b->y ? b->fy : a->fy;
    float u0 = a->x < b->x ? a->u : b->u, u1 = a->x < b->x ? b->u : a->u;
    float v0 = a->y < b->y ? a->v : b->v, v1 = a->y < b->y ? b->v : a->v;
    uint32_t col = b->rgba; float z = b->z;
    put_vert(fx0, fy0, z, col, u0, v0);
    put_vert(fx1, fy0, z, col, u1, v0);
    put_vert(fx0, fy1, z, col, u0, v1);
    put_vert(fx1, fy0, z, col, u1, v0);
    put_vert(fx1, fy1, z, col, u1, v1);
    put_vert(fx0, fy1, z, col, u0, v1);
}

static void gl_exec_draw(const gles_draw_cmd *c) {
    const psp_draw_state *st = &c->st;
    int sx0 = st->sc_x0 < 0 ? 0 : st->sc_x0;
    int sy0 = st->sc_y0 < 0 ? 0 : st->sc_y0;
    int sx1 = st->sc_x1 >= FB_W ? FB_W - 1 : st->sc_x1;
    int sy1 = st->sc_y1 >= FB_H ? FB_H - 1 : st->sc_y1;
    if (sx0 > sx1 || sy0 > sy1 || c->count <= 0) return;
    if (!vbuf_reserve(3 * c->count + 6)) return;
    g_nv = 0;
    const psp_vertex *v = c->v;
    switch (c->prim) {
    case PSP_PRIM_SPRITES:
        for (int i = 0; i + 1 < c->count; i += 2) emit_sprite(&v[i], &v[i + 1]);
        break;
    case PSP_PRIM_TRIANGLES:
        for (int i = 0; i + 2 < c->count; i += 3) emit_tri(&v[i], &v[i + 1], &v[i + 2], st->gouraud);
        break;
    case PSP_PRIM_TRIANGLE_STRIP:
        for (int i = 0; i + 2 < c->count; i++) emit_tri(&v[i], &v[i + 1], &v[i + 2], st->gouraud);
        break;
    case PSP_PRIM_TRIANGLE_FAN:
        for (int i = 1; i + 1 < c->count; i++) emit_tri(&v[0], &v[i], &v[i + 1], st->gouraud);
        break;
    default:
        break;
    }
    if (g_nv == 0) return;

    const int have_z = (st->zaddr != 0 && st->zbw > 0);
    int tex_slot = gl_resolve_texture(st);
    const int bilinear = (psp_render_tex_filter < 0 ? st->tex_filter : psp_render_tex_filter) ? 1 : 0;
    uint32_t flags = (st->clear ? 1u : 0u) | (st->tex_enable ? 2u : 0u) |
                     (st->tex_clamp_u ? 4u : 0u) | (st->tex_clamp_v ? 8u : 0u) |
                     ((uint32_t)(st->tex_func & 7) << 4) | (st->tex_alpha ? 128u : 0u) |
                     (st->tex_double ? 256u : 0u) | (st->atest ? 512u : 0u) |
                     ((uint32_t)(st->atest_func & 7) << 10) | ((uint32_t)(st->atest_ref & 0xFF) << 16) |
                     ((uint32_t)(st->atest_mask & 0xFF) << 24) | (bilinear ? 8192u : 0u);
    uint32_t ctest_ref = (!st->clear && st->ctest_enable)
        ? ((st->ctest_ref & 0x00FFFFFFu) | ((uint32_t)(st->ctest_func & 3) << 24) | 0x80000000u) : 0u;
    uint32_t ctest_mask = (!st->clear && st->ctest_enable) ? (st->ctest_mask & 0x00FFFFFFu) : 0u;

    glUseProgram(g_prog);
    glUniform1i(u_tex_w, (!st->clear && st->tex_enable) ? st->tex_w : 0);
    glUniform1i(u_tex_h, (!st->clear && st->tex_enable) ? st->tex_h : 0);
    glUniform1ui(u_flags, flags);
    glUniform1ui(u_tex_env, st->tex_env);
    glUniform1ui(u_ctest_ref, ctest_ref);
    glUniform1ui(u_ctest_mask, ctest_mask);
    glUniform1i(u_tex, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_tex[tex_slot].tex);

    glEnable(GL_SCISSOR_TEST);
    glScissor(sx0, sy0, sx1 - sx0 + 1, sy1 - sy0 + 1);
    glViewport(0, 0, FB_W, FB_H);

    if (st->clear) {
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDepthMask((st->clear_depth && have_z) ? GL_TRUE : GL_FALSE);
        glColorMask(st->clear_color ? GL_TRUE : GL_FALSE, st->clear_color ? GL_TRUE : GL_FALSE,
                    st->clear_color ? GL_TRUE : GL_FALSE, st->clear_alpha ? GL_TRUE : GL_FALSE);
    } else {
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        if (st->blend) {
            int src_const = 0, dst_const = 0;
            GLenum sf = gl_blend_factor(st->blend_src, 1, st->blend_sfix, &src_const);
            GLenum df = gl_blend_factor(st->blend_dst, 0, st->blend_dfix, &dst_const);
            glEnable(GL_BLEND);
            glBlendFuncSeparate(sf, df, GL_ONE, GL_ZERO);
            glBlendEquationSeparate(gl_blend_op(st->blend_op), GL_FUNC_ADD);
            uint32_t fix = src_const ? st->blend_sfix : (dst_const ? st->blend_dfix : 0);
            glBlendColor((float)(fix & 0xFFu) / 255.0f, (float)((fix >> 8) & 0xFFu) / 255.0f,
                         (float)((fix >> 16) & 0xFFu) / 255.0f, 1.0f);
        } else {
            glDisable(GL_BLEND);
        }
        if (st->ztest && have_z) {
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(gl_depth_func(st->zfunc));
            glDepthMask(st->zwrite ? GL_TRUE : GL_FALSE);
        } else {
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
        }
    }

    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)g_nv * sizeof(gl_vertex)), g_vbuf, GL_STREAM_DRAW);
    const GLsizei stride = (GLsizei)sizeof(gl_vertex);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, (const void *)0);
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, (const void *)(uintptr_t)12);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride, (const void *)(uintptr_t)16);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    glDrawArrays(GL_TRIANGLES, 0, g_nv);
}


/* ---- framebuffer <-> guest VRAM ------------------------------------------ */

static int g_bz_ok, g_bzwrite;
static uint32_t g_bzaddr;
static int g_bzbw;

static void gl_fb_upload(int x0, int y0, int x1, int y1) {
    const int w = x1 - x0, h = y1 - y0;
    if (w <= 0 || h <= 0 || !g_tgt_addr || !g_tgt_stride) return;
    glBindTexture(GL_TEXTURE_2D, g_color_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (g_tgt_fmt == 3) {
        const uint32_t addr0 = g_tgt_addr + (uint32_t)(y0 * (int)g_tgt_stride + x0) * 4u;
        const uint32_t span = (uint32_t)((h - 1) * (int)g_tgt_stride + w) * 4u;
        const uint8_t *ptr = (const uint8_t *)psp_mem_ptr(addr0, span);
        if (ptr) {
            glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)g_tgt_stride);
            glTexSubImage2D(GL_TEXTURE_2D, 0, x0, y0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, ptr);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        } else {
            for (int y = 0; y < h; y++) {
                const uint32_t ra = g_tgt_addr + (uint32_t)((y0 + y) * (int)g_tgt_stride + x0) * 4u;
                for (int x = 0; x < w; x++) ((uint32_t *)g_rb_tmp)[y * w + x] = psp_read32(ra + (uint32_t)x * 4u);
            }
            glTexSubImage2D(GL_TEXTURE_2D, 0, x0, y0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, g_rb_tmp);
        }
    } else {
        for (int y = 0; y < h; y++) {
            const uint32_t ra = g_tgt_addr + (uint32_t)((y0 + y) * (int)g_tgt_stride + x0) * 2u;
            for (int x = 0; x < w; x++)
                ((uint32_t *)g_rb_tmp)[y * w + x] = psp_color_expand(psp_read16(ra + (uint32_t)x * 2u), g_tgt_fmt);
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, x0, y0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, g_rb_tmp);
    }
    if (g_bz_ok && g_depth_tex_ok && g_bzaddr && g_bzbw > 0) {
        glBindTexture(GL_TEXTURE_2D, g_depth_tex);
        const uint32_t za = g_bzaddr + (uint32_t)(y0 * g_bzbw + x0) * 2u;
        const uint32_t zspan = (uint32_t)((h - 1) * g_bzbw + w) * 2u;
        const uint8_t *zp = (const uint8_t *)psp_mem_ptr(za, zspan);
        if (zp) {
            glPixelStorei(GL_UNPACK_ROW_LENGTH, g_bzbw);
            glTexSubImage2D(GL_TEXTURE_2D, 0, x0, y0, w, h, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, zp);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        } else {
            for (int y = 0; y < h; y++) {
                const uint32_t ra = g_bzaddr + (uint32_t)((y0 + y) * g_bzbw + x0) * 2u;
                for (int x = 0; x < w; x++) ((uint16_t *)g_zb_tmp)[y * w + x] = psp_read16(ra + (uint32_t)x * 2u);
            }
            glTexSubImage2D(GL_TEXTURE_2D, 0, x0, y0, w, h, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, g_zb_tmp);
        }
    }
}

static void gl_fb_readback(int x0, int y0, int x1, int y1) {
    const int w = x1 - x0, h = y1 - y0;
    if (w <= 0 || h <= 0 || !g_tgt_addr || !g_tgt_stride) return;
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glReadPixels(x0, y0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, g_rb_tmp);
    if (g_tgt_fmt == 3) {
        for (int y = 0; y < h; y++) {
            const uint32_t ra = g_tgt_addr + (uint32_t)((y0 + y) * (int)g_tgt_stride + x0) * 4u;
            void *dst = psp_mem_ptr(ra, (uint32_t)w * 4u);
            if (dst) {
                memcpy(dst, g_rb_tmp + (size_t)y * (size_t)w * 4u, (size_t)w * 4u);
                psp_mem_note_write(ra, (uint32_t)w * 4u);
            } else {
                for (int x = 0; x < w; x++) psp_write32(ra + (uint32_t)x * 4u, ((const uint32_t *)g_rb_tmp)[y * w + x]);
            }
        }
    } else {
        for (int y = 0; y < h; y++) {
            const uint32_t ra = g_tgt_addr + (uint32_t)((y0 + y) * (int)g_tgt_stride + x0) * 2u;
            uint8_t *dst = (uint8_t *)psp_mem_ptr(ra, (uint32_t)w * 2u);
            for (int x = 0; x < w; x++) {
                uint16_t v = (uint16_t)gl_color_pack(((const uint32_t *)g_rb_tmp)[y * w + x], g_tgt_fmt);
                if (dst) memcpy(dst + x * 2, &v, 2); else psp_write16(ra + (uint32_t)x * 2u, v);
            }
            if (dst) psp_mem_note_write(ra, (uint32_t)w * 2u);
        }
    }
    if (g_bz_ok && g_bzwrite && g_depth_tex_ok && g_bzaddr && g_bzbw > 0) {
        glReadPixels(x0, y0, w, h, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, g_zb_tmp);
        for (int y = 0; y < h; y++) {
            const uint32_t ra = g_bzaddr + (uint32_t)((y0 + y) * g_bzbw + x0) * 2u;
            void *dst = psp_mem_ptr(ra, (uint32_t)w * 2u);
            if (dst) {
                memcpy(dst, g_zb_tmp + (size_t)y * (size_t)w * 2u, (size_t)w * 2u);
                psp_mem_note_write(ra, (uint32_t)w * 2u);
            } else {
                for (int x = 0; x < w; x++) psp_write16(ra + (uint32_t)x * 2u, ((const uint16_t *)g_zb_tmp)[y * w + x]);
            }
        }
    }
}

#ifdef PSPRECOMP_GLES_OWN_PRESENT
/* Direct present: draw the finished 480x272 FBO to the window's back buffer
 * (aspect fit, nearest) and swap. One context, one surface, GL thread only. */
static const char *k_blit_vert_src =
"#version 300 es\n"
"layout(location = 0) in vec2 a_pos;\n"
"uniform vec4 u_rect;\n"
"out vec2 v_uv;\n"
"void main() {\n"
"    vec2 p = u_rect.xy + a_pos * (u_rect.zw - u_rect.xy);\n"
"    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
"    v_uv = a_pos;\n"
"}\n";

static const char *k_blit_frag_src =
"#version 300 es\n"
"precision mediump float;\n"
"in vec2 v_uv;\n"
"uniform sampler2D u_tex;\n"
"out vec4 o_color;\n"
"void main() {\n"
"    o_color = texture(u_tex, vec2(v_uv.x, 1.0 - v_uv.y));\n"
"}\n";

static void gl_dp_present(void) {
    if (!g_dp_ok || !g_dp_win) return;
    int dw = FB_W, dh = FB_H;
    SDL_GL_GetDrawableSize(g_dp_win, &dw, &dh);
    if (dw <= 0 || dh <= 0) return;
    {
        static int logged;
        if (!logged) {
            int ww = 0, wh = 0;
            SDL_GetWindowSize(g_dp_win, &ww, &wh);
            psp_log("gles: present %dx%d (window %dx%d), direct on SDL's surface\n", dw, dh, ww, wh);
            logged = 1;
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, dw, dh);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    const float out_aspect = (float)dw / (float)dh;
    const float frame_aspect = (float)FB_W / (float)FB_H;
    float rw = 1.0f, rh = 1.0f;
    if (out_aspect > frame_aspect) rw = frame_aspect / out_aspect; else rh = out_aspect / frame_aspect;
    const float x0 = (1.0f - rw) * 0.5f, y0 = (1.0f - rh) * 0.5f;
    /* Host overlay (options / exit dialog, speed label and UI): static layers are
     * blended on the GPU; frame-dependent ones are composited on the CPU through
     * a readback and then shown as the base frame. */
    const uint32_t *ov_lay = NULL;
    int ov_box[4] = { 0, 0, 0, 0 };
    uint64_t ov_gen = 0;
    const int ov = psp_window_overlay_gpu(FB_W, FB_H, &ov_lay, ov_box, &ov_gen);
    GLuint base_tex = g_color_tex;
    if (ov == 2) {
        glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        glReadPixels(0, 0, FB_W, FB_H, GL_RGBA, GL_UNSIGNED_BYTE, g_rb_tmp);
        g_ov_tex_gen = 0;
        if (psp_window_overlay_apply((uint32_t *)g_rb_tmp, FB_W, FB_H)) {
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, g_ov_tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, FB_W, FB_H, GL_RGBA, GL_UNSIGNED_BYTE, g_rb_tmp);
            base_tex = g_ov_tex;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    glUseProgram(g_dp_prog);
    glUniform4f(g_dp_u_rect, x0, y0, x0 + rw, y0 + rh);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, base_tex);
    glUniform1i(g_dp_u_tex, 0);
    glBindVertexArray(g_dp_vao);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    if (ov == 1 && ov_lay) {
        if (ov_gen != g_ov_tex_gen) {
            glBindTexture(GL_TEXTURE_2D, g_ov_tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, FB_W, FB_H, GL_RGBA, GL_UNSIGNED_BYTE, ov_lay);
            g_ov_tex_gen = ov_gen;
        }
        int bx0 = ov_box[0] < 0 ? 0 : ov_box[0] > FB_W ? FB_W : ov_box[0];
        int by0 = ov_box[1] < 0 ? 0 : ov_box[1] > FB_H ? FB_H : ov_box[1];
        int bx1 = ov_box[2] < 0 ? 0 : ov_box[2] > FB_W ? FB_W : ov_box[2];
        int by1 = ov_box[3] < 0 ? 0 : ov_box[3] > FB_H ? FB_H : ov_box[3];
        if (bx1 > bx0 && by1 > by0) {
            const float sl = (x0 + (float)bx0 / FB_W * rw) * (float)dw;
            const float sr = (x0 + (float)bx1 / FB_W * rw) * (float)dw;
            const float sb = (y0 + (1.0f - (float)by1 / FB_H) * rh) * (float)dh;
            const float st = (y0 + (1.0f - (float)by0 / FB_H) * rh) * (float)dh;
            int sx0 = (int)floorf(sl), sy0 = (int)floorf(sb);
            int sx1 = (int)ceilf(sr), sy1 = (int)ceilf(st);
            if (sx0 < 0) sx0 = 0;
            if (sy0 < 0) sy0 = 0;
            if (sx1 > dw) sx1 = dw;
            if (sy1 > dh) sy1 = dh;
            if (sx1 > sx0 && sy1 > sy0) {
                glBindTexture(GL_TEXTURE_2D, g_ov_tex);
                glEnable(GL_BLEND);
                glBlendEquation(GL_FUNC_ADD);
                glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                glEnable(GL_SCISSOR_TEST);
                glScissor(sx0, sy0, sx1 - sx0, sy1 - sy0);
                glDrawArrays(GL_TRIANGLES, 0, 6);
                glDisable(GL_SCISSOR_TEST);
                glDisable(GL_BLEND);
            }
        }
    }
    glBindVertexArray(0);
    SDL_GL_SwapWindow(g_dp_win);
}
#endif

static void gl_present_frame(void) {
    if (g_present_owned) {
#ifdef PSPRECOMP_GLES_OWN_PRESENT
        gl_dp_present();
#endif
        return;
    }
    /* The presented frame is the display's current front buffer in guest VRAM
     * (the one the GE has been drawing into and the batch readbacks updated). */
    if (psp_display_read(g_frame) != 0) memset(g_frame, 0, sizeof g_frame);
    g_frame_ready = 1;
}

static void gl_run_batch(const uint8_t *data, size_t start, size_t end, int x0, int y0, int x1, int y1) {
    /* In the owned (Switch) mode the FBO is the frame: guest VRAM is stale
     * because nothing is read back, so uploading it would erase what was drawn. */
    if (!g_present_owned) gl_fb_upload(x0, y0, x1, y1);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glViewport(0, 0, FB_W, FB_H);
    for (size_t p = start; p < end; ) {
        const gles_hdr *h = (const gles_hdr *)(data + p);
        const gles_draw_cmd *c = (const gles_draw_cmd *)(data + p + sizeof(gles_hdr));
        gl_exec_draw(c);
        p += sizeof(gles_hdr) + h->len;
    }
    if (!g_present_owned) gl_fb_readback(x0, y0, x1, y1);
}

/* Returns 1 when a PRESENT was processed, -1 on shutdown. */
static int gl_process_work(const uint8_t *data, size_t len) {
    size_t pos = 0;
    int saw_present = 0;
    while (pos + sizeof(gles_hdr) <= len) {
        const gles_hdr *h = (const gles_hdr *)(data + pos);
        const uint8_t *pl = data + pos + sizeof(gles_hdr);
        if (h->type == CMD_SET_TARGET) {
            uint32_t vals[3];
            memcpy(vals, pl, sizeof vals);
            if (vals[0] != g_tgt_addr || vals[1] != g_tgt_stride || (int)vals[2] != g_tgt_fmt) {
                g_tgt_addr = vals[0]; g_tgt_stride = vals[1]; g_tgt_fmt = (int)vals[2];
            }
            pos += sizeof(gles_hdr) + h->len;
        } else if (h->type == CMD_FINISH) {
            if (g_finish_pending) {
                pthread_mutex_lock(&g_q_m);
                g_finish_pending = 0;
                pthread_cond_broadcast(&g_q_cv);
                pthread_mutex_unlock(&g_q_m);
            }
            pos += sizeof(gles_hdr) + h->len;
        } else if (h->type == CMD_PRESENT) {
            gl_present_frame();
            saw_present = 1;
            pos += sizeof(gles_hdr) + h->len;
        } else if (h->type == CMD_SHUTDOWN) {
            return -1;
        } else if (h->type == CMD_DRAW) {
            size_t j = pos;
            int have = 0, bx0 = FB_W, by0 = FB_H, bx1 = 0, by1 = 0;
            int bz = 0, bzw = 0, bzb = 0;
            uint32_t bza = 0;
            while (j + sizeof(gles_hdr) <= len) {
                const gles_hdr *dh = (const gles_hdr *)(data + j);
                if (dh->type != CMD_DRAW) break;
                const gles_draw_cmd *c = (const gles_draw_cmd *)(data + j + sizeof(gles_hdr));
                const psp_draw_state *st = &c->st;
                const int have_z = (st->zaddr != 0 && st->zbw > 0);
                const int uses_z = have_z && ((st->clear && st->clear_depth) || (!st->clear && st->ztest));
                if (uses_z && bz && (st->zaddr != bza || st->zbw != bzb)) break;
                int sx0 = st->sc_x0 < 0 ? 0 : st->sc_x0, sy0 = st->sc_y0 < 0 ? 0 : st->sc_y0;
                int sx1 = st->sc_x1 >= FB_W ? FB_W - 1 : st->sc_x1, sy1 = st->sc_y1 >= FB_H ? FB_H - 1 : st->sc_y1;
                if (sx0 <= sx1 && sy0 <= sy1 && c->count > 0) {
                    int mx0 = 1 << 30, mx1 = -(1 << 30), my0 = 1 << 30, my1 = -(1 << 30);
                    for (int i = 0; i < c->count; i++) {
                        int xa = (int)floorf(c->v[i].fx) - 1, xb = (int)ceilf(c->v[i].fx) + 1;
                        int ya = (int)floorf(c->v[i].fy) - 1, yb = (int)ceilf(c->v[i].fy) + 1;
                        if (xa < mx0) mx0 = xa;
                        if (xb > mx1) mx1 = xb;
                        if (ya < my0) my0 = ya;
                        if (yb > my1) my1 = yb;
                    }
                    if (mx0 < sx0) mx0 = sx0;
                    if (mx1 > sx1) mx1 = sx1;
                    if (my0 < sy0) my0 = sy0;
                    if (my1 > sy1) my1 = sy1;
                    if (mx0 <= mx1 && my0 <= my1) {
                        if (mx0 < bx0) bx0 = mx0;
                        if (my0 < by0) by0 = my0;
                        if (mx1 + 1 > bx1) bx1 = mx1 + 1;
                        if (my1 + 1 > by1) by1 = my1 + 1;
                        have = 1;
                    }
                }
                if (uses_z) {
                    if (!bz) { bz = 1; bza = st->zaddr; bzb = st->zbw; }
                    if (st->clear ? st->clear_depth : (st->ztest && st->zwrite)) bzw = 1;
                }
                j += sizeof(gles_hdr) + dh->len;
            }
            if (j == pos) { pos += sizeof(gles_hdr) + h->len; continue; }
            if (have) {
                g_bz_ok = bz; g_bzwrite = bzw; g_bzaddr = bza; g_bzbw = bzb;
                gl_run_batch(data, pos, j, bx0, by0, bx1, by1);
            }
            pos = j;
        } else {
            pos += sizeof(gles_hdr) + h->len;
        }
    }
    return saw_present;
}

/* ---- EGL / GL setup ------------------------------------------------------ */

#ifndef EGL_OPENGL_ES3_BIT
#define EGL_OPENGL_ES3_BIT EGL_OPENGL_ES3_BIT_KHR
#endif
#ifndef EGL_CONTEXT_CLIENT_VERSION
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#endif

static GLuint gl_compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        psp_log("gles: shader compile failed: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

#ifdef PSPRECOMP_GLES_OWN_PRESENT
/* Switch: SDL already made an EGL window surface on the console's nwindow
 * (SWITCH_CreateWindow needs SDL_WINDOW_OPENGL and creates it). Use that
 * surface here, on the GL thread, for rendering and presenting: one surface,
 * one context, no second GL context and no SDL renderer in parallel. */
static int gl_dp_init(void) {
    SDL_Window *win = (SDL_Window *)psp_window_sdl();
    if (!win) { psp_log("gles: no SDL window to present on\n"); return 0; }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    g_dp_ctx = SDL_GL_CreateContext(win);
    if (!g_dp_ctx) { psp_log("gles: SDL_GL_CreateContext failed: %s\n", SDL_GetError()); return 0; }
    g_dp_win = win;
    SDL_GL_SetSwapInterval(1);
    g_dp_ok = 1;
    g_present_owned = 1;
    return 1;
}
#endif

static int gl_egl_init(void) {
#ifdef PSPRECOMP_GLES_OWN_PRESENT
    if (gl_dp_init()) return 1;
    psp_log("gles: direct present unavailable; falling back to a surfaceless context (nothing will be shown)\n");
#endif
    g_egl_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_egl_dpy == EGL_NO_DISPLAY) { psp_log("gles: eglGetDisplay failed (0x%x)\n", (unsigned)eglGetError()); return 0; }
    EGLint maj = 0, min = 0;
    if (!eglInitialize(g_egl_dpy, &maj, &min)) {
        psp_log("gles: eglInitialize failed (0x%x)\n", (unsigned)eglGetError());
        g_egl_dpy = EGL_NO_DISPLAY;
        return 0;
    }
    const char *ext = eglQueryString(g_egl_dpy, EGL_EXTENSIONS);
    const int surfaceless = ext && strstr(ext, "EGL_KHR_surfaceless_context") != NULL;
    EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE
    };
    EGLConfig cfg = NULL;
    EGLint n = 0;
    if (!eglChooseConfig(g_egl_dpy, cfg_attr, &cfg, 1, &n) || n < 1) {
        EGLint cfg2[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE
        };
        if (!eglChooseConfig(g_egl_dpy, cfg2, &cfg, 1, &n) || n < 1) {
            psp_log("gles: eglChooseConfig failed (0x%x)\n", (unsigned)eglGetError());
            return 0;
        }
    }
    EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    g_egl_ctx = eglCreateContext(g_egl_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (g_egl_ctx == EGL_NO_CONTEXT) {
        EGLint ctx2[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
        g_egl_ctx = eglCreateContext(g_egl_dpy, cfg, EGL_NO_CONTEXT, ctx2);
    }
    if (g_egl_ctx == EGL_NO_CONTEXT) { psp_log("gles: eglCreateContext failed (0x%x)\n", (unsigned)eglGetError()); return 0; }
    if (surfaceless && eglMakeCurrent(g_egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g_egl_ctx)) {
        g_egl_surfaceless = 1;
        return 1;
    }
    EGLint pb[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    g_egl_surf = eglCreatePbufferSurface(g_egl_dpy, cfg, pb);
    if (g_egl_surf == EGL_NO_SURFACE || !eglMakeCurrent(g_egl_dpy, g_egl_surf, g_egl_surf, g_egl_ctx)) {
        psp_log("gles: eglMakeCurrent failed (0x%x)\n", (unsigned)eglGetError());
        return 0;
    }
    return 1;
}

static int gl_setup_objects(void) {
    GLuint vs = gl_compile(GL_VERTEX_SHADER, k_vert_src);
    GLuint fs = gl_compile(GL_FRAGMENT_SHADER, k_frag_src);
    if (!vs || !fs) return 0;
    g_prog = glCreateProgram();
    glAttachShader(g_prog, vs);
    glAttachShader(g_prog, fs);
    glLinkProgram(g_prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(g_prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetProgramInfoLog(g_prog, sizeof log, NULL, log);
        psp_log("gles: program link failed: %s\n", log);
        return 0;
    }
    u_tex_w = glGetUniformLocation(g_prog, "u_tex_w");
    u_tex_h = glGetUniformLocation(g_prog, "u_tex_h");
    u_flags = glGetUniformLocation(g_prog, "u_flags");
    u_tex_env = glGetUniformLocation(g_prog, "u_tex_env");
    u_ctest_ref = glGetUniformLocation(g_prog, "u_ctest_ref");
    u_ctest_mask = glGetUniformLocation(g_prog, "u_ctest_mask");
    u_tex = glGetUniformLocation(g_prog, "u_tex");

    glGenVertexArrays(1, &g_vao);
    glGenBuffers(1, &g_vbo);

    glGenTextures(1, &g_color_tex);
    glBindTexture(GL_TEXTURE_2D, g_color_tex);
    gl_tex_set_params();
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, FB_W, FB_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

    glGenTextures(1, &g_depth_tex);
    glBindTexture(GL_TEXTURE_2D, g_depth_tex);
    gl_tex_set_params();
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT16, FB_W, FB_H, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, NULL);
    g_depth_tex_ok = 1;

    glGenFramebuffers(1, &g_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_color_tex, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, g_depth_tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        /* Some drivers dislike a depth texture attachment: use a renderbuffer instead (depth then stays on the GPU only). */
        GLuint rb = 0;
        glGenRenderbuffers(1, &rb);
        glBindRenderbuffer(GL_RENDERBUFFER, rb);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, FB_W, FB_H);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        g_depth_tex_ok = 0;
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            psp_log("gles: framebuffer incomplete (0x%x)\n", (unsigned)glGetError());
            return 0;
        }
        psp_log("gles: depth texture attachment unusable; using a depth renderbuffer (guest depth buffer not shared)\n");
    }
    glDisable(GL_DITHER);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glClearColor(0, 0, 0, 0);
    glClearDepthf(1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    memset(g_tex, 0, sizeof g_tex);
    g_white_slot = gl_tex_make_solid(0xFFFFFFFFu);
    g_magenta_slot = gl_tex_make_solid(0xFFFF00FFu);
    if (g_white_slot < 0 || g_magenta_slot < 0) { psp_log("gles: cannot create solid textures\n"); return 0; }
#ifdef PSPRECOMP_GLES_OWN_PRESENT
    if (g_dp_ok) {
        GLuint bvs = gl_compile(GL_VERTEX_SHADER, k_blit_vert_src);
        GLuint bfs = gl_compile(GL_FRAGMENT_SHADER, k_blit_frag_src);
        if (!bvs || !bfs) return 0;
        g_dp_prog = glCreateProgram();
        glAttachShader(g_dp_prog, bvs);
        glAttachShader(g_dp_prog, bfs);
        glLinkProgram(g_dp_prog);
        glDeleteShader(bvs);
        glDeleteShader(bfs);
        GLint bok = 0;
        glGetProgramiv(g_dp_prog, GL_LINK_STATUS, &bok);
        if (!bok) {
            char log[1024];
            glGetProgramInfoLog(g_dp_prog, sizeof log, NULL, log);
            psp_log("gles: present program link failed: %s\n", log);
            return 0;
        }
        g_dp_u_rect = glGetUniformLocation(g_dp_prog, "u_rect");
        g_dp_u_tex = glGetUniformLocation(g_dp_prog, "u_tex");
        static const float quad[12] = { 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
                                        1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f };
        glGenVertexArrays(1, &g_dp_vao);
        glGenBuffers(1, &g_dp_vbo);
        glBindVertexArray(g_dp_vao);
        glBindBuffer(GL_ARRAY_BUFFER, g_dp_vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
        glEnableVertexAttribArray(0);
        glBindVertexArray(0);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        g_ov_tex = 0;
        glGenTextures(1, &g_ov_tex);
        glBindTexture(GL_TEXTURE_2D, g_ov_tex);
        gl_tex_set_params();
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, FB_W, FB_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        g_ov_tex_gen = 0;
    }
#endif
    return 1;
}

static void *gl_thread_main(void *arg) {
    (void)arg;
    /* EGL contexts are current per thread: all GL calls (setup included) happen here. */
    if (!gl_egl_init() || !gl_setup_objects()) {
        g_ready = -1;
        pthread_mutex_lock(&g_q_m);
        g_q_shutdown = 1;
        pthread_cond_broadcast(&g_q_cv);
        pthread_mutex_unlock(&g_q_m);
        return NULL;
    }
    const char *ver = (const char *)glGetString(GL_VERSION);
    const char *rend = (const char *)glGetString(GL_RENDERER);
    psp_log("gles: %s (%s), surfaceless %d, depth texture %d\n", ver ? ver : "?", rend ? rend : "?",
            g_egl_surfaceless, g_depth_tex_ok);
    g_ready = 1;
    pthread_mutex_lock(&g_q_m);
    pthread_cond_broadcast(&g_q_cv);
    pthread_mutex_unlock(&g_q_m);
    gl_buf work = { 0 };
    for (;;) {
        pthread_mutex_lock(&g_q_m);
        while (g_q_prod.len == 0 && !g_q_shutdown) pthread_cond_wait(&g_q_cv, &g_q_m);
        if (g_q_prod.len == 0 && g_q_shutdown) { pthread_mutex_unlock(&g_q_m); break; }
        const size_t n = g_q_prod.len;
        gl_buf tmp = work; work = g_q_prod; g_q_prod = tmp;
        g_q_prod.len = 0;
        work.len = n;
        pthread_mutex_unlock(&g_q_m);

        int r = gl_process_work(work.data, work.len);
        if (r < 0) break;
        if (r > 0) {
            pthread_mutex_lock(&g_q_m);
            g_present_done = 1;
            pthread_cond_broadcast(&g_q_cv);
            pthread_mutex_unlock(&g_q_m);
        }
    }
    free(work.data);
#ifdef PSPRECOMP_GLES_OWN_PRESENT
    if (g_dp_ctx) {
        SDL_GL_MakeCurrent(g_dp_win, NULL);
        SDL_GL_DeleteContext(g_dp_ctx);
        g_dp_ctx = NULL;
    }
#endif
    return NULL;
}

static int gles_init(int width, int height) {
    (void)width; (void)height;
    if (g_thr_started) return g_ready > 0 ? 0 : -1;
    g_rb_tmp = (uint8_t *)malloc((size_t)FB_W * FB_H * 4u);
    g_zb_tmp = (uint8_t *)malloc((size_t)FB_W * FB_H * 2u);
    if (!g_rb_tmp || !g_zb_tmp) { psp_log("gles: out of memory\n"); return -1; }
    g_ready = 0;
    if (pthread_create(&g_thr, NULL, gl_thread_main, NULL) != 0) {
        psp_log("gles: cannot start render thread\n");
        g_ready = -1;
        return -1;
    }
    g_thr_started = 1;
    pthread_mutex_lock(&g_q_m);
    while (g_ready == 0 && !g_q_shutdown) pthread_cond_wait(&g_q_cv, &g_q_m);
    pthread_mutex_unlock(&g_q_m);
    if (g_ready <= 0) { psp_log("gles: GL init failed\n"); g_ready = -1; return -1; }
    return 0;
}

static void gles_shutdown(void) {
    if (!g_thr_started) return;
    uint32_t type = CMD_SHUTDOWN;
    q_push(CMD_SHUTDOWN, NULL, 0);
    (void)type;
    pthread_mutex_lock(&g_q_m);
    g_q_shutdown = 1;
    pthread_cond_broadcast(&g_q_cv);
    pthread_mutex_unlock(&g_q_m);
    pthread_join(g_thr, NULL);
    g_thr_started = 0;
    g_q_shutdown = 0;
    g_present_done = 0;
    free(g_q_prod.data); g_q_prod.data = NULL; g_q_prod.len = g_q_prod.cap = 0;
    free(g_q_cons.data); g_q_cons.data = NULL; g_q_cons.len = g_q_cons.cap = 0;
#ifdef PSPRECOMP_GLES_OWN_PRESENT
    g_dp_ok = 0;
#endif
    g_present_owned = 0;
    if (g_egl_dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(g_egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (g_egl_surf != EGL_NO_SURFACE) eglDestroySurface(g_egl_dpy, g_egl_surf);
        if (g_egl_ctx != EGL_NO_CONTEXT) eglDestroyContext(g_egl_dpy, g_egl_ctx);
        eglTerminate(g_egl_dpy);
        g_egl_dpy = EGL_NO_DISPLAY; g_egl_ctx = EGL_NO_CONTEXT; g_egl_surf = EGL_NO_SURFACE;
    }
    g_ready = 0;
}

/* ---- backend interface --------------------------------------------------- */

#ifdef PSPRECOMP_GLES_OWN_PRESENT
/* The GL thread presents on its own window surface, so the SDL present thread
 * has nothing to ask for: a frame is shown when the guest calls present(),
 * which waits for the swap (vsync paces the game). */
int psp_render_direct_wanted(void) { return 0; }
int psp_render_direct_live(void) { return g_dp_ok; }
int psp_render_direct_present(int refit) { (void)refit; return g_ready > 0 ? 0 : -1; }
int psp_render_direct_present_extra(uint64_t t_pub_us) { (void)t_pub_us; return -1; }
int psp_render_present_paces(void) { return 0; }
void psp_render_direct_suspend(void) {}
#endif

static void gles_set_target(uint32_t addr, uint32_t stride, int fmt) {
    uint32_t vals[3] = { addr, stride, (uint32_t)fmt };
    q_push(CMD_SET_TARGET, vals, sizeof vals);
}

static void gles_draw(int prim, const psp_vertex *v, int count, const psp_draw_state *st) {
    if (!g_ready || count <= 0) return;
    const size_t len = offsetof(gles_draw_cmd, v) + (size_t)count * sizeof(psp_vertex);
    uint8_t *buf = (uint8_t *)malloc(len);
    if (!buf) return;
    gles_draw_cmd *c = (gles_draw_cmd *)buf;
    c->prim = prim;
    c->count = count;
    c->st = *st;
    c->has_clut = st->clut != NULL;
    if (st->clut) {
        memcpy(c->clut, st->clut, 1024);
        c->st.clut = c->clut;
    } else {
        memset(c->clut, 0, sizeof c->clut);
        c->st.clut = NULL;
    }
    memcpy(c->v, v, (size_t)count * sizeof(psp_vertex));
    q_push(CMD_DRAW, buf, len);
    free(buf);
}

static void gles_finish(void) {
    /* A barrier: like the software backend (where a draw has already written
     * guest VRAM when draw() returns), finish() must not return until every
     * queued draw has been rendered and read back, because the guest may read
     * that VRAM right away (render-to-texture, GE readback). */
    if (!g_ready) return;
    pthread_mutex_lock(&g_q_m);
    g_finish_pending = 1;
    pthread_mutex_unlock(&g_q_m);
    q_push(CMD_FINISH, NULL, 0);
    pthread_mutex_lock(&g_q_m);
    while (g_finish_pending && !g_q_shutdown) pthread_cond_wait(&g_q_cv, &g_q_m);
    pthread_mutex_unlock(&g_q_m);
}

static void gles_present(void) {
    if (!g_ready) return;
    g_frame_ready = 0;
    pthread_mutex_lock(&g_q_m);
    g_present_done = 0;
    pthread_mutex_unlock(&g_q_m);
    q_push(CMD_PRESENT, NULL, 0);
    pthread_mutex_lock(&g_q_m);
    while (!g_present_done && !g_q_shutdown) pthread_cond_wait(&g_q_cv, &g_q_m);
    pthread_mutex_unlock(&g_q_m);
}

static int gles_frame(const uint32_t **px, int *w, int *h) {
    /* Same view as the software renderer: the display's current front buffer,
     * converted to 0xAABBGGRR. Reading it here (rather than returning the
     * present-time copy) keeps --capture and snapshots identical to software. */
    if (psp_display_read(g_frame) != 0) return -1;
    *px = g_frame;
    *w = FB_W;
    *h = FB_H;
    return 0;
}

const psp_render_backend psp_render_gles = {
    "gles", gles_init, gles_shutdown, gles_set_target, gles_draw, gles_finish, gles_present, gles_frame
};

