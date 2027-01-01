/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file gpu_egl.c
 * @brief EGL/OpenGL ES backend — GPU-universal tiled→linear conversion
 *
 * This backend uses EGL to import a DMA-BUF framebuffer as an EGLImage,
 * then renders it to a linear RGBA texture via OpenGL ES. The GPU driver
 * handles its own tiling format transparently during the texture read.
 *
 * This works for ALL GPU vendors (Intel, AMD, Nvidia, RPi) with a single
 * code path, because EGL_EXT_image_dma_buf_import with modifiers delegates
 * format interpretation to the driver.
 *
 * Approach based on ReFrame (AlynxZhou/reframe), validated in production
 * across Intel, AMD, Nvidia, and Raspberry Pi.
 *
 * Required extensions:
 *   - EGL_EXT_device_query
 *   - EGL_EXT_platform_device
 *   - EGL_EXT_image_dma_buf_import
 *   - EGL_EXT_image_dma_buf_import_modifiers
 *   - GL_OES_EGL_image_external
 */

/* _GNU_SOURCE: expose POSIX types (ino_t via <sys/stat.h>) and syscall() under
 * -std=c11 strict mode, matching the other translation units. Guarded because
 * the Rust cc build passes -D_GNU_SOURCE on the command line. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdlib.h>
#include <stdio.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>

#ifdef HAVE_EGL

#include <dlfcn.h>
#include <sys/auxv.h>
#include <sys/stat.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include <libdrm/drm_fourcc.h>
#include "drmtap_internal.h"

/* ========================================================================= */
/* Lazy runtime loading of libEGL / libGLESv2                                */
/* ========================================================================= */
/*
 * libEGL and libGLESv2 are resolved with dlopen() on first use instead of
 * being linked as DT_NEEDED, so the GPU userspace stack (and everything it
 * drags in) is only mapped into processes that actually convert frames. In
 * the split capture model the privileged exporter calls only
 * drmtap_open()/drmtap_grab(), which never reach this backend, so the GL
 * stack never loads into the privileged process.
 *
 * The handles are never dlclose()d: GL drivers install thread-local state and
 * worker threads that do not survive an unload, and the per-thread contexts
 * released by the TSD destructor can still run at thread exit. One-time load,
 * process lifetime — the same lifetime a DT_NEEDED link had.
 */

#define DRMTAP_EGL_CORE_SYMBOLS(X) \
    X(eglBindAPI) \
    X(eglChooseConfig) \
    X(eglCreateContext) \
    X(eglDestroyContext) \
    X(eglGetDisplay) \
    X(eglGetError) \
    X(eglGetProcAddress) \
    X(eglInitialize) \
    X(eglMakeCurrent)

#define DRMTAP_GLES_CORE_SYMBOLS(X) \
    X(glActiveTexture) \
    X(glAttachShader) \
    X(glBindAttribLocation) \
    X(glBindFramebuffer) \
    X(glBindTexture) \
    X(glBlendFunc) \
    X(glCheckFramebufferStatus) \
    X(glClear) \
    X(glClearColor) \
    X(glCompileShader) \
    X(glCreateProgram) \
    X(glCreateShader) \
    X(glDeleteFramebuffers) \
    X(glDeleteProgram) \
    X(glDeleteShader) \
    X(glDeleteTextures) \
    X(glDisable) \
    X(glDisableVertexAttribArray) \
    X(glDrawArrays) \
    X(glEnable) \
    X(glEnableVertexAttribArray) \
    X(glFinish) \
    X(glFramebufferTexture2D) \
    X(glGenFramebuffers) \
    X(glGenTextures) \
    X(glGetError) \
    X(glGetProgramiv) \
    X(glGetShaderiv) \
    X(glGetString) \
    X(glGetUniformLocation) \
    X(glLinkProgram) \
    X(glReadPixels) \
    X(glShaderSource) \
    X(glTexImage2D) \
    X(glTexParameteri) \
    X(glUniform1f) \
    X(glUniform1i) \
    X(glUniform2i) \
    X(glUseProgram) \
    X(glVertexAttribPointer) \
    X(glViewport)

/* One function pointer per symbol, typed from the real prototype in the EGL/
 * GLES headers so a signature drift is a compile error. Declared BEFORE the
 * name-routing defines below so __typeof__ sees the header declaration. */
#define DRMTAP_DECLARE_GL_PFN(name) static __typeof__(name) *pfn_##name;
DRMTAP_EGL_CORE_SYMBOLS(DRMTAP_DECLARE_GL_PFN)
DRMTAP_GLES_CORE_SYMBOLS(DRMTAP_DECLARE_GL_PFN)
#undef DRMTAP_DECLARE_GL_PFN

static void *g_libegl_handle;
static void *g_libgles_handle;
static int g_gl_libs_state; /* 0 = not attempted, 1 = loaded, -1 = failed */

/* dlopen libEGL + libGLESv2 and resolve every core symbol this file calls.
 * Returns 0 when everything resolved, -1 otherwise (sticky either way).
 * Thread-safe. NOTE: the # / ## operators suppress macro expansion of the
 * symbol names, so this loader is immune to the name-routing defines below,
 * but it must stay textually ABOVE them so the pfn_ declarations resolve. */
static int load_gl_libraries(void) {
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    /* -3: not in a setuid, setgid or file-capability process. The GL libraries are
     * third-party code that reads its own environment variables, and there the
     * invoking user sets them. */
    if (getauxval(AT_SECURE)) {
        return -3;
    }
    pthread_mutex_lock(&lk);
    if (g_gl_libs_state == 0) {
        /* -1 = the libraries are not here at all (a missing package); -2 = they loaded but a
         * core symbol did not resolve (a driver too old). The caller reports different
         * remedies, so the two cannot share a value. */
        g_gl_libs_state = -1;
        g_libegl_handle = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!g_libegl_handle) {
            g_libegl_handle = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
        }
        g_libgles_handle = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
        if (!g_libgles_handle) {
            g_libgles_handle = dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
        }
        if (g_libegl_handle && g_libgles_handle) {
            g_gl_libs_state = -2;
            int ok = 1;
            /* *(void **)&pfn is the POSIX-documented way to store a dlsym
             * result into a function pointer without the pedantic
             * object-to-function pointer conversion warning. */
#define DRMTAP_LOAD_EGL_SYM(name) \
            *(void **)&pfn_##name = dlsym(g_libegl_handle, #name); \
            if (!pfn_##name) ok = 0;
#define DRMTAP_LOAD_GLES_SYM(name) \
            *(void **)&pfn_##name = dlsym(g_libgles_handle, #name); \
            if (!pfn_##name) ok = 0;
            DRMTAP_EGL_CORE_SYMBOLS(DRMTAP_LOAD_EGL_SYM)
            DRMTAP_GLES_CORE_SYMBOLS(DRMTAP_LOAD_GLES_SYM)
#undef DRMTAP_LOAD_EGL_SYM
#undef DRMTAP_LOAD_GLES_SYM
            if (ok) {
                g_gl_libs_state = 1;
            }
        }
    }
    int ret = g_gl_libs_state;
    pthread_mutex_unlock(&lk);
    return (ret == 1) ? 0 : -1;
}

/* Route every EGL/GLES call in the rest of this file through the loaded
 * pointers while keeping the standard API names at the call sites (the same
 * pattern GLAD-style loaders use). Anything below this point that names an
 * EGL/GLES core function is calling through its pfn_ pointer. */
#define eglBindAPI pfn_eglBindAPI
#define eglChooseConfig pfn_eglChooseConfig
#define eglCreateContext pfn_eglCreateContext
#define eglDestroyContext pfn_eglDestroyContext
#define eglGetDisplay pfn_eglGetDisplay
#define eglGetError pfn_eglGetError
#define eglGetProcAddress pfn_eglGetProcAddress
#define eglInitialize pfn_eglInitialize
#define eglMakeCurrent pfn_eglMakeCurrent
#define glActiveTexture pfn_glActiveTexture
#define glAttachShader pfn_glAttachShader
#define glBindAttribLocation pfn_glBindAttribLocation
#define glBindFramebuffer pfn_glBindFramebuffer
#define glBindTexture pfn_glBindTexture
#define glBlendFunc pfn_glBlendFunc
#define glCheckFramebufferStatus pfn_glCheckFramebufferStatus
#define glClear pfn_glClear
#define glClearColor pfn_glClearColor
#define glCompileShader pfn_glCompileShader
#define glCreateProgram pfn_glCreateProgram
#define glCreateShader pfn_glCreateShader
#define glDeleteFramebuffers pfn_glDeleteFramebuffers
#define glDeleteProgram pfn_glDeleteProgram
#define glDeleteShader pfn_glDeleteShader
#define glDeleteTextures pfn_glDeleteTextures
#define glDisable pfn_glDisable
#define glDisableVertexAttribArray pfn_glDisableVertexAttribArray
#define glDrawArrays pfn_glDrawArrays
#define glEnable pfn_glEnable
#define glEnableVertexAttribArray pfn_glEnableVertexAttribArray
#define glFinish pfn_glFinish
#define glFramebufferTexture2D pfn_glFramebufferTexture2D
#define glGenFramebuffers pfn_glGenFramebuffers
#define glGenTextures pfn_glGenTextures
#define glGetError pfn_glGetError
#define glGetProgramiv pfn_glGetProgramiv
#define glGetShaderiv pfn_glGetShaderiv
#define glGetString pfn_glGetString
#define glGetUniformLocation pfn_glGetUniformLocation
#define glLinkProgram pfn_glLinkProgram
#define glReadPixels pfn_glReadPixels
#define glShaderSource pfn_glShaderSource
#define glTexImage2D pfn_glTexImage2D
#define glTexParameteri pfn_glTexParameteri
#define glUniform1f pfn_glUniform1f
#define glUniform1i pfn_glUniform1i
#define glUniform2i pfn_glUniform2i
#define glUseProgram pfn_glUseProgram
#define glVertexAttribPointer pfn_glVertexAttribPointer
#define glViewport pfn_glViewport

/* ========================================================================= */
/* EGL context (lazily initialized per drmtap_ctx)                           */
/* ========================================================================= */

/* ── EGL displays, one PER DRM DEVICE (shared across threads) ──
 * A single process-wide EGLDisplay is wrong on a multi-GPU host: the display is
 * bound to the device it was created from, so whichever GPU happened to convert
 * first would keep serving imports of scanouts exported by the other one — which
 * can fail permanently (incompatible tiling modifiers). Keyed by the context's
 * device path; entries are never torn down (see the CRITICAL note in
 * drmtap_gpu_egl_available: terminating a display kills other threads' live
 * detile contexts). An occupied slot memoizes a NEGATIVE outcome too — its
 * display stays EGL_NO_DISPLAY — so a device with no usable EGL is not
 * re-probed on every frame. */
#define DRMTAP_EGL_DISPLAY_SLOTS 4
static struct {
    char        device_path[256];
    EGLDisplay  display;          /* EGL_NO_DISPLAY = this device has no EGL */
} g_egl_displays[DRMTAP_EGL_DISPLAY_SLOTS];
static int g_egl_display_count = 0;
static pthread_mutex_t g_egl_display_lock = PTHREAD_MUTEX_INITIALIZER;

/* ── Import-once EGLImage cache (keyed by KMS fb_id) ── */
/* The compositor scans out of a small pool of framebuffers (double/triple
 * buffering), so the same fb_ids repeat every frame. Importing the DMA-BUF as
 * an EGLImage once per fb_id — instead of create+destroy per frame — removes
 * the biggest per-frame EGL cost. The cached EGLImage aliases the live
 * scanout memory, so sampling it always reads the current frame content.
 * Geometry is stored to detect a recycled fb_id (same id, new framebuffer)
 * and re-import. An EGLImage keeps its underlying buffer alive, so up to
 * DRMTAP_EGL_IMAGE_SLOTS (12) scanout buffers stay pinned per thread until their
 * slot is reused or the context closes: three times the fast-grab mmap slots
 * (DRMTAP_FAST_SLOTS, 4), and retired buffers of a compositor that reallocates
 * are among them.
 *
 * Twelve since 0.6.0: a composed frame imports every layer, and two or three
 * layers each cycling two or three buffers no longer fit in four slots, which
 * turned the cache into a per-frame re-import. */
#define DRMTAP_EGL_IMAGE_SLOTS 12
typedef struct {
    const drmtap_ctx *owner;    /* cache entries are per capture context */
    uint32_t fb_id;             /* 0 = slot unused */
    uint32_t width, height, stride, fourcc;
    uint64_t modifier;
    int      num_planes;
    uint32_t offsets[4];
    uint32_t pitches[4];
    ino_t    buf_inode;         /* dma-buf inode = the real buffer identity;
                                   0 = unknown (fd was -1 or fstat failed) */
    uint32_t yuv_hint;          /* the YCbCr hints of the import: 0 = none (RGB,
                                   or the single-buffer path), else 1 + enc * 4 + range */
    EGLImageKHR image;
    GLuint texture;             /* GL_TEXTURE_EXTERNAL_OES bound to image */
} egl_image_slot_t;

/* DRMTAP_SKIP_UNCHANGED=1: after the convert pass has rendered the linear RGBA8
 * output on the GPU, a second pass hashes every 32x32 block of THAT image; when
 * no hash moved since the last full convert the readback is skipped and the
 * previous output is returned. The hash and the pixels come from the same image
 * by construction. ES 3 only (integer render target, texelFetch). Grids grow
 * once and are capped. */
#define HASH_BS 32
#define HASH_MAX_BYTES (1u << 20)   /* 65536 blocks of 16 bytes; 8K needs 518 KB */
#ifndef GL_RGBA32UI
#define GL_RGBA32UI 0x8D70
#define GL_RGBA_INTEGER 0x8D99
#endif
#ifndef GL_RGBA16F
#define GL_RGBA16F 0x881A
#endif
#ifndef GL_HALF_FLOAT
#define GL_HALF_FLOAT 0x140B
#endif
#ifndef GL_HALF_FLOAT_OES
#define GL_HALF_FLOAT_OES 0x8D61
#endif
#ifndef GL_RGB10_A2
#define GL_RGB10_A2 0x8059
#endif
#ifndef GL_UNSIGNED_INT_2_10_10_10_REV
#define GL_UNSIGNED_INT_2_10_10_10_REV 0x8368
#endif
typedef struct {
    int on;                     /* set up and still trusted */
    int es3;                    /* the ES 3 context was created */
    int fresh;                  /* cur holds the hash of THIS call */
    GLuint prog, tex, fbo;
    uint32_t gw, gh;            /* hash texture size = block grid */
    uint32_t *cur, *prev;       /* gw*gh RGBA32UI; swapped on commit */
    size_t cap;                 /* bytes of each grid */
    int valid;                  /* prev + key describe the last full convert */
    const drmtap_ctx *owner;
    uint32_t w, h, fourcc;
    uint64_t modifier;
    void *out;
    unsigned gen;               /* ctx->out_gen after our last write */
} egl_hash_t;
#define DRMTAP_HDR_RETRY_FRAMES 120u

/* Per-thread EGL context and GL resources */
typedef struct {
    EGLDisplay display;        /* the display of `device_path`'s device */
    char device_path[256];     /* DRM device this thread's GL state belongs to */
    EGLContext context;
    int gles_es3;              /* 1 when GL_VERSION reports OpenGL ES >= 3 */
    GLuint program;
    GLuint compose_program;    /* the layer shader, built on the first composed frame */
    GLuint hdr_post_program;   /* 2D-texture CRTC LUT + PQ -> SDR pass after HDR blend */
    GLuint fbo;
    GLuint linear_texture;
    uint32_t tex_width;
    uint32_t tex_height;
    GLuint hdr_compose_texture;  /* high-bit-depth FBO for pre-CRTC HDR plane blending */
    uint32_t hdr_tex_width;
    uint32_t hdr_tex_height;
    uint32_t hdr_tex_retry_frames; /* backoff frames before retrying after a failure */
    uint32_t hdr_tex_fail_w;       /* dimensions of last failed probe/pass (resize retries) */
    uint32_t hdr_tex_fail_h;
    int hdr_tex_logged_fallback;   /* said once per failure streak */
    int hdr_target_probed;         /* 0 = unprobed, 1 = supported, -1 = unsupported */
    int hdr_test_single_pass;      /* tests only: take the single pass HDR compose */
    GLuint lut_texture;        /* 64x2 RGBA8 (row0=hi, row1=lo) for 16-bit CRTC GAMMA_LUT */
    uint8_t lut_uploaded;
    uint16_t uploaded_lut[DRMTAP_GAMMA_LUT_N * 3];
    int initialized;
    egl_image_slot_t image_slots[DRMTAP_EGL_IMAGE_SLOTS];
    unsigned next_evict;  /* round-robin eviction cursor for image_slots */
    int cache_disabled;   /* DRMTAP_NO_IMAGE_CACHE=1 */
    egl_hash_t hash;
} egl_state_t;

/* The per-thread EGL context + GL resources.
 *
 * MUST be thread-local: an EGL/GL context is current in at most one thread, and
 * each capture (e.g. one per monitor in a multi-display session) runs on its own
 * thread. A single process-global state shared across threads would race on the
 * FBO/program/textures, producing corrupted/garbage frames under concurrent
 * capture. Thread-local storage gives each capture thread its own EGL context
 * over the shared EGLDisplay — the correct EGL threading model.
 *
 * It lives at FILE scope (not inside egl_convert_impl) so drmtap_gpu_egl_thread_cleanup()
 * can release it on drmtap_close(): C thread-local storage has no destructor, so
 * without an explicit teardown every open/close cycle on a fresh capture thread
 * leaked a whole EGL context + a w*h*4 linear texture (~33 MB at 4K). */
static _Thread_local egl_state_t state = {0};

/* Backstop for a capture thread that exits WITHOUT calling drmtap_close (an
 * error/panic path): a pthread TSD destructor frees this thread's EGL context at
 * thread exit, while its context can still be made current. The shared
 * per-device displays are never terminated, so this is safe. */
static pthread_key_t g_egl_tsd_key;
static int g_egl_tsd_key_ok = 0;   /* set once the key is created successfully */
static pthread_once_t g_egl_tsd_once = PTHREAD_ONCE_INIT;
static void egl_cleanup(egl_state_t *st);
static void egl_tsd_destructor(void *unused) {
    (void)unused;
    egl_cleanup(&state);
}
static void egl_tsd_key_init(void) {
    /* Only mark the key usable if creation succeeds; otherwise g_egl_tsd_key is
     * indeterminate and must never be passed to pthread_setspecific. */
    if (pthread_key_create(&g_egl_tsd_key, egl_tsd_destructor) == 0) {
        g_egl_tsd_key_ok = 1;
    }
}

/* EGL function pointers (loaded dynamically) */
static PFNEGLQUERYDEVICESEXTPROC pfn_eglQueryDevicesEXT;
static PFNEGLQUERYDEVICESTRINGEXTPROC pfn_eglQueryDeviceStringEXT;
static PFNEGLGETPLATFORMDISPLAYEXTPROC pfn_eglGetPlatformDisplayEXT;
static PFNEGLCREATEIMAGEKHRPROC pfn_eglCreateImageKHR;
static PFNEGLDESTROYIMAGEKHRPROC pfn_eglDestroyImageKHR;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC pfn_glEGLImageTargetTexture2DOES;

static int load_egl_procs(void) {
    /* Bring in libEGL/libGLESv2 first — every EGL entry point in this file
     * funnels through here (egl_init and drmtap_gpu_egl_available) before any
     * EGL/GL call is made, so this is the single lazy-load chokepoint. */
    int libs = load_gl_libraries();
    if (libs < 0) {
        return libs;
    }

    pfn_eglQueryDevicesEXT = (PFNEGLQUERYDEVICESEXTPROC)
        eglGetProcAddress("eglQueryDevicesEXT");
    pfn_eglQueryDeviceStringEXT = (PFNEGLQUERYDEVICESTRINGEXTPROC)
        eglGetProcAddress("eglQueryDeviceStringEXT");
    pfn_eglGetPlatformDisplayEXT = (PFNEGLGETPLATFORMDISPLAYEXTPROC)
        eglGetProcAddress("eglGetPlatformDisplayEXT");
    pfn_eglCreateImageKHR = (PFNEGLCREATEIMAGEKHRPROC)
        eglGetProcAddress("eglCreateImageKHR");
    pfn_eglDestroyImageKHR = (PFNEGLDESTROYIMAGEKHRPROC)
        eglGetProcAddress("eglDestroyImageKHR");
    pfn_glEGLImageTargetTexture2DOES = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
        eglGetProcAddress("glEGLImageTargetTexture2DOES");

    return (pfn_eglCreateImageKHR && pfn_eglDestroyImageKHR &&
            pfn_glEGLImageTargetTexture2DOES) ? 0 : -1;
}

/* ========================================================================= */
/* Shader source                                                             */
/* ========================================================================= */

static const char *vertex_shader_src =
    "#version 100\n"
    "attribute vec2 in_position;\n"
    "attribute vec2 in_texcoord;\n"
    "varying vec2 v_texcoord;\n"
    "void main() {\n"
    "    gl_Position = vec4(in_position, 0.0, 1.0);\n"
    "    v_texcoord = in_texcoord;\n"
    "}\n";

/* Shared GLSL helpers for CRTC GAMMA_LUT + PQ EOTF + BT.2020->BT.709 gamut
 * + highlight soft-knee + sRGB OETF, used by the single-plane convert shader,
 * the single-pass compose fallback, and the two-pass HDR post-blend shader. */
#define GLSL_HDR_TONEMAP_HELPERS \
    "uniform int u_transfer;\n" \
    "uniform float u_hlg_lw;\n" \
    "vec3 sample_lut_at(float idx) {\n" \
    "    float u = (idx + 0.5) / 64.0;\n" \
    "    vec3 hi = texture2D(u_lut, vec2(u, 0.25)).rgb;\n" \
    "    vec3 lo = texture2D(u_lut, vec2(u, 0.75)).rgb;\n" \
    "    return (hi * 65280.0 + lo * 255.0) / 65535.0;\n" \
    "}\n" \
    "vec3 apply_gamma_lut(vec3 c) {\n" \
    "    vec3 p = clamp(c, 0.0, 1.0) * 63.0;\n" \
    "    vec3 i0 = floor(p);\n" \
    "    vec3 i1 = min(i0 + 1.0, 63.0);\n" \
    "    vec3 f = p - i0;\n" \
    "    return vec3(\n" \
    "        mix(sample_lut_at(i0.r).r, sample_lut_at(i1.r).r, f.r),\n" \
    "        mix(sample_lut_at(i0.g).g, sample_lut_at(i1.g).g, f.g),\n" \
    "        mix(sample_lut_at(i0.b).b, sample_lut_at(i1.b).b, f.b));\n" \
    "}\n" \
    "float pq_eotf(float e) {\n" \
    "    float m1 = 0.1593017578125;\n" \
    "    float m2 = 78.84375;\n" \
    "    float c1 = 0.8359375;\n" \
    "    float c2 = 18.8515625;\n" \
    "    float c3 = 18.6875;\n" \
    "    float ep = pow(max(e, 0.0), 1.0 / m2);\n" \
    "    float num = max(ep - c1, 0.0);\n" \
    "    float den = max(c2 - c3 * ep, 1e-6);\n" \
    "    return 10000.0 * pow(num / den, 1.0 / m1);\n" \
    "}\n" \
    "float hlg_inv_oetf(float e) {\n" \
    "    e = max(e, 0.0);\n" \
    "    if (e <= 0.5) return e * e / 3.0;\n" \
    "    return (exp((e - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;\n" \
    "}\n" \
    "vec3 hlg_to_nits(vec3 c) {\n" \
    "    vec3 s = vec3(hlg_inv_oetf(c.r), hlg_inv_oetf(c.g), hlg_inv_oetf(c.b));\n" \
    "    float ys = max(dot(s, vec3(0.2627, 0.6780, 0.0593)), 1e-6);\n" \
    "    float gam = 1.2 + 0.42 * log(u_hlg_lw / 1000.0) / log(10.0);\n" \
    "    return u_hlg_lw * pow(ys, gam - 1.0) * s;\n" \
    "}\n" \
    "float knee_curve(float x, float p) {\n" \
    "    float knee = 0.9;\n" \
    "    if (x <= knee) return x;\n" \
    "    float pk = max(p, knee + 0.5);\n" \
    "    if (x >= pk) return 1.0;\n" \
    "    float t = (x - knee) / (pk - knee);\n" \
    "    return knee + (1.0 - knee) * (t * (2.0 - t));\n" \
    "}\n" \
    "float srgb_oetf(float c) {\n" \
    "    c = clamp(c, 0.0, 1.0);\n" \
    "    if (c <= 0.0031308) return 12.92 * c;\n" \
    "    return 1.055 * pow(c, 1.0 / 2.4) - 0.055;\n" \
    "}\n" \
    "vec3 hdr_tonemap(vec3 c) {\n" \
    "    vec3 pq = (u_has_lut == 1) ? apply_gamma_lut(c) : c;\n" \
    "    vec3 hlg = (u_transfer == 1) ? hlg_to_nits(c) : vec3(0.0);\n" \
    "    float R = (u_transfer == 1) ? hlg.r : pq_eotf(pq.r);\n" \
    "    float G = (u_transfer == 1) ? hlg.g : pq_eotf(pq.g);\n" \
    "    float B = (u_transfer == 1) ? hlg.b : pq_eotf(pq.b);\n" \
    "    float r =  1.660491 * R - 0.587641 * G - 0.072850 * B;\n" \
    "    float g = -0.124550 * R + 1.132900 * G - 0.008349 * B;\n" \
    "    float b = -0.018151 * R - 0.100579 * G + 1.118730 * B;\n" \
    "    return vec3(srgb_oetf(knee_curve(max(r, 0.0) / u_sdr_white, u_peak_n)),\n" \
    "                srgb_oetf(knee_curve(max(g, 0.0) / u_sdr_white, u_peak_n)),\n" \
    "                srgb_oetf(knee_curve(max(b, 0.0) / u_sdr_white, u_peak_n)));\n" \
    "}\n"

/* The fragment shader samples the external (DRM) texture and outputs BGRA. When
 * the scanout is HDR10 (u_hdr == 1) it additionally tone-maps the PQ/BT.2020
 * sample to SDR/BT.709 8-bit — the same pipeline as the CPU path in
 * pixel_convert.c (PQ EOTF -> gamut -> highlight soft-knee -> sRGB), done on the
 * GPU so tiled HDR scanouts (which can't be CPU-deswizzled) are handled too. */
static const char *fragment_shader_src =
    "#version 100\n"
    "#extension GL_OES_EGL_image_external : require\n"
    "precision highp float;\n"
    "uniform samplerExternalOES image;\n"
    "uniform sampler2D u_lut;\n"
    "uniform int u_has_lut;\n"
    "uniform int u_hdr;\n"
    "uniform float u_peak_n;\n"
    "uniform float u_sdr_white;\n"
    "varying vec2 v_texcoord;\n"
    GLSL_HDR_TONEMAP_HELPERS
    "void main() {\n"
    "    vec4 c = texture2D(image, v_texcoord);\n"
    "    vec3 rgb = (u_hdr == 1) ? hdr_tonemap(c.rgb) : c.rgb;\n"
    "    gl_FragColor = vec4(rgb.b, rgb.g, rgb.r, c.a);\n"
    "}\n";

/* ========================================================================= */
/* GL helpers                                                                */
/* ========================================================================= */

static GLuint compile_shader(GLenum type, const char *source) {
    GLuint shader = glCreateShader(type);
    if (shader == 0) {
        return 0;
    }
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);

    GLint compiled = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (!compiled) {
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

static GLuint create_program(const char *vsrc, const char *fsrc) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vsrc);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fsrc);
    if (vs == 0 || fs == 0) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }

    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glBindAttribLocation(program, 0, "in_position");
    glBindAttribLocation(program, 1, "in_texcoord");
    glLinkProgram(program);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        glDeleteProgram(program);
        return 0;
    }
    return program;
}

/* ========================================================================= */
/* Unchanged-frame detection (DRMTAP_SKIP_UNCHANGED=1)                       */
/* ========================================================================= */
static const char *hash_vs_src =
    "#version 300 es\n"
    "void main() {\n"
    "    gl_Position = vec4(float((gl_VertexID & 1) * 2 - 1),\n"
    "                       float(((gl_VertexID >> 1) & 1) * 2 - 1), 0.0, 1.0);\n"
    "}\n";
/* One invocation per block: murmur3-style mixing over the 8-bit output texels
 * (the float texel times 255 is exact for them). Each h1 step is bijective in the texel, so a
 * change of any single texel changes h1; h2 also mixes in the position. */
static const char *hash_fs_src =
    "#version 300 es\n"
    "precision highp float; precision highp int;\n"
    "uniform sampler2D img; uniform ivec2 size; out uvec4 o;\n"
    "uint rotl(uint x, int r) { return (x << uint(r)) | (x >> uint(32 - r)); }\n"
    "void main() {\n"
    "    ivec2 b = ivec2(gl_FragCoord.xy) * 32;\n"
    "    uint h1 = 0x9747b28cu, h2 = 0x2545F491u, cnt = 0u;\n"
    "    for (int y = 0; y < 32; y++) {\n"
    "        int py = b.y + y; if (py >= size.y) break;\n"
    "        for (int x = 0; x < 32; x++) {\n"
    "            int px = b.x + x; if (px >= size.x) break;\n"
    "            uvec4 c = uvec4(texelFetch(img, ivec2(px, py), 0) * 255.0 + 0.5);\n"
    "            uint u = c.x | (c.y << 8) | (c.z << 16) | (c.w << 24);\n"
    "            uint k = u * 0xcc9e2d51u; k = rotl(k, 15); k *= 0x1b873593u;\n"
    "            h1 ^= k; h1 = rotl(h1, 13); h1 = h1 * 5u + 0xe6546b64u;\n"
    "            h2 = (h2 ^ u ^ (uint(px) * 0x9E3779B1u) ^ (uint(py) * 0x85EBCA6Bu)) * 0x01000193u;\n"
    "            h2 ^= h2 >> 15;\n"
    "            cnt++;\n"
    "        }\n"
    "    }\n"
    "    h1 ^= cnt; h1 ^= h1 >> 16; h1 *= 0x85ebca6bu; h1 ^= h1 >> 13;\n"
    "    o = uvec4(h1, h2, uint(b.x), uint(b.y));\n"
    "}\n";

/* Needs the ES 3 context egl_init asked for; otherwise (or on any failure) the
 * hash stays off and every frame converts. */
static void hash_setup(drmtap_ctx *ctx, egl_state_t *st) {
    st->hash.prog = create_program(hash_vs_src, hash_fs_src);
    if (st->hash.prog == 0) {
        drmtap_debug_log(ctx, "egl: skip-unchanged unavailable (hash shader failed)");
        return;
    }
    glGenFramebuffers(1, &st->hash.fbo);
    st->hash.on = 1;
    drmtap_debug_log(ctx, "egl: skip-unchanged on (%dx%d blocks)", HASH_BS, HASH_BS);
}
static void hash_release(egl_hash_t *h) {
    if (h->tex) glDeleteTextures(1, &h->tex);
    if (h->fbo) glDeleteFramebuffers(1, &h->fbo);
    if (h->prog) glDeleteProgram(h->prog);
    free(h->cur);
    free(h->prev);
    memset(h, 0, sizeof(*h));
}
/* A GL step failed: stop trying for this thread (the normal path carries on). */
static int hash_fail(drmtap_ctx *ctx, egl_hash_t *h, const char *what, GLenum err) {
    drmtap_debug_log(ctx, "egl: skip-unchanged off, %s failed (gl 0x%x)", what, err);
    h->on = 0;
    h->valid = 0;
    return 0;
}
/* Hash the linear output texture `tex`. Returns 1 when every block equals the last
 * full convert's and nothing else that shapes the output moved, so `out` still
 * holds the right pixels. The caller clears h->valid on entry to a convert; it is
 * set again only here (a skip) or in hash_commit() (a full convert that
 * succeeded), so any error in between leaves the cache invalid. */
static int hash_check(drmtap_ctx *ctx, egl_hash_t *h, int was_valid, GLuint tex,
                      uint32_t w, uint32_t h_px, uint32_t fourcc, uint64_t modifier, void *out) {
    h->fresh = 0;
    if (!h->on) {
        return 0;
    }
    uint32_t gw = (w + HASH_BS - 1) / HASH_BS, gh = (h_px + HASH_BS - 1) / HASH_BS;
    size_t bytes = (size_t)gw * gh * 16;
    if (bytes > HASH_MAX_BYTES) {
        return 0;
    }
    if (bytes > h->cap) {        /* grow once, never per frame */
        free(h->cur);
        free(h->prev);
        h->cur = malloc(bytes);
        h->prev = malloc(bytes);
        h->cap = bytes;
        if (!h->cur || !h->prev) {
            free(h->cur); free(h->prev);
            h->cur = h->prev = NULL; h->cap = 0;
            return hash_fail(ctx, h, "grid alloc", glGetError());
        }
    }
    if (h->gw != gw || h->gh != gh) {
        if (!h->tex) glGenTextures(1, &h->tex);
        glBindTexture(GL_TEXTURE_2D, h->tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32UI, gw, gh, 0, GL_RGBA_INTEGER,
                     GL_UNSIGNED_INT, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, h->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                               h->tex, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            return hash_fail(ctx, h, "RGBA32UI target", glGetError());
        }
        h->gw = gw;
        h->gh = gh;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, h->fbo);
    glViewport(0, 0, gw, gh);
    glUseProgram(h->prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glUniform1i(glGetUniformLocation(h->prog, "img"), 0);
    glUniform2i(glGetUniformLocation(h->prog, "size"), (int)w, (int)h_px);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glReadPixels(0, 0, gw, gh, GL_RGBA_INTEGER, GL_UNSIGNED_INT, h->cur);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    GLenum pass_err = glGetError();
    if (pass_err != GL_NO_ERROR) {
        return hash_fail(ctx, h, "hash pass", pass_err);
    }
    h->fresh = 1;
    if (was_valid && h->owner == ctx && h->w == w && h->h == h_px &&
        h->fourcc == fourcc && h->modifier == modifier && h->out == out &&
        memcmp(h->cur, h->prev, bytes) == 0) {
        h->valid = 1;
        drmtap_debug_log(ctx, "egl: unchanged, skipped");
        return 1;
    }
    return 0;
}
/* The full convert into `out` succeeded: its hash becomes the reference. */
static void hash_commit(drmtap_ctx *ctx, egl_hash_t *h, uint32_t w, uint32_t h_px,
                        uint32_t fourcc, uint64_t modifier, void *out) {
    uint32_t *t = h->prev; h->prev = h->cur; h->cur = t;
    h->owner = ctx; h->w = w; h->h = h_px; h->fourcc = fourcc;
    h->modifier = modifier; h->out = out; h->valid = 1;
    drmtap_debug_log(ctx, "egl: full convert");
}
/* ========================================================================= */
/* EGL display from DRM card path                                            */
/* ========================================================================= */

/* From EGL_EXT_device_drm_render_node; missing from older eglext.h. */
#ifndef EGL_DRM_RENDER_NODE_FILE_EXT
#define EGL_DRM_RENDER_NODE_FILE_EXT 0x3377
#endif

static EGLDisplay get_egl_display_for_card(const char *card_path) {
    if (!pfn_eglQueryDevicesEXT || !pfn_eglQueryDeviceStringEXT ||
        !pfn_eglGetPlatformDisplayEXT) {
        return eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }

    EGLint max_devices = 0;
    pfn_eglQueryDevicesEXT(0, NULL, &max_devices);
    if (max_devices <= 0) {
        return eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }

    EGLDeviceEXT *devices = calloc(max_devices, sizeof(EGLDeviceEXT));
    if (!devices) {
        return eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }

    EGLint num_devices = 0;
    pfn_eglQueryDevicesEXT(max_devices, devices, &num_devices);

    EGLDisplay display = EGL_NO_DISPLAY;
    for (int i = 0; i < num_devices; i++) {
        /* Match either the card path (drmtap_open) or the render node path
         * (drmtap_open_render) — a render-only context knows its GPU only by
         * its /dev/dri/renderD* node. The render-node query returns NULL when
         * the extension is absent, which just skips that comparison. */
        const char *drm_path = pfn_eglQueryDeviceStringEXT(
            devices[i], EGL_DRM_DEVICE_FILE_EXT);
        const char *render_path = pfn_eglQueryDeviceStringEXT(
            devices[i], EGL_DRM_RENDER_NODE_FILE_EXT);
        if ((drm_path && strcmp(drm_path, card_path) == 0) ||
            (render_path && strcmp(render_path, card_path) == 0)) {
            display = pfn_eglGetPlatformDisplayEXT(
                EGL_PLATFORM_DEVICE_EXT, devices[i], NULL);
            break;
        }
    }
    free(devices);

    if (display == EGL_NO_DISPLAY) {
        display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }
    return display;
}

/* The INITIALIZED EGLDisplay for @ctx's DRM device, or EGL_NO_DISPLAY if that
 * device has none. Memoized per device path; never terminated. Callers must
 * have loaded the EGL procs (load_egl_procs) first. */
static EGLDisplay egl_display_for_ctx(const drmtap_ctx *ctx) {
    const char *path = (ctx && ctx->device_path[0]) ? ctx->device_path : "";

    pthread_mutex_lock(&g_egl_display_lock);
    for (int i = 0; i < g_egl_display_count; i++) {
        if (strcmp(g_egl_displays[i].device_path, path) == 0) {
            EGLDisplay cached = g_egl_displays[i].display;
            pthread_mutex_unlock(&g_egl_display_lock);
            return cached;
        }
    }

    EGLDisplay display = get_egl_display_for_card(path);
    if (display != EGL_NO_DISPLAY) {
        EGLint major = 0, minor = 0;
        if (eglInitialize(display, &major, &minor)) {
            drmtap_debug_log(ctx, "EGL: display for %s initialized: %p (%d.%d)",
                             path, (void *)display, major, minor);
        } else {
            drmtap_debug_log(ctx, "EGL: eglInitialize for %s failed: 0x%x",
                             path, eglGetError());
            display = EGL_NO_DISPLAY;
        }
    }

    if (g_egl_display_count < DRMTAP_EGL_DISPLAY_SLOTS) {
        int slot = g_egl_display_count;
        snprintf(g_egl_displays[slot].device_path,
                 sizeof(g_egl_displays[slot].device_path), "%s", path);
        g_egl_displays[slot].display = display;
        g_egl_display_count = slot + 1;
    } else {
        /* More distinct devices than slots: still correct (eglInitialize is
         * idempotent per the spec), just re-resolved each time. */
        drmtap_debug_log(ctx, "EGL: display table full, %s not memoized", path);
    }
    pthread_mutex_unlock(&g_egl_display_lock);
    return display;
}

/* Before 23.1, Mesa runs its software driver kms_swrast on the render node, where
 * the kernel refuses DRM_IOCTL_MODE_MAP_DUMB. llvmpipe then samples a buffer that
 * was never mapped, and the process dies with SIGSEGV. */
static int software_mesa_crashes(const char *gl_version) {
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    const char *mesa = gl_version ? strstr(gl_version, "Mesa ") : NULL;
    int version[2] = { 0, 0 };
    /* Not a guest whose host renders in software: "virgl (LLVMPIPE ...)". */
    if (!renderer || !mesa || (strncmp(renderer, "llvmpipe", 8) != 0 &&
                               strncmp(renderer, "softpipe", 8) != 0)) {
        return 0;
    }
    /* No sscanf(): built with the headers of glibc 2.38 it needs that glibc. */
    mesa += strlen("Mesa ");
    for (int i = 0; i < 2; i++, mesa++) {
        if (*mesa < '0' || *mesa > '9') {
            return 0;
        }
        for (; *mesa >= '0' && *mesa <= '9' && version[i] < 1000; mesa++) {
            version[i] = version[i] * 10 + (*mesa - '0');
        }
        if (i == 0 && *mesa != '.') {
            return 0;
        }
    }
    return version[0] < 23 || (version[0] == 23 && version[1] < 1);
}

/* Make drmtap_gpu_egl_available() answer 0 for the device of @ctx. */
static void drop_egl_display_for_ctx(const drmtap_ctx *ctx) {
    pthread_mutex_lock(&g_egl_display_lock);
    for (int i = 0; i < g_egl_display_count && i < DRMTAP_EGL_DISPLAY_SLOTS; i++) {
        if (strcmp(g_egl_displays[i].device_path, ctx->device_path) == 0) {
            g_egl_displays[i].display = EGL_NO_DISPLAY;
            break;
        }
    }
    pthread_mutex_unlock(&g_egl_display_lock);
}

/* ========================================================================= */
/* EGL state management                                                      */
/* ========================================================================= */

static int egl_init(drmtap_ctx *ctx, egl_state_t *state) {
    if (ctx->egl_refused) {
        return -ENOTSUP;
    }
    int procs = load_egl_procs();
    if (procs < 0) {
        drmtap_set_error(ctx, "%s", procs == -1
            ? "egl: libEGL.so.1/libGLESv2.so.2 could not be loaded (install libegl1 and libgles2)"
            : "egl: EGL libraries loaded but required procs are missing (driver too old?)");
        return -ENOTSUP;
    }

    /* The display belongs to THIS context's device, not to the process (see the
     * per-device table above). eglInitialize is idempotent per the EGL spec, so
     * concurrent first-use from several threads is safe. */
    state->display = egl_display_for_ctx(ctx);
    if (state->display == EGL_NO_DISPLAY) {
        drmtap_debug_log(ctx, "egl: no EGL display available for %s",
                         ctx->device_path);
        return -ENODEV;
    }
    snprintf(state->device_path, sizeof(state->device_path), "%s",
             ctx->device_path);

    eglBindAPI(EGL_OPENGL_ES_API);

    /* Create context */
    EGLint config_attribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    /* Re-initialize for this thread (no-op if same thread, required if different) */
    EGLint reinit_maj, reinit_min;
    if (!eglInitialize(state->display, &reinit_maj, &reinit_min)) {
        drmtap_debug_log(ctx, "EGL: eglInitialize for thread FAILED: 0x%x", eglGetError());
        return -EIO;
    }
    drmtap_debug_log(ctx, "EGL: eglInitialize OK (%d.%d)", reinit_maj, reinit_min);
    drmtap_debug_log(ctx, "EGL: eglChooseConfig...");
    EGLConfig config;
    EGLint num_configs = 0;
    if (!eglChooseConfig(state->display, config_attribs, &config, 1,
                         &num_configs) || num_configs == 0) {
        drmtap_debug_log(ctx, "EGL: eglChooseConfig FAILED num=%d err=0x%x", num_configs, eglGetError());
        drmtap_debug_log(ctx, "egl: eglChooseConfig failed or no configs");
        return -EIO;
    }

    /* Opt-in skip-unchanged wants an ES 3 context; anything short of that falls
     * through to the ES 2 context below, i.e. today's path. */
    const char *skip_env = secure_getenv("DRMTAP_SKIP_UNCHANGED");
    int want_hash = (skip_env && skip_env[0] == '1');
    state->context = EGL_NO_CONTEXT;
    if (want_hash) {
        EGLint ctx3[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
        state->context = eglCreateContext(state->display, config, EGL_NO_CONTEXT, ctx3);
        if (state->context == EGL_NO_CONTEXT) {
            want_hash = 0;
            drmtap_debug_log(ctx, "egl: skip-unchanged unavailable (no ES 3 context)");
        }
        state->hash.es3 = want_hash;
    }
    if (state->context == EGL_NO_CONTEXT) {
        EGLint context_attribs[] = {
            EGL_CONTEXT_CLIENT_VERSION, 2,
            EGL_NONE
        };
        drmtap_debug_log(ctx, "EGL: eglCreateContext(config=%p)...", (void*)config);
        state->context = eglCreateContext(state->display, config,
                                          EGL_NO_CONTEXT, context_attribs);
    }
    if (state->context == EGL_NO_CONTEXT) {
        drmtap_debug_log(ctx, "EGL: eglCreateContext FAILED err=0x%x", eglGetError());
        drmtap_debug_log(ctx, "egl: eglCreateContext failed: 0x%x",
                         eglGetError());
        return -EIO;
    }

    eglMakeCurrent(state->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   state->context);

    state->gles_es3 = 0;
    const char *gl_ver = (const char *)glGetString(GL_VERSION);
    if (gl_ver) {
        const char *es = strstr(gl_ver, "OpenGL ES ");
        if (es && es[10] >= '3' && es[10] <= '9') {
            state->gles_es3 = 1;
        }
    }

    if (software_mesa_crashes(gl_ver)) {
        drmtap_debug_log(ctx, "egl: %s renders in software and cannot map the "
                         "buffer, using the CPU path", gl_ver);
        eglMakeCurrent(state->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT);
        eglDestroyContext(state->display, state->context);
        drop_egl_display_for_ctx(ctx);
        ctx->egl_refused = 1;
        state->hash.es3 = 0; /* no context: drmtap_gpu_egl_skip_active() must say so */
        return -ENOTSUP;
    }

    /* Create shader program */
    state->program = create_program(vertex_shader_src, fragment_shader_src);
    if (state->program == 0) {
        drmtap_debug_log(ctx, "EGL: shader compilation FAILED");
        drmtap_debug_log(ctx, "egl: shader compilation failed");
        eglDestroyContext(state->display, state->context);
        return -EIO;
    }

    if (want_hash) {
        hash_setup(ctx, state);
    }
    /* Create FBO for offscreen rendering */
    glGenFramebuffers(1, &state->fbo);

    state->linear_texture = 0;
    state->tex_width = 0;
    state->tex_height = 0;
    /* Escape hatch: DRMTAP_NO_IMAGE_CACHE=1 forces a fresh EGLImage import
     * per frame (the pre-0.4.9 behaviour) for debugging driver oddities. */
    const char *nocache = secure_getenv("DRMTAP_NO_IMAGE_CACHE");
    state->cache_disabled = (nocache && nocache[0] == '1');
    state->initialized = 1;
    /* Register the thread-exit backstop so a capture thread that dies without
     * drmtap_close() still frees this context (value must be non-NULL to arm the
     * destructor; the destructor frees the thread-local `state` directly). Skip
     * arming it if the key could not be created (indeterminate key => no UB). */
    pthread_once(&g_egl_tsd_once, egl_tsd_key_init);
    if (g_egl_tsd_key_ok) {
        pthread_setspecific(g_egl_tsd_key, state);
    }
    drmtap_debug_log(ctx, "EGL: init OK: display=%p ctx=%p program=%u fbo=%u (tid=%lu)",
            (void*)state->display, (void*)state->context, state->program, state->fbo,
            (unsigned long)pthread_self());

    drmtap_debug_log(ctx, "egl: GPU-universal backend initialized");
    return 0;
}

/* Release one cached EGLImage slot (external texture + image). The caller
 * must have the thread's EGL context current. Safe on an empty slot. */
static void egl_image_slot_release(egl_state_t *st, egl_image_slot_t *slot) {
    if (slot->texture) {
        glDeleteTextures(1, &slot->texture);
    }
    if (slot->image != EGL_NO_IMAGE_KHR && pfn_eglDestroyImageKHR) {
        pfn_eglDestroyImageKHR(st->display, slot->image);
    }
    memset(slot, 0, sizeof(*slot));
}

static void egl_cleanup(egl_state_t *st) {
    if (!st->initialized) {
        return;
    }
    eglMakeCurrent(st->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   st->context);
    /* Drop the fb_id EGLImage cache first: the GL textures need the context
     * current, and the cached EGLImages pin the imported scanout buffers. */
    for (int i = 0; i < DRMTAP_EGL_IMAGE_SLOTS; i++) {
        egl_image_slot_release(st, &st->image_slots[i]);
    }
    st->next_evict = 0;
    hash_release(&st->hash);
    if (st->linear_texture) {
        glDeleteTextures(1, &st->linear_texture);
    }
    if (st->hdr_compose_texture) {
        glDeleteTextures(1, &st->hdr_compose_texture);
    }
    if (st->lut_texture) {
        glDeleteTextures(1, &st->lut_texture);
    }
    if (st->fbo) {
        glDeleteFramebuffers(1, &st->fbo);
    }
    if (st->program) {
        glDeleteProgram(st->program);
    }
    if (st->compose_program) {
        glDeleteProgram(st->compose_program);
    }
    if (st->hdr_post_program) {
        glDeleteProgram(st->hdr_post_program);
    }
    /* Release the context from this thread before destroying it. MUST NOT
     * eglTerminate(st->display): that display is shared by every capture thread
     * using the same DRM device; terminating it invalidates those threads' live
     * detile contexts (see the CRITICAL note in drmtap_gpu_egl_available). */
    eglMakeCurrent(st->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);
    eglDestroyContext(st->display, st->context);
    st->context = EGL_NO_CONTEXT;
    st->device_path[0] = '\0';
    st->gles_es3 = 0;
    st->program = 0;
    st->compose_program = 0;
    st->hdr_post_program = 0;
    st->fbo = 0;
    st->linear_texture = 0;
    st->hdr_compose_texture = 0;
    st->hdr_tex_width = 0;
    st->hdr_tex_height = 0;
    st->hdr_tex_retry_frames = 0;
    st->hdr_tex_fail_w = 0;
    st->hdr_tex_fail_h = 0;
    st->hdr_tex_logged_fallback = 0;
    st->hdr_target_probed = 0;
    st->lut_texture = 0;
    st->lut_uploaded = 0;
    st->tex_width = 0;
    st->tex_height = 0;
    st->initialized = 0;
}

/* Release THIS thread's EGL context + GL resources. Safe no-op if this thread
 * never built a context. Called from drmtap_close() on the capture thread (and
 * by the TSD backstop at thread exit); idempotent. */
void drmtap_gpu_egl_thread_cleanup(void) {
    egl_cleanup(&state);
}
int drmtap_gpu_egl_skip_active(void) {
    return state.hash.es3;
}
int drmtap_gpu_egl_hdr_target_probed(void) {
    return state.hdr_target_probed;
}
void drmtap_gpu_egl_test_single_pass(int on) {
    state.hdr_test_single_pass = on;
}

/* Ensure the linear output texture matches the capture dimensions */
static void ensure_linear_texture(egl_state_t *state, uint32_t w, uint32_t h) {
    if (state->tex_width == w && state->tex_height == h) {
        return;
    }
    if (state->linear_texture) {
        glDeleteTextures(1, &state->linear_texture);
    }
    glGenTextures(1, &state->linear_texture);
    glBindTexture(GL_TEXTURE_2D, state->linear_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindTexture(GL_TEXTURE_2D, 0);
    state->tex_width = w;
    state->tex_height = h;
}

/* Upload the 64-entry RGB16 CRTC GAMMA_LUT into a 64x2 RGBA8 texture on
 * GL_TEXTURE1 (row 0 = hi bytes, row 1 = lo bytes), avoiding any ES 2.0
 * 16-bit texture extension. Re-uploads only when the LUT contents change.
 * Returns 0 on success or -EIO if the GL texture upload failed. */
static int bind_gamma_lut_texture(egl_state_t *st, const drmtap_ctx *ctx,
                                  GLuint prog, int hdr_on) {
    int has_lut = (hdr_on && ctx->cur_has_gamma_lut) ? 1 : 0;
    /* Always bind u_lut to unit 1 so sampler2D never shares unit 0 with
     * samplerExternalOES (which raises GL_INVALID_OPERATION in ES 2.0/3.0). */
    glUniform1i(glGetUniformLocation(prog, "u_lut"), 1);
    glUniform1i(glGetUniformLocation(prog, "u_has_lut"), has_lut);
    if (!has_lut) {
        return 0;
    }
    glActiveTexture(GL_TEXTURE1);
    if (!st->lut_texture) {
        glGenTextures(1, &st->lut_texture);
        glBindTexture(GL_TEXTURE_2D, st->lut_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        glBindTexture(GL_TEXTURE_2D, st->lut_texture);
    }
    if (!st->lut_uploaded ||
        memcmp(st->uploaded_lut, ctx->cur_gamma_lut, sizeof(st->uploaded_lut)) != 0) {
        uint8_t texels[DRMTAP_GAMMA_LUT_N * 2u * 4u];
        for (uint32_t i = 0; i < DRMTAP_GAMMA_LUT_N; i++) {
            uint16_t r = ctx->cur_gamma_lut[i * 3u + 0u];
            uint16_t g = ctx->cur_gamma_lut[i * 3u + 1u];
            uint16_t b = ctx->cur_gamma_lut[i * 3u + 2u];
            uint8_t *hi = texels + i * 4u;
            uint8_t *lo = texels + (DRMTAP_GAMMA_LUT_N + i) * 4u;
            hi[0] = (uint8_t)(r >> 8);   hi[1] = (uint8_t)(g >> 8);
            hi[2] = (uint8_t)(b >> 8);   hi[3] = 255u;
            lo[0] = (uint8_t)(r & 0xff); lo[1] = (uint8_t)(g & 0xff);
            lo[2] = (uint8_t)(b & 0xff); lo[3] = 255u;
        }
        /* Check for any pre-existing GL error from earlier calls in this frame
         * before uploading, so we neither swallow an earlier error nor blame
         * glTexImage2D for it. */
        GLenum prior_err = glGetError();
        if (prior_err != GL_NO_ERROR) {
            glActiveTexture(GL_TEXTURE0);
            drmtap_debug_log(ctx, "EGL: GL error 0x%x before CRTC GAMMA_LUT upload", prior_err);
            return -EIO;
        }
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, DRMTAP_GAMMA_LUT_N, 2, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, texels);
        GLenum err = glGetError();
        if (err != GL_NO_ERROR) {
            st->lut_uploaded = 0;
            glActiveTexture(GL_TEXTURE0);
            drmtap_debug_log(ctx, "EGL: GL error 0x%x uploading CRTC GAMMA_LUT", err);
            return -EIO;
        }
        memcpy(st->uploaded_lut, ctx->cur_gamma_lut, sizeof(st->uploaded_lut));
        st->lut_uploaded = 1;
    }
    glActiveTexture(GL_TEXTURE0);
    return 0;
}

/* Import a DMA-BUF as an EGLImage, retrying with progressively simpler
 * attribute sets (XRGB8888 keeping the modifier, then XRGB8888 alone) the way
 * some drivers need. CCS auxiliary planes come from ctx->fb2_*. Returns
 * EGL_NO_IMAGE_KHR when every attempt failed. */
static EGLImageKHR egl_import_dmabuf(drmtap_ctx *ctx, int dma_buf_fd,
                                     uint32_t width, uint32_t height,
                                     uint32_t stride, uint32_t fourcc,
                                     uint64_t modifier) {
    /* EGLint is int32_t, so any of these above INT32_MAX would arrive at the
     * driver NEGATIVE. Reject instead of narrowing: offsets and pitches can
     * come from a descriptor that crossed an IPC boundary (drmtap_convert_dmabuf),
     * and a silently sign-flipped value is precisely the input this import must
     * refuse rather than forward. The modifier halves below are exempt on
     * purpose — the EXT specifies the low and high 32 bits as separate
     * attributes, so a half above INT32_MAX is the documented encoding, not a
     * narrowing bug. width/height/fourcc are bounded before they get here. */
    int nplanes = ctx->fb2_num_planes > 0 ? ctx->fb2_num_planes : 1;
    if (nplanes > 4) {
        nplanes = 4;
    }
    if (stride > (uint32_t)INT32_MAX) {
        drmtap_set_error(ctx, "egl: stride %u does not fit in EGLint", stride);
        return EGL_NO_IMAGE_KHR;
    }
    for (int p = 0; p < nplanes; p++) {
        if (ctx->fb2_offsets[p] > (uint32_t)INT32_MAX ||
            ctx->fb2_pitches[p] > (uint32_t)INT32_MAX) {
            drmtap_set_error(ctx,
                "egl: plane %d offset %u / pitch %u does not fit in EGLint",
                p, ctx->fb2_offsets[p], ctx->fb2_pitches[p]);
            return EGL_NO_IMAGE_KHR;
        }
    }

    /* Build EGLImage attributes with DMA-BUF import */
    EGLint image_attribs[64];
    int ai = 0;
    image_attribs[ai++] = EGL_WIDTH;
    image_attribs[ai++] = (EGLint)width;
    image_attribs[ai++] = EGL_HEIGHT;
    image_attribs[ai++] = (EGLint)height;
    image_attribs[ai++] = EGL_LINUX_DRM_FOURCC_EXT;
    image_attribs[ai++] = (EGLint)fourcc;

    /* Plane 0: main surface */
    image_attribs[ai++] = EGL_DMA_BUF_PLANE0_FD_EXT;
    image_attribs[ai++] = dma_buf_fd;
    image_attribs[ai++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
    image_attribs[ai++] = (EGLint)ctx->fb2_offsets[0];
    image_attribs[ai++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
    image_attribs[ai++] = (EGLint)stride;

    /* Include modifier if valid (not DRM_FORMAT_MOD_INVALID) */
    if (modifier != DRM_FORMAT_MOD_INVALID) {
        image_attribs[ai++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
        image_attribs[ai++] = (EGLint)(modifier & 0xFFFFFFFF);
        image_attribs[ai++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
        image_attribs[ai++] = (EGLint)(modifier >> 32);
    }

    /* Plane 1: CCS auxiliary surface (Gen12+ CCS) */
    if (ctx->fb2_num_planes >= 2 && modifier != DRM_FORMAT_MOD_INVALID) {
        drmtap_debug_log(ctx, "egl: adding CCS aux plane1 "
            "(offset=%u pitch=%u)",
            ctx->fb2_offsets[1], ctx->fb2_pitches[1]);
        image_attribs[ai++] = EGL_DMA_BUF_PLANE1_FD_EXT;
        image_attribs[ai++] = dma_buf_fd;
        image_attribs[ai++] = EGL_DMA_BUF_PLANE1_OFFSET_EXT;
        image_attribs[ai++] = (EGLint)ctx->fb2_offsets[1];
        image_attribs[ai++] = EGL_DMA_BUF_PLANE1_PITCH_EXT;
        image_attribs[ai++] = (EGLint)ctx->fb2_pitches[1];
        image_attribs[ai++] = EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT;
        image_attribs[ai++] = (EGLint)(modifier & 0xFFFFFFFF);
        image_attribs[ai++] = EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT;
        image_attribs[ai++] = (EGLint)(modifier >> 32);
    }

    /* Plane 2: Clear Color metadata (Gen12+ CCS_CC) */
    if (ctx->fb2_num_planes >= 3 && modifier != DRM_FORMAT_MOD_INVALID) {
        drmtap_debug_log(ctx, "egl: adding CC plane2 "
            "(offset=%u pitch=%u)",
            ctx->fb2_offsets[2], ctx->fb2_pitches[2]);
        image_attribs[ai++] = EGL_DMA_BUF_PLANE2_FD_EXT;
        image_attribs[ai++] = dma_buf_fd;
        image_attribs[ai++] = EGL_DMA_BUF_PLANE2_OFFSET_EXT;
        image_attribs[ai++] = (EGLint)ctx->fb2_offsets[2];
        image_attribs[ai++] = EGL_DMA_BUF_PLANE2_PITCH_EXT;
        image_attribs[ai++] = (EGLint)ctx->fb2_pitches[2];
        image_attribs[ai++] = EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT;
        image_attribs[ai++] = (EGLint)(modifier & 0xFFFFFFFF);
        image_attribs[ai++] = EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT;
        image_attribs[ai++] = (EGLint)(modifier >> 32);
    }

    image_attribs[ai++] = EGL_NONE;

    drmtap_debug_log(ctx, "EGL: tid=%lu creating EGLImage: fd=%d %ux%u stride=%u fourcc=0x%x mod=0x%lx ai=%d",
            (unsigned long)pthread_self(), dma_buf_fd, width, height, stride, fourcc, (unsigned long)modifier, ai);

    /* Import DMA-BUF as EGLImage */
    EGLImageKHR image = pfn_eglCreateImageKHR(
        state.display, EGL_NO_CONTEXT,
        EGL_LINUX_DMA_BUF_EXT, NULL, image_attribs);
    if (image == EGL_NO_IMAGE_KHR) {
        EGLint first_err = eglGetError();
        drmtap_debug_log(ctx, "EGL: eglCreateImage FAILED: err=0x%x fourcc=0x%x mod=0x%lx",
                first_err, fourcc, (unsigned long)modifier);
        drmtap_debug_log(ctx, "egl: eglCreateImage failed: 0x%x "
                         "(fourcc=%s modifier=0x%lx)",
                         first_err, drmtap_fourcc_str(fourcc, (char[11]){0}),
                         (unsigned long)modifier);

        /* The XRGB8888 retries below reinterpret the buffer as a single 8-bit RGB
         * plane at the source stride. That is only safe for a single-plane 8-bit
         * RGB scanout (XRGB8888 / ARGB8888) whose exact fourcc a driver refuses.
         * For anything else it samples the wrong layout and returns corruption as
         * success:
         *   - a high-bit-depth source (10-bit XR30 / 16-bit XR48 family): wrong bit depth;
         *   - a BGR order (XBGR / ABGR): swapped red and blue;
         *   - a multi-plane / CCS-compressed buffer: the retry emits only plane 0, so
         *     the auxiliary (compression) planes are dropped and the shader samples
         *     compressed data as pixels.
         * In every such case, fail the import so the caller falls back (CPU reduce,
         * or ending the stream) rather than forwarding a corrupt frame. */
        int retry_safe = (ctx->fb2_num_planes <= 1) &&
                         (fourcc == DRM_FORMAT_XRGB8888 ||
                          fourcc == DRM_FORMAT_ARGB8888);
        if (!retry_safe) {
            drmtap_debug_log(ctx, "egl: no XRGB8888 retry for fourcc %s "
                             "planes=%d modifier=0x%lx (would corrupt); failing "
                             "import so the caller falls back",
                             drmtap_fourcc_str(fourcc, (char[11]){0}), ctx->fb2_num_planes,
                             (unsigned long)modifier);
            return EGL_NO_IMAGE_KHR;
        }

        /* Retry with XRGB8888 but keep modifier — the driver needs
         * the modifier for detiling but may support 8-bit import */
        uint32_t xrgb8888 = DRM_FORMAT_XRGB8888;
        EGLint retry_attribs[32];
        int ri = 0;
        retry_attribs[ri++] = EGL_WIDTH;
        retry_attribs[ri++] = (EGLint)width;
        retry_attribs[ri++] = EGL_HEIGHT;
        retry_attribs[ri++] = (EGLint)height;
        retry_attribs[ri++] = EGL_LINUX_DRM_FOURCC_EXT;
        retry_attribs[ri++] = (EGLint)xrgb8888;
        retry_attribs[ri++] = EGL_DMA_BUF_PLANE0_FD_EXT;
        retry_attribs[ri++] = dma_buf_fd;
        retry_attribs[ri++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
        retry_attribs[ri++] = (EGLint)ctx->fb2_offsets[0];
        retry_attribs[ri++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
        retry_attribs[ri++] = (EGLint)stride;
        if (modifier != DRM_FORMAT_MOD_INVALID) {
            retry_attribs[ri++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
            retry_attribs[ri++] = (EGLint)(modifier & 0xFFFFFFFF);
            retry_attribs[ri++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
            retry_attribs[ri++] = (EGLint)(modifier >> 32);
        }
        retry_attribs[ri++] = EGL_NONE;

        drmtap_debug_log(ctx, "egl: retrying with XRGB8888 + modifier");
        image = pfn_eglCreateImageKHR(
            state.display, EGL_NO_CONTEXT,
            EGL_LINUX_DMA_BUF_EXT, NULL, retry_attribs);

        if (image == EGL_NO_IMAGE_KHR && modifier == DRM_FORMAT_MOD_LINEAR) {
            /* Last resort: XRGB8888 with NO modifier attributes, for a driver
             * that rejects the explicit-modifier form but accepts the implicit
             * one. Gated to a LINEAR source on purpose: dropping a REAL tiling
             * modifier would make EGL sample the tiled bytes as linear and return
             * corruption reported as success, so an explicitly-tiled buffer stops
             * at the modifier retry above and lets the caller fall back. (A LINEAR
             * source has no tiling to lose; an INVALID modifier already took the
             * no-modifier path in the retry above, so repeating it here is
             * pointless -- the same call would fail identically.) */
            ri = 0;
            retry_attribs[ri++] = EGL_WIDTH;
            retry_attribs[ri++] = (EGLint)width;
            retry_attribs[ri++] = EGL_HEIGHT;
            retry_attribs[ri++] = (EGLint)height;
            retry_attribs[ri++] = EGL_LINUX_DRM_FOURCC_EXT;
            retry_attribs[ri++] = (EGLint)xrgb8888;
            retry_attribs[ri++] = EGL_DMA_BUF_PLANE0_FD_EXT;
            retry_attribs[ri++] = dma_buf_fd;
            retry_attribs[ri++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
            retry_attribs[ri++] = (EGLint)ctx->fb2_offsets[0];
            retry_attribs[ri++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
            retry_attribs[ri++] = (EGLint)stride;
            retry_attribs[ri++] = EGL_NONE;

            drmtap_debug_log(ctx, "egl: retrying XRGB8888 no-modifier (linear)");
            image = pfn_eglCreateImageKHR(
                state.display, EGL_NO_CONTEXT,
                EGL_LINUX_DMA_BUF_EXT, NULL, retry_attribs);
        }

        if (image == EGL_NO_IMAGE_KHR) {
            drmtap_debug_log(ctx, "EGL: retry XRGB8888+nomod also FAILED: err=0x%x", eglGetError());
            drmtap_debug_log(ctx, "egl: all retries failed: 0x%x",
                             eglGetError());
            return EGL_NO_IMAGE_KHR;
        }
        drmtap_debug_log(ctx, "EGL: retry SUCCEEDED");
        drmtap_debug_log(ctx, "egl: retry succeeded");
    }
    return image;
}

/* Wrap an EGLImage in a GL_TEXTURE_EXTERNAL_OES texture (the GPU detiles
 * transparently when sampling it). Leaves the texture bound on unit 0. */
static int egl_make_external_texture(drmtap_ctx *ctx, EGLImageKHR image,
                                     GLuint *out_texture) {
    GLuint ext_texture;
    glGenTextures(1, &ext_texture);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, ext_texture);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S,
                    GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T,
                    GL_CLAMP_TO_EDGE);
    pfn_glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, image);

    GLenum gl_err = glGetError();
    drmtap_debug_log(ctx, "EGL: glEGLImageTargetTexture2DOES: gl_err=0x%x", gl_err);
    if (gl_err != GL_NO_ERROR) {
        drmtap_debug_log(ctx, "egl: glEGLImageTargetTexture2DOES failed: 0x%x",
                         gl_err);
        glDeleteTextures(1, &ext_texture);
        return -EIO;
    }
    *out_texture = ext_texture;
    return 0;
}

/* ========================================================================= */
/* Public API                                                                */
/* ========================================================================= */

/**
 * Check if EGL detiling is available on this system.
 * Returns 1 if EGL + GLES are functional, 0 otherwise.
 */
int drmtap_gpu_egl_available(drmtap_ctx *ctx) {
    /* Escape hatch: DRMTAP_NO_EGL=1 forces the CPU deswizzle/convert path (used
     * to exercise or debug it, and by the convert tests/fuzzer which target the
     * untrusted-descriptor handling that lives on the CPU side). */
    const char *no_egl = secure_getenv("DRMTAP_NO_EGL");
    if (no_egl && no_egl[0] == '1') {
        return 0;
    }
    if (ctx && ctx->egl_refused) {
        return 0;
    }
    /* EGL availability is a static property of the GPU, but this is called on
     * every captured frame — so it must stay cheap. It is a property PER DEVICE
     * (a compute GPU with no EGL next to one with it), so the answer comes from
     * the per-device display table, which memoizes both outcomes; after the
     * first call this is a locked string compare.
     *
     * CRITICAL: this must NOT call eglTerminate() on the display. That display
     * is the SAME one used by the live detile contexts on this device.
     * Terminating it here — while another capture thread is mid-eglCreateImage —
     * invalidates that thread's display and makes its detile fail with
     * EGL_NOT_INITIALIZED, so it falls back to returning the raw
     * tiled/compressed buffer (garbage/color corruption). Concurrent captures
     * (e.g. two monitors viewed at once) hit this constantly. */
    static pthread_mutex_t procs_lk = PTHREAD_MUTEX_INITIALIZER;
    static int procs_ok = -1;
    pthread_mutex_lock(&procs_lk);
    if (procs_ok < 0) {
        procs_ok = load_egl_procs() < 0 ? 0 : 1;
    }
    pthread_mutex_unlock(&procs_lk);
    if (!procs_ok) {
        return 0;
    }
    /* Intentionally no eglTerminate() on the returned display — see above. */
    return egl_display_for_ctx(ctx) != EGL_NO_DISPLAY;
}

static void set_hdr_tonemap_uniforms(GLuint prog, const drmtap_ctx *ctx) {
    uint32_t mn = (ctx->cur_hdr_max_nits > 0) ? ctx->cur_hdr_max_nits : 1000u;
    float sdr_w = (float)ctx->sdr_white_nits;
    glUniform1f(glGetUniformLocation(prog, "u_sdr_white"), sdr_w);
    glUniform1f(glGetUniformLocation(prog, "u_peak_n"),
                (float)((double)mn / (double)sdr_w));
    glUniform1i(glGetUniformLocation(prog, "u_transfer"),
                ctx->cur_hdr_eotf == DRMTAP_EOTF_HLG ? 1 : 0);
    glUniform1f(glGetUniformLocation(prog, "u_hlg_lw"), (float)mn);
}

/**
 * Convert a tiled DMA-BUF framebuffer to linear RGBA pixels using EGL/GL.
 *
 * This is the universal GPU detiling path. The GPU driver handles its
 * own tiling format transparently when the DMA-BUF is imported as an
 * EGLImage with the correct modifier.
 *
 * @param ctx       Capture context
 * @param dma_buf_fd  DMA-BUF file descriptor
 * @param width     Framebuffer width
 * @param height    Framebuffer height
 * @param stride    Framebuffer stride (bytes per row)
 * @param fourcc    DRM fourcc format (e.g., DRM_FORMAT_XRGB8888)
 * @param modifier  DRM framebuffer modifier (tiling info)
 * @param out_data  Output: allocated linear RGBA buffer (caller must free)
 * @param out_size  Output: size of the allocated buffer
 * @return 0 on success, negative errno on error
 */
static int egl_convert_impl(drmtap_ctx *ctx,
                            int dma_buf_fd,
                            uint32_t width, uint32_t height,
                            uint32_t stride, uint32_t fourcc,
                            uint64_t modifier, uint32_t fb_id,
                            void **out_data, size_t *out_size);

/* Public entry point: serialize GPU detiles across the whole process.
 *
 * Each capture runs on its own thread with its own thread-local EGL context, but
 * the GPU is the real bottleneck. When two 4K monitors are captured at once,
 * letting both detiles run concurrently makes each take longer (wall-clock) than
 * the compositor's page-flip interval, so the live scanout buffer is recycled
 * mid-read and the CCS-compressed result comes out as garbage/color corruption.
 * A single process-global lock keeps every detile short enough to complete within
 * one flip interval, which eliminates the corruption while each thread still owns
 * its EGL context. The layer composition below takes the same lock. */
static pthread_mutex_t g_convert_lock = PTHREAD_MUTEX_INITIALIZER;
int drmtap_gpu_egl_convert(drmtap_ctx *ctx,
                           int dma_buf_fd,
                           uint32_t width, uint32_t height,
                           uint32_t stride, uint32_t fourcc,
                           uint64_t modifier, uint32_t fb_id,
                           void **out_data, size_t *out_size) {
    pthread_mutex_lock(&g_convert_lock);
    int _ret = egl_convert_impl(ctx, dma_buf_fd, width, height, stride, fourcc,
                                modifier, fb_id, out_data, out_size);
    pthread_mutex_unlock(&g_convert_lock);
    return _ret;
}

static int egl_convert_impl(drmtap_ctx *ctx,
                            int dma_buf_fd,
                            uint32_t width, uint32_t height,
                            uint32_t stride, uint32_t fourcc,
                            uint64_t modifier, uint32_t fb_id,
                            void **out_data, size_t *out_size) {
    if (!ctx || !out_data || !out_size) {
        return -EINVAL;
    }
    int hash_was_valid = state.hash.valid;
    state.hash.valid = 0;   /* valid again only after a skip or a committed convert */
    state.hash.fresh = 0;
    /* Bound the dimensions before anything multiplies them. The readback below is
     * sized width*height*4, and width does not go through validate_fb_size (which
     * bounds stride*height only), so an out-of-range width from a wire/IPC peer
     * could wrap that product and give a large glReadPixels a small destination --
     * now more than a library-internal concern, since the destination can be the
     * caller's buffer (drmtap_set_output_buffer). */
    int dim = drmtap_validate_fb_dims(width, height);
    if (dim != 0) {
        drmtap_set_error(ctx, "refusing %ux%u scanout: implausible geometry", width,
                         height);
        return dim;
    }

    /* Lazy-init this thread's EGL context. `state` is the file-scope
     * thread-local defined above; it is freed by drmtap_gpu_egl_thread_cleanup()
     * on close. (A `_Thread_local` is per-thread, so there is no cross-thread
     * owner check to do here — each thread only ever sees its own instance.) */
    int ret;

    drmtap_debug_log(ctx, "EGL: state.initialized=%d", state.initialized);
    /* The GL context, its shaders and the cached EGLImages all belong to ONE
     * EGLDisplay, i.e. one DRM device. If this thread previously converted for
     * a different device, none of that state can serve the new one — tear it
     * down and rebuild rather than sample another GPU's display. (Comparing the
     * device path, not the display handle, keeps this off the lock on the
     * per-frame path.) */
    if (state.initialized && strcmp(state.device_path, ctx->device_path) != 0) {
        drmtap_debug_log(ctx, "egl: thread moved from %s to %s, rebuilding the "
                         "GL context on the new device",
                         state.device_path, ctx->device_path);
        egl_cleanup(&state);
    }
    if (!state.initialized) {
        ret = egl_init(ctx, &state);
        drmtap_debug_log(ctx, "EGL: egl_init returned %d", ret);
        if (ret < 0) {
            return ret;
        }
    }

    /* Ensure display is initialized for this thread and context is current */
    eglBindAPI(EGL_OPENGL_ES_API);
    {
        EGLint _maj, _min;
        eglInitialize(state.display, &_maj, &_min);  /* no-op if already init */
    }
    if (!eglMakeCurrent(state.display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                        state.context)) {
        /* Without a current context every GL call below is a no-op that leaves
         * the output buffer undefined; fail instead of returning garbage. */
        drmtap_debug_log(ctx, "EGL: eglMakeCurrent in convert failed: 0x%x", eglGetError());
        return -EIO;
    }

    /* ── Import-once: EGLImage cache keyed by fb_id ── */
    /* slot is only ever read through (the writes go through `dst`/`s`), so it
     * is const; free_slot/dst stay mutable because they populate a slot. */
    const egl_image_slot_t *slot = NULL;
    egl_image_slot_t *free_slot = NULL;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint ext_texture = 0;
    int use_cache = (fb_id != 0 && !state.cache_disabled);

    /* Real buffer identity: a DMA-BUF has a unique inode that is stable across
     * re-exports of the same underlying scanout BO and changes when the BO
     * changes. KMS recycles a freed fb_id onto a brand-new BO that can have
     * BYTE-IDENTICAL geometry, so geometry alone cannot tell "same fb, live
     * buffer" from "same id, new buffer" — the inode can. Captured when a real
     * fd is supplied; 0 (fd == -1, the known-cached contract, or fstat failed)
     * means "trust fb_id + geometry". */
    ino_t cur_inode = 0;
    if (dma_buf_fd >= 0) {
        struct stat st;
        if (fstat(dma_buf_fd, &st) == 0) {
            cur_inode = st.st_ino;
        }
    }

    if (use_cache) {
        for (int i = 0; i < DRMTAP_EGL_IMAGE_SLOTS; i++) {
            egl_image_slot_t *s = &state.image_slots[i];
            if (s->fb_id == 0) {
                if (!free_slot) {
                    free_slot = s;
                }
                continue;
            }
            if (s->fb_id != fb_id || s->owner != ctx) {
                continue;
            }
            int geom_match =
                (s->width == width && s->height == height &&
                 s->stride == stride && s->fourcc == fourcc &&
                 s->modifier == modifier &&
                 s->num_planes == ctx->fb2_num_planes &&
                 memcmp(s->offsets, ctx->fb2_offsets, sizeof(s->offsets)) == 0 &&
                 memcmp(s->pitches, ctx->fb2_pitches, sizeof(s->pitches)) == 0 &&
                 s->yuv_hint == 0);
            /* Identity holds unless BOTH inodes are known and differ — i.e. a
             * recycled fb_id on a new buffer. If either is unknown, geometry
             * is the best signal we have and we trust it. */
            int ident_match =
                (cur_inode == 0 || s->buf_inode == 0 ||
                 s->buf_inode == cur_inode);
            if (geom_match && ident_match) {
                slot = s;
                break;
            }
            /* Different geometry, or same geometry but the buffer identity
             * changed (fb_id recycled onto a new BO) — the cached import is
             * stale. Drop it and reuse the slot for the fresh import. */
            egl_image_slot_release(&state, s);
            if (!free_slot) {
                free_slot = s;
            }
        }
    }

    if (slot) {
        /* Cache hit: the EGLImage aliases the live scanout buffer, so binding
         * the cached external texture samples the CURRENT frame content — no
         * re-import, no texture churn. */
        image = slot->image;
        ext_texture = slot->texture;
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, ext_texture);
    } else {
        if (dma_buf_fd < 0) {
            drmtap_set_error(ctx, "egl: fb_id %u is not cached and no "
                             "dma-buf fd was supplied", fb_id);
            return -EINVAL;
        }
        image = egl_import_dmabuf(ctx, dma_buf_fd, width, height, stride,
                                  fourcc, modifier);
        if (image == EGL_NO_IMAGE_KHR) {
            return -EIO;
        }
        ret = egl_make_external_texture(ctx, image, &ext_texture);
        if (ret != 0) {
            pfn_eglDestroyImageKHR(state.display, image);
            return ret;
        }
        if (use_cache) {
            /* Adopt the fresh import into a slot: reuse a free one, else
             * round-robin evict (compositors cycle 2-3 buffers, so with 4
             * slots eviction only happens on pathological flip patterns). */
            egl_image_slot_t *dst = free_slot;
            if (!dst) {
                dst = &state.image_slots[state.next_evict %
                                         DRMTAP_EGL_IMAGE_SLOTS];
                state.next_evict++;
                egl_image_slot_release(&state, dst);
            }
            dst->owner = ctx;
            dst->fb_id = fb_id;
            dst->width = width;
            dst->height = height;
            dst->stride = stride;
            dst->fourcc = fourcc;
            dst->modifier = modifier;
            dst->num_planes = ctx->fb2_num_planes;
            memcpy(dst->offsets, ctx->fb2_offsets, sizeof(dst->offsets));
            memcpy(dst->pitches, ctx->fb2_pitches, sizeof(dst->pitches));
            dst->buf_inode = cur_inode;
            dst->yuv_hint = 0;
            dst->image = image;
            dst->texture = ext_texture;
            slot = dst;
        }
    }

    int hdr_on = (ctx->cur_hdr_eotf == DRMTAP_EOTF_PQ ||
                  ctx->cur_hdr_eotf == DRMTAP_EOTF_HLG) ? 1 : 0;

    /* Ensure output texture */
    ensure_linear_texture(&state, width, height);

    /* Setup FBO with linear output texture */
    glBindFramebuffer(GL_FRAMEBUFFER, state.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, state.linear_texture, 0);
    glViewport(0, 0, width, height);

    /* Render fullscreen quad: external texture → linear FBO */
    glUseProgram(state.program);
    glUniform1i(glGetUniformLocation(state.program, "image"), 0);

    /* HDR10 scanout: tone-map PQ/BT.2020 -> SDR in the shader. eotf/peak come
     * from the connector HDR_OUTPUT_METADATA (carried on ctx). ctx is
     * non-NULL here — the function returns -EINVAL up top otherwise. */
    glUniform1i(glGetUniformLocation(state.program, "u_hdr"), hdr_on);
    ret = bind_gamma_lut_texture(&state, ctx, state.program, hdr_on);
    if (ret != 0) {
        goto cleanup;
    }
    set_hdr_tonemap_uniforms(state.program, ctx);
    if (hdr_on) {
        drmtap_debug_log(ctx, "EGL: HDR tone-map in shader (peak=%u nits, sdr_white=%u nits)",
                         ctx->cur_hdr_max_nits, ctx->sdr_white_nits);
    }

    /* Fullscreen triangle strip.
     * Use standard unflipped coordinates. The EGL texture is natively
     * horizontally mirrored on Gen12 CCS. We fix this by flipping the
     * X coordinate in the fragment shader (1.0 - v_texcoord.x) to avoid
     * any vertex winding or Culling anomalies. */
    static const float vertices[] = {
        /* position    texcoord (unflipped) */
        -1.0f, -1.0f,  0.0f, 0.0f,
         1.0f, -1.0f,  1.0f, 0.0f,
        -1.0f,  1.0f,  0.0f, 1.0f,
         1.0f,  1.0f,  1.0f, 1.0f,
    };
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          vertices);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          vertices + 2);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);

    /* Ensure GPU rendering is complete before reading back */
    glFinish();
    /* Below 1080p the convert is already cheap; the hash pass costs more than it saves
     * (measured: 1024x600 on Jetson Orin, 0.9 -> 1.5 ms CPU per frame). */
    int hashing = state.hash.on && !ctx->user_out &&
                  (uint64_t)width * height >= 1920u * 1080u;
    int untouched = (ctx->out_gen == state.hash.gen);
    if (hashing) {
        /* The hash pass below drains glGetError; take the render pass error first,
         * or a lost context would pass as an unchanged frame. */
        GLenum render_err = glGetError();
        if (render_err != GL_NO_ERROR) {
            drmtap_debug_log(ctx, "EGL: GL error 0x%x across convert, failing", render_err);
            ret = -EIO;
            goto cleanup;
        }
    }

    /* Read the linear pixels straight into the destination, which is the CALLER's
     * buffer when it set one (drmtap_set_output_buffer) and otherwise the ctx-owned
     * grow-once buffer (capped at DRMTAP_MAX_FB_BYTES), so steady-state conversion
     * performs zero per-frame allocations. glReadPixels writes wherever it is
     * pointed, so a caller-supplied destination costs nothing here and removes the
     * caller's whole-frame memcpy. The internal buffer belongs to the context and
     * is freed in drmtap_close(); callers must not free it. */
    size_t rgba_size = (size_t)width * height * 4;
    void *dst = NULL;
    ret = drmtap_ensure_out(ctx, rgba_size, &dst);
    if (ret != 0) {
        /* ensure_out names the caller-buffer refusal itself; say something for the
         * library-owned allocation failure too, or the caller gets a bare errno out
         * of a detile with drmtap_error() still holding an older message. */
        if (ret != -ENOSPC) {
            drmtap_set_error(ctx, "cannot allocate %zu bytes for the %ux%u detile "
                             "output: %s", rgba_size, width, height, strerror(-ret));
        }
        goto cleanup;
    }
    if (hashing && hash_check(ctx, &state.hash, hash_was_valid && untouched,
                              state.linear_texture, width, height, fourcc, modifier, dst)) {
        /* The image just rendered equals the last one read back: same buffer. */
        state.hash.gen = ctx->out_gen;
        *out_data = dst;
        *out_size = rgba_size;
        ret = 0;
        goto cleanup;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, state.fbo);   /* the hash pass rebound it */
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, dst);
    /* A GL error across the render + readback (notably GL_CONTEXT_LOST after a GPU
     * reset/TDR) means the destination holds stale or undefined pixels. Fail closed
     * instead of returning them as a valid frame. This glGetError also drains the
     * error state so the next convert starts clean. */
    GLenum gl_err = glGetError();
    if (gl_err != GL_NO_ERROR) {
        drmtap_debug_log(ctx, "EGL: GL error 0x%x across convert, failing", gl_err);
        ret = -EIO;
        goto cleanup;
    }

    /* NOTE: CPU horizontal flip removed. The EGL DMA-BUF import with
     * standard texcoords (no shader manipulation) produces correct
     * orientation. The previous CPU flip was compensating for a shader-
     * based X flip (1.0 - v_texcoord.x) that has since been removed. */

    *out_data = dst;
    *out_size = rgba_size;
    ret = 0;
    if (hashing && state.hash.on && state.hash.fresh) {
        hash_commit(ctx, &state.hash, width, height, fourcc, modifier, dst);
        state.hash.gen = ctx->out_gen;
    }

    drmtap_debug_log(ctx, "egl: converted %ux%u tiled→linear (%zu bytes)",
                     width, height, rgba_size);

cleanup:
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    if (!slot) {
        /* Uncached import (fb_id 0, or cache disabled): per-call lifetime,
         * exactly the pre-cache behaviour. A cached import stays alive in its
         * slot until eviction or egl_cleanup(). */
        glDeleteTextures(1, &ext_texture);
        pfn_eglDestroyImageKHR(state.display, image);
    }

    /* The context stays current on this (capture) thread and is reused across
     * calls — each thread owns its own thread-local context. It is released by
     * drmtap_gpu_egl_thread_cleanup() at drmtap_close() / thread exit. */
    return ret;
}

/* ========================================================================= */
/* Multi-plane composition                                                   */
/* ========================================================================= */
/*
 * A frame whose CRTC blends several planes (a window on an overlay or underlay
 * plane, rustdesk/rustdesk#17187) is rebuilt here the way the display engine
 * builds it: a CRTC-sized target cleared to black, then every layer drawn bottom
 * to top over its CRTC rectangle, sampled from its SRC rectangle, with the
 * plane's own blend mode and alpha. The single-plane convert above is left alone,
 * so a one-layer frame costs exactly what it did.
 *
 * The shader always emits PRE-MULTIPLIED colour and the blend is (ONE,
 * ONE_MINUS_SRC_ALPHA), which covers the three KMS modes with the kernel's own
 * formulas (drm_blend.c, "pixel blend mode"):
 *   None:           out = pa * C + (1 - pa) * dst
 *   Pre-multiplied: out = pa * C + (1 - pa * A) * dst
 *   Coverage:       out = pa * A * C + (1 - pa * A) * dst
 * HDR: the connector's PQ state applies to every layer (the kernel has no
 * per-plane colour pipeline here). On drivers with a renderable high-bit-depth
 * FBO, layers blend in their pre-CRTC encoding first and CRTC GAMMA_LUT + PQ
 * tone-mapping run once in Pass 2; otherwise we fall back to per-layer
 * tone-mapping in this shader.
 */
static const char *compose_fs_src =
    "#version 100\n"
    "#extension GL_OES_EGL_image_external : require\n"
    "precision highp float;\n"
    "uniform samplerExternalOES image;\n"
    "uniform sampler2D u_lut;\n"
    "uniform int u_has_lut;\n"
    "uniform int u_hdr;\n"
    "uniform float u_peak_n;\n"
    "uniform float u_sdr_white;\n"
    "uniform float u_alpha;\n"
    "uniform int u_blend;\n"
    "varying vec2 v_texcoord;\n"
    GLSL_HDR_TONEMAP_HELPERS
    "void main() {\n"
    "    vec4 c = texture2D(image, v_texcoord);\n"
    "    vec3 rgb = (u_hdr == 1) ? hdr_tonemap(c.rgb) : c.rgb;\n"
    "    float a;\n"
    "    if (u_blend == 2) {\n"
    "        a = u_alpha;\n"
    "        rgb = rgb * u_alpha;\n"
    "    } else if (u_blend == 1) {\n"
    "        a = c.a * u_alpha;\n"
    "        rgb = rgb * a;\n"
    "    } else {\n"
    "        a = c.a * u_alpha;\n"
    "        rgb = rgb * u_alpha;\n"
    "    }\n"
    "    gl_FragColor = vec4(rgb.b, rgb.g, rgb.r, a);\n"
    "}\n";

/* Pass 2 for HDR multi-plane composition (#78): Pass 1 blended all layers in
 * pre-CRTC encoding (swizzled BGRA, like normal compose) into a high-bit-depth
 * FBO. Read back as RGB (.bgr), apply CRTC GAMMA_LUT + PQ EOTF + tone-mapping
 * once, and write BGRA into linear_texture. */
static const char *hdr_post_fs_src =
    "#version 100\n"
    "precision highp float;\n"
    "uniform highp sampler2D image;\n"
    "uniform highp sampler2D u_lut;\n"
    "uniform int u_has_lut;\n"
    "uniform float u_peak_n;\n"
    "uniform float u_sdr_white;\n"
    "varying vec2 v_texcoord;\n"
    GLSL_HDR_TONEMAP_HELPERS
    "void main() {\n"
    "    vec3 rgb = hdr_tonemap(texture2D(image, v_texcoord).bgr);\n"
    "    gl_FragColor = vec4(rgb.b, rgb.g, rgb.r, 1.0);\n"
    "}\n";

/* Draw into tex through the compose FBO: attach it, full viewport, cleared to
 * opaque black with blending off, prog current with image on unit 0. */
static void compose_target(GLuint prog, GLuint tex, uint32_t width, uint32_t height) {
    glBindFramebuffer(GL_FRAMEBUFFER, state.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glViewport(0, 0, (GLsizei)width, (GLsizei)height);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "image"), 0);
}
/* Release the two-pass HDR target and back off for DRMTAP_HDR_RETRY_FRAMES (or
 * until the target dimensions change) after a probe or pass failure. */
static void hdr_two_pass_backoff(const drmtap_ctx *ctx, egl_state_t *st,
                                 uint32_t w, uint32_t h,
                                 const char *stage, GLenum err) {
    while (glGetError() != GL_NO_ERROR) {}
    glBindFramebuffer(GL_FRAMEBUFFER, st->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           st->linear_texture, 0);
    if (st->hdr_compose_texture) {
        glDeleteTextures(1, &st->hdr_compose_texture);
        st->hdr_compose_texture = 0;
    }
    st->hdr_tex_width = 0;
    st->hdr_tex_height = 0;
    st->hdr_tex_retry_frames = DRMTAP_HDR_RETRY_FRAMES;
    st->hdr_tex_fail_w = w;
    st->hdr_tex_fail_h = h;
    if (!st->hdr_tex_logged_fallback) {
        st->hdr_tex_logged_fallback = 1;
        if (err != GL_NO_ERROR) {
            drmtap_debug_log(ctx, "EGL: HDR two-pass %s failed (0x%x); falling back to "
                             "single-pass per-layer conversion", stage, err);
        } else {
            drmtap_debug_log(ctx, "EGL: HDR two-pass %s unavailable; falling back to "
                             "single-pass per-layer conversion", stage);
        }
    }
}

/* Allocate (or resize) a high-bit-depth FBO texture for pre-CRTC HDR plane
 * blending: avoids quantizing 10/16-bit HDR to 8-bit before GAMMA_LUT/PQ EOTF.
 * Caller guarantees the GL error queue is clean on entry. Returns 1 when ready,
 * 0 when no renderable target could be allocated (caller falls back). */
static int ensure_hdr_compose_texture(const drmtap_ctx *ctx, egl_state_t *st,
                                      uint32_t w, uint32_t h) {
    if (st->hdr_compose_texture && st->hdr_tex_width == w && st->hdr_tex_height == h) {
        return 1;
    }
    if (st->hdr_compose_texture) {
        glDeleteTextures(1, &st->hdr_compose_texture);
        st->hdr_compose_texture = 0;
        st->hdr_tex_width = 0;
        st->hdr_tex_height = 0;
    }

    static const struct {
        GLint internal_fmt;
        GLenum fmt;
        GLenum type;
        int need_es3;
        const char *name;
    } cands[] = {
        { GL_RGBA16F,  GL_RGBA, GL_HALF_FLOAT,                  1, "RGBA16F" },
        { GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, 1, "RGB10_A2" },
        { GL_RGBA,     GL_RGBA, GL_HALF_FLOAT_OES,              0, "RGBA+HALF_FLOAT_OES" },
    };

    glBindFramebuffer(GL_FRAMEBUFFER, st->fbo);
    for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
        if (cands[i].need_es3 && !st->gles_es3) {
            continue;
        }
        GLuint tex = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, cands[i].internal_fmt,
                     (GLsizei)w, (GLsizei)h, 0, cands[i].fmt, cands[i].type, NULL);
        GLenum err = glGetError();
        if (err == GL_NO_ERROR) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                   GL_TEXTURE_2D, tex, 0);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
                glGetError() == GL_NO_ERROR) {
                glBindTexture(GL_TEXTURE_2D, 0);
                st->hdr_compose_texture = tex;
                st->hdr_tex_width = w;
                st->hdr_tex_height = h;
                st->hdr_target_probed = 1;
                drmtap_debug_log(ctx, "EGL: HDR two-pass compose target %ux%u (%s)",
                                 w, h, cands[i].name);
                return 1;
            }
        }
        while (glGetError() != GL_NO_ERROR) {}
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, 0, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glDeleteTextures(1, &tex);
    }

    if (st->hdr_target_probed == 0) {
        st->hdr_target_probed = -1;
    }
    hdr_two_pass_backoff(ctx, st, w, h, "target probe", GL_NO_ERROR);
    return 0;
}

/* YUV fourccs the external sampler converts; they take the colour hints below. */
static int egl_fourcc_is_yuv(uint32_t f) {
    switch (f) {
    case DRM_FORMAT_NV12: case DRM_FORMAT_NV21: case DRM_FORMAT_NV16:
    case DRM_FORMAT_NV61: case DRM_FORMAT_NV24: case DRM_FORMAT_NV42:
    case DRM_FORMAT_P010: case DRM_FORMAT_P012: case DRM_FORMAT_P016:
    case DRM_FORMAT_YUYV: case DRM_FORMAT_YVYU: case DRM_FORMAT_UYVY:
    case DRM_FORMAT_VYUY: case DRM_FORMAT_AYUV: case DRM_FORMAT_XYUV8888:
    case DRM_FORMAT_YUV420: case DRM_FORMAT_YVU420: case DRM_FORMAT_YUV422:
    case DRM_FORMAT_YVU422: case DRM_FORMAT_YUV444: case DRM_FORMAT_YVU444:
        return 1;
    default:
        return 0;
    }
}

/* The YCbCr hints egl_import_layer() gives a layer, as an import-cache key. */
static uint32_t egl_layer_yuv_hint(const drmtap_layer *l) {
    return egl_fourcc_is_yuv(l->format) ? 1 + l->color_encoding * 4 + l->color_range : 0;
}
/* Import one layer's framebuffer: every plane with its own fd, offset and pitch,
 * the modifier on each plane when the fb has one, and the YCbCr hints for YUV. */
static EGLImageKHR egl_import_layer(drmtap_ctx *ctx, const drmtap_layer_set *set,
                                    const drmtap_layer *l) {
    static const EGLint fd_attr[4] = {
        EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
        EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT };
    static const EGLint off_attr[4] = {
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
        EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT };
    static const EGLint pitch_attr[4] = {
        EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
        EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT };
    static const EGLint mlo_attr[4] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT };
    static const EGLint mhi_attr[4] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT };
    EGLint a[64];
    int ai = 0;
    uint32_t np = l->num_planes > 4 ? 4 : l->num_planes;
    a[ai++] = EGL_WIDTH;
    a[ai++] = (EGLint)l->fb_width;
    a[ai++] = EGL_HEIGHT;
    a[ai++] = (EGLint)l->fb_height;
    a[ai++] = EGL_LINUX_DRM_FOURCC_EXT;
    a[ai++] = (EGLint)l->format;
    for (uint32_t p = 0; p < np; p++) {
        /* The packet decoder and the exporter both bound these; checked again
         * because this is the line that hands them to the driver. */
        if (l->fd_index[p] >= set->nfds || l->offsets[p] > (uint32_t)INT32_MAX ||
            l->pitches[p] > (uint32_t)INT32_MAX) {
            drmtap_set_error(ctx, "egl: layer plane %u out of range", p);
            return EGL_NO_IMAGE_KHR;
        }
        a[ai++] = fd_attr[p];
        a[ai++] = set->fds[l->fd_index[p]];
        a[ai++] = off_attr[p];
        a[ai++] = (EGLint)l->offsets[p];
        a[ai++] = pitch_attr[p];
        a[ai++] = (EGLint)l->pitches[p];
        if (l->modifier != DRM_FORMAT_MOD_INVALID) {
            a[ai++] = mlo_attr[p];
            a[ai++] = (EGLint)(l->modifier & 0xFFFFFFFF);
            a[ai++] = mhi_attr[p];
            a[ai++] = (EGLint)(l->modifier >> 32);
        }
    }
    if (egl_fourcc_is_yuv(l->format)) {
        a[ai++] = EGL_YUV_COLOR_SPACE_HINT_EXT;
        a[ai++] = l->color_encoding == DRMTAP_YCBCR_BT2020 ? EGL_ITU_REC2020_EXT
                : l->color_encoding == DRMTAP_YCBCR_BT709 ? EGL_ITU_REC709_EXT
                : EGL_ITU_REC601_EXT;
        a[ai++] = EGL_SAMPLE_RANGE_HINT_EXT;
        a[ai++] = l->color_range == DRMTAP_RANGE_FULL ? EGL_YUV_FULL_RANGE_EXT
                                                      : EGL_YUV_NARROW_RANGE_EXT;
    }
    a[ai++] = EGL_NONE;
    EGLImageKHR image = pfn_eglCreateImageKHR(state.display, EGL_NO_CONTEXT,
                                              EGL_LINUX_DMA_BUF_EXT, NULL, a);
    if (image == EGL_NO_IMAGE_KHR) {
        drmtap_debug_log(ctx, "egl: layer plane=%u fb=%u import failed: 0x%x "
                         "(fourcc=%s modifier=0x%llx planes=%u)",
                         l->plane_id, l->fb_id, eglGetError(),
                         drmtap_fourcc_str(l->format, (char[11]){0}), (unsigned long long)l->modifier, np);
    }
    return image;
}

/* 1 when `s` holds a texture an earlier layer of the frame being composed has
 * already picked. Such a slot must survive until the draw: releasing it (to evict,
 * or because a later layer has the same fb_id with another layout) would leave the
 * earlier layer drawing from a deleted texture, which comes out black. */
static int egl_slot_pinned(const egl_image_slot_t *s, egl_image_slot_t *const *pinned,
                           uint32_t npinned) {
    for (uint32_t i = 0; i < npinned; i++) {
        if (pinned[i] == s) {
            return 1;
        }
    }
    return 0;
}

/* The external texture for one layer: from the import cache when this fb_id was
 * imported with the same layout and buffer identity, else a fresh import that is
 * adopted into the cache. Slots in pinned[] (used by earlier layers of this frame)
 * are never released or reused; when no other slot is free the import stays
 * uncached for this frame. *uncached is set when the texture must be freed by the
 * caller after the frame. *slot_out is the cache slot used, or NULL. */
static int egl_layer_texture(drmtap_ctx *ctx, const drmtap_layer_set *set,
                             const drmtap_layer *l, GLuint *tex, EGLImageKHR *img,
                             int *uncached, egl_image_slot_t *const *pinned,
                             uint32_t npinned, egl_image_slot_t **slot_out) {
    *uncached = 0;
    *slot_out = NULL;
    int use_cache = (l->fb_id != 0 && !state.cache_disabled);
    ino_t cur_inode = 0;
    int fd0 = set->fds[l->fd_index[0]];
    if (fd0 >= 0) {
        struct stat st;
        if (fstat(fd0, &st) == 0) {
            cur_inode = st.st_ino;
        }
    }
    int np = (int)l->num_planes;
    egl_image_slot_t *free_slot = NULL;
    if (use_cache) {
        for (int i = 0; i < DRMTAP_EGL_IMAGE_SLOTS; i++) {
            egl_image_slot_t *s = &state.image_slots[i];
            if (s->fb_id == 0) {
                if (!free_slot) {
                    free_slot = s;
                }
                continue;
            }
            if (s->fb_id != l->fb_id || s->owner != ctx) {
                continue;
            }
            int geom_match = (s->width == l->fb_width && s->height == l->fb_height &&
                              s->stride == l->pitches[0] && s->fourcc == l->format &&
                              s->modifier == l->modifier && s->num_planes == np &&
                              memcmp(s->offsets, l->offsets, sizeof(s->offsets)) == 0 &&
                              memcmp(s->pitches, l->pitches, sizeof(s->pitches)) == 0 &&
                              s->yuv_hint == egl_layer_yuv_hint(l));
            int ident_match = (cur_inode == 0 || s->buf_inode == 0 ||
                               s->buf_inode == cur_inode);
            if (geom_match && ident_match) {
                *tex = s->texture;
                *img = s->image;
                *slot_out = s;
                return 0;
            }
            if (egl_slot_pinned(s, pinned, npinned)) {
                continue;   /* an earlier layer of this frame draws from it */
            }
            egl_image_slot_release(&state, s);
            if (!free_slot) {
                free_slot = s;
            }
        }
    }
    EGLImageKHR image = egl_import_layer(ctx, set, l);
    if (image == EGL_NO_IMAGE_KHR) {
        return -EIO;
    }
    GLuint t = 0;
    int ret = egl_make_external_texture(ctx, image, &t);
    if (ret != 0) {
        pfn_eglDestroyImageKHR(state.display, image);
        return ret;
    }
    egl_image_slot_t *dst = use_cache ? free_slot : NULL;
    if (use_cache && !dst) {
        /* Round-robin eviction, skipping the slots this frame already uses. */
        for (int k = 0; k < DRMTAP_EGL_IMAGE_SLOTS; k++) {
            egl_image_slot_t *c = &state.image_slots[state.next_evict % DRMTAP_EGL_IMAGE_SLOTS];
            state.next_evict++;
            if (!egl_slot_pinned(c, pinned, npinned)) {
                dst = c;
                break;
            }
        }
        if (dst) {
            egl_image_slot_release(&state, dst);
        }
    }
    if (!dst) {
        /* Cache disabled, fb_id 0, or every slot held by this frame: freed after it. */
        *uncached = 1;
        *tex = t;
        *img = image;
        return 0;
    }
    dst->owner = ctx;
    dst->fb_id = l->fb_id;
    dst->width = l->fb_width;
    dst->height = l->fb_height;
    dst->stride = l->pitches[0];
    dst->fourcc = l->format;
    dst->modifier = l->modifier;
    dst->num_planes = np;
    memcpy(dst->offsets, l->offsets, sizeof(dst->offsets));
    memcpy(dst->pitches, l->pitches, sizeof(dst->pitches));
    dst->buf_inode = cur_inode;
    dst->yuv_hint = egl_layer_yuv_hint(l);
    dst->image = image;
    dst->texture = t;
    *tex = t;
    *img = image;
    *slot_out = dst;
    return 0;
}

/* Draw all layers of `set` with the currently bound compose program and FBO. */
static void compose_draw_layers(GLuint prog, const drmtap_layer_set *set,
                                const GLuint *texs, uint32_t width,
                                uint32_t height) {
    GLint loc_alpha = glGetUniformLocation(prog, "u_alpha");
    GLint loc_blend = glGetUniformLocation(prog, "u_blend");
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glActiveTexture(GL_TEXTURE0);
    for (uint32_t i = 0; i < set->count; i++) {
        const drmtap_layer *l = &set->layers[i];
        float pos[8], tex[8], v[16];
        drmtap_layer_quad(l, width, height, pos, tex);
        for (int k = 0; k < 4; k++) {
            v[k * 4 + 0] = pos[k * 2];
            v[k * 4 + 1] = pos[k * 2 + 1];
            v[k * 4 + 2] = tex[k * 2];
            v[k * 4 + 3] = tex[k * 2 + 1];
        }
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, texs[i]);
        glUniform1f(loc_alpha, (float)l->alpha / 65535.0f);
        glUniform1i(loc_blend, (int)l->blend);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), v);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), v + 2);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glDisable(GL_BLEND);
}

/* Key the skip-unchanged hash on, beside the size: no real fourcc. */
#define DRMTAP_COMPOSE_FOURCC 0x53504d43u  /* "CMPS" */

static int egl_compose_impl(drmtap_ctx *ctx, const drmtap_layer_set *set,
                            void **out_data, size_t *out_size) {
    if (!ctx || !set || !out_data || !out_size || set->count == 0 ||
        set->count > DRMTAP_MAX_LAYERS) {
        return -EINVAL;
    }
    int hash_was_valid = state.hash.valid;
    state.hash.valid = 0;
    state.hash.fresh = 0;
    uint32_t width = set->crtc_w, height = set->crtc_h;
    int dim = drmtap_validate_fb_dims(width, height);
    if (dim != 0) {
        drmtap_set_error(ctx, "refusing to compose %ux%u: implausible geometry", width,
                         height);
        return dim;
    }
    int ret;
    if (state.initialized && strcmp(state.device_path, ctx->device_path) != 0) {
        egl_cleanup(&state);
    }
    if (!state.initialized) {
        ret = egl_init(ctx, &state);
        if (ret < 0) {
            return ret;
        }
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    {
        EGLint _maj, _min;
        eglInitialize(state.display, &_maj, &_min);
    }
    if (!eglMakeCurrent(state.display, EGL_NO_SURFACE, EGL_NO_SURFACE, state.context)) {
        drmtap_debug_log(ctx, "EGL: eglMakeCurrent in compose failed: 0x%x", eglGetError());
        return -EIO;
    }
    if (!state.compose_program) {
        state.compose_program = create_program(vertex_shader_src, compose_fs_src);
        if (!state.compose_program) {
            drmtap_set_error(ctx, "egl: the layer composition shader did not build");
            return -EIO;
        }
    }

    GLuint texs[DRMTAP_MAX_LAYERS] = {0};
    EGLImageKHR imgs[DRMTAP_MAX_LAYERS];
    int uncached[DRMTAP_MAX_LAYERS] = {0};
    uint32_t got = 0;
    egl_image_slot_t *pinned[DRMTAP_MAX_LAYERS];
    uint32_t npinned = 0;
    for (uint32_t i = 0; i < set->count; i++) {
        imgs[i] = EGL_NO_IMAGE_KHR;
        egl_image_slot_t *used = NULL;
        ret = egl_layer_texture(ctx, set, &set->layers[i], &texs[i], &imgs[i], &uncached[i],
                                pinned, npinned, &used);
        if (ret == 0 && used) {
            pinned[npinned++] = used;
        }
        if (ret != 0) {
            drmtap_set_error(ctx, "egl: could not import layer %u (plane %u, fb %u, "
                             "fourcc %s, modifier 0x%llx)", i, set->layers[i].plane_id,
                             set->layers[i].fb_id, drmtap_fourcc_str(set->layers[i].format, (char[11]){0}),
                             (unsigned long long)set->layers[i].modifier);
            goto cleanup;
        }
        got = i + 1;
    }

    ensure_linear_texture(&state, width, height);
    /* Fail now if earlier setup (layer import or linear_texture) left a GL
     * error, so two-pass neither masks it nor gets blamed for it. */
    GLenum pre_err = glGetError();
    if (pre_err != GL_NO_ERROR) {
        drmtap_debug_log(ctx, "EGL: GL error 0x%x before compose draw, failing", pre_err);
        while (glGetError() != GL_NO_ERROR) {}
        ret = -EIO;
        goto cleanup;
    }

    int hdr_on = (ctx->cur_hdr_eotf == DRMTAP_EOTF_PQ ||
                  ctx->cur_hdr_eotf == DRMTAP_EOTF_HLG) ? 1 : 0;
    int two_pass = 0;
    if (hdr_on && !state.hdr_test_single_pass) {
        if (state.hdr_tex_retry_frames > 0) {
            if (width != state.hdr_tex_fail_w || height != state.hdr_tex_fail_h) {
                state.hdr_tex_retry_frames = 0;
            } else {
                state.hdr_tex_retry_frames--;
            }
        }
        if (state.hdr_tex_retry_frames == 0) {
            if (!state.hdr_post_program) {
                state.hdr_post_program = create_program(vertex_shader_src, hdr_post_fs_src);
                if (!state.hdr_post_program) {
                    hdr_two_pass_backoff(ctx, &state, width, height, "post shader", glGetError());
                }
            }
            if (state.hdr_post_program &&
                ensure_hdr_compose_texture(ctx, &state, width, height)) {
                two_pass = 1;
            }
        }
    }

    GLuint prog = state.compose_program;
    if (two_pass) {
        /* Pass 1: blend all layers in pre-CRTC framebuffer encoding into the
         * high-bit-depth target. Keep u_lut on unit 1 (distinct from image on
         * unit 0): GLES forbids active samplerExternalOES and sampler2D
         * uniforms sharing a texture unit even when u_hdr == 0 (Mesa 0x502). */
        compose_target(prog, state.hdr_compose_texture, width, height);
        glUniform1i(glGetUniformLocation(prog, "u_lut"), 1);
        glUniform1i(glGetUniformLocation(prog, "u_has_lut"), 0);
        glUniform1i(glGetUniformLocation(prog, "u_hdr"), 0);
        compose_draw_layers(prog, set, texs, width, height);
        GLenum pass1_err = glGetError();
        if (pass1_err != GL_NO_ERROR) {
            hdr_two_pass_backoff(ctx, &state, width, height, "Pass 1", pass1_err);
            two_pass = 0;
        }
    }

    if (two_pass) {
        /* Pass 2: apply CRTC GAMMA_LUT + PQ EOTF + tone-map once to the blended
         * pre-CRTC image, writing XRGB8888 (BGRA) into state.linear_texture. */
        static const float post_quad[16] = {
            -1.0f, -1.0f, 0.0f, 0.0f,
             1.0f, -1.0f, 1.0f, 0.0f,
            -1.0f,  1.0f, 0.0f, 1.0f,
             1.0f,  1.0f, 1.0f, 1.0f,
        };
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                               state.linear_texture, 0);
        glUseProgram(state.hdr_post_program);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, state.hdr_compose_texture);
        glUniform1i(glGetUniformLocation(state.hdr_post_program, "image"), 0);
        ret = bind_gamma_lut_texture(&state, ctx, state.hdr_post_program, 1);
        if (ret != 0) {
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, 0);
            goto cleanup;
        }
        set_hdr_tonemap_uniforms(state.hdr_post_program, ctx);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), post_quad);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), post_quad + 2);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(0);
        glDisableVertexAttribArray(1);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, 0);
        GLenum pass2_err = glGetError();
        if (pass2_err != GL_NO_ERROR) {
            hdr_two_pass_backoff(ctx, &state, width, height, "Pass 2", pass2_err);
            two_pass = 0;
        } else {
            state.hdr_tex_logged_fallback = 0;
        }
    }

    if (!two_pass) {
        compose_target(prog, state.linear_texture, width, height);
        glUniform1i(glGetUniformLocation(prog, "u_hdr"), hdr_on);
        ret = bind_gamma_lut_texture(&state, ctx, prog, hdr_on);
        if (ret != 0) {
            goto cleanup;
        }
        set_hdr_tonemap_uniforms(prog, ctx);
        compose_draw_layers(prog, set, texs, width, height);
    }
    glFinish();

    uint64_t key = drmtap_layers_key(set);
    int hashing = state.hash.on && !ctx->user_out &&
                  (uint64_t)width * height >= 1920u * 1080u;
    int untouched = (ctx->out_gen == state.hash.gen);
    if (hashing) {
        GLenum render_err = glGetError();
        if (render_err != GL_NO_ERROR) {
            drmtap_debug_log(ctx, "EGL: GL error 0x%x across compose, failing", render_err);
            ret = -EIO;
            goto cleanup;
        }
    }
    size_t rgba_size = (size_t)width * height * 4;
    void *dst = NULL;
    ret = drmtap_ensure_out(ctx, rgba_size, &dst);
    if (ret != 0) {
        if (ret != -ENOSPC) {
            drmtap_set_error(ctx, "cannot allocate %zu bytes for the %ux%u composed "
                             "frame: %s", rgba_size, width, height, strerror(-ret));
        }
        goto cleanup;
    }
    if (hashing && hash_check(ctx, &state.hash, hash_was_valid && untouched,
                              state.linear_texture, width, height,
                              DRMTAP_COMPOSE_FOURCC, key, dst)) {
        state.hash.gen = ctx->out_gen;
        *out_data = dst;
        *out_size = rgba_size;
        ret = 0;
        goto cleanup;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, state.fbo);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, dst);
    GLenum gl_err = glGetError();
    if (gl_err != GL_NO_ERROR) {
        drmtap_debug_log(ctx, "EGL: GL error 0x%x across compose, failing", gl_err);
        ret = -EIO;
        goto cleanup;
    }
    *out_data = dst;
    *out_size = rgba_size;
    ret = 0;
    if (hashing && state.hash.on && state.hash.fresh) {
        hash_commit(ctx, &state.hash, width, height, DRMTAP_COMPOSE_FOURCC, key, dst);
        state.hash.gen = ctx->out_gen;
    }
    drmtap_debug_log(ctx, "egl: composed %u layers into %ux%u", set->count, width, height);

cleanup:
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    for (uint32_t i = 0; i < got; i++) {
        if (uncached[i]) {
            glDeleteTextures(1, &texs[i]);
            pfn_eglDestroyImageKHR(state.display, imgs[i]);
        }
    }
    return ret;
}

int drmtap_gpu_egl_compose(drmtap_ctx *ctx, const drmtap_layer_set *set,
                           void **out_data, size_t *out_size) {
    /* The same process-wide lock as the single-plane convert, for the same reason. */
    pthread_mutex_lock(&g_convert_lock);
    int ret = egl_compose_impl(ctx, set, out_data, out_size);
    pthread_mutex_unlock(&g_convert_lock);
    return ret;
}

#else /* !HAVE_EGL */

#include "drmtap_internal.h"

int drmtap_gpu_egl_compose(drmtap_ctx *ctx, const drmtap_layer_set *set,
                           void **out_data, size_t *out_size) {
    (void)set; (void)out_data; (void)out_size;
    drmtap_set_error(ctx, "EGL backend not available (built without EGL)");
    return -ENOTSUP;
}

int drmtap_gpu_egl_available(drmtap_ctx *ctx) {
    (void)ctx;
    return 0;
}

int drmtap_gpu_egl_convert(drmtap_ctx *ctx,
                            int dma_buf_fd,
                            uint32_t width, uint32_t height,
                            uint32_t stride, uint32_t fourcc,
                            uint64_t modifier, uint32_t fb_id,
                            void **out_data, size_t *out_size) {
    (void)ctx; (void)dma_buf_fd; (void)width; (void)height;
    (void)stride; (void)fourcc; (void)modifier; (void)fb_id;
    (void)out_data; (void)out_size;
    drmtap_set_error(ctx, "EGL backend not available (built without EGL)");
    return -ENOTSUP;
}

void drmtap_gpu_egl_thread_cleanup(void) {
    /* No EGL backend compiled in — nothing to release. */
}
int drmtap_gpu_egl_skip_active(void) {
    return 0;
}
int drmtap_gpu_egl_hdr_target_probed(void) {
    return -1;
}
void drmtap_gpu_egl_test_single_pass(int on) {
    (void)on;
}

#endif /* HAVE_EGL */
