/*
 * Vexx: OpenGL ES 3.0 render back end for the NV2A pushbuffer executor.
 *
 * The Linux counterpart of nv2a_d3d11_backend.c, written for the R36S
 * (RK3326, Mali-G31, 640x480, KMSDRM) and usable on any Linux desktop with
 * GLES 3.0 (Mesa provides it everywhere). Same contract
 * (xboxrecomp/src/kernel/nv2a_backend.h): the executor walks the
 * pushbuffer, runs vertex programs and clips, and calls clear / draw / flip
 * here with triangles in surface pixels.
 *
 * Design, and where it differs from the D3D11 back end:
 *   - Each guest colour surface is a framebuffer object with an RGBA8
 *     colour texture, stored in guest row order (row 0 = the top of the
 *     surface). Triangles are drawn with y pointing down in NDC, so reading
 *     a target back or seeding it from guest memory needs no row flip, and
 *     sampling a target as a texture needs none either. Only the final
 *     present flips.
 *   - Depth is the title's raw window z (Z24) normalised by 2^24-1, as on
 *     D3D11. GL's clip space z is -1..1, so z goes out as 2z-1.
 *   - NV2A blend factors, blend equations, compare functions and stencil
 *     operations are OpenGL enums already; they are passed through.
 *   - Textures are decoded on the CPU into 0xAARRGGBB words (B,G,R,A bytes)
 *     and uploaded as RGBA; the shader swaps red and blue. Mali has no
 *     S3TC, so DXT is decoded on the CPU too, once per change.
 *   - No settings overlay: vexx_settings.ini beside the executable holds
 *     resolution scale, a speed/quality preset, filtering, vsync, frame
 *     cap, fullscreen, aspect and the pad layout.
 *   - Holding Select+Start (Back+Start) for a second quits cleanly: the
 *     save files are flushed to the SD card before the process ends.
 *   - The window and the GL context live on the NV2A poll thread, which
 *     is where every callback arrives; events are pumped there and handed
 *     to the toolkit's SDL input (keyboard table and game controllers).
 *
 * Off with VEXX_GPU=cpu (the toolkit's CPU rasteriser comes back).
 */
#if !defined(_WIN32)

#define _GNU_SOURCE
#include <SDL.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <limits.h>
#include <signal.h>

#include "../../xboxrecomp/src/kernel/nv2a_backend.h"
#include "../../xboxrecomp/src/d3d/d3d8_swizzle.h"

extern ptrdiff_t xbox_GetMemoryOffset(void);

/* The toolkit's SDL input (src/input): keyboard table and controllers. */
extern void xbox_InputSdlEvent(const SDL_Event *ev);
extern void xbox_InputSetMainPump(int on);
extern void xbox_InputKeysClear(void);

#define Z24_MAX 16777215.0f

/* ---- settings (vexx_settings.ini) -------------------------------------- */

enum { FILT_POINT, FILT_BILINEAR };
enum { ASPECT_4_3, ASPECT_STRETCH, ASPECT_16_9 };
/* speed: draw at half resolution (320x240 on the R36S) and upscale, which
 *        cuts the Mali-G31's pixel work to a quarter;
 * balanced: draw at resolution_scale (1 = native);
 * quality: draw at least at 2x and filter down. */
enum { QUAL_SPEED, QUAL_BALANCED, QUAL_QUALITY };

typedef struct {
    int res_scale;      /* 1..4 */
    int quality;        /* QUAL_* */
    int filter;         /* FILT_* */
    int vsync;          /* 0/1 */
    int fps_cap;        /* 0 = uncapped */
    int fullscreen;     /* 0/1 */
    int window_scale;   /* 1..4, windowed only */
    int aspect;         /* ASPECT_* */
} Settings;

/* Handheld defaults: native 640x480, fullscreen. A desktop can raise the
 * scale in the ini. */
static Settings s_set = { 1, QUAL_BALANCED, FILT_BILINEAR, 1, 0, 1, 2, ASPECT_4_3 };
static char     s_ini[PATH_MAX + 32];
static char     s_pad_remap[256];        /* [controls] remap, "a=b, b=a" */
static char     s_pad_invert[64];        /* [controls] invert, "right_y" */

static const char *quality_name(int q)
{
    return q == QUAL_SPEED ? "speed" : q == QUAL_QUALITY ? "quality" : "balanced";
}

static int quality_from_name(const char *v)
{
    return !strcasecmp(v, "speed") ? QUAL_SPEED : !strcasecmp(v, "quality") ? QUAL_QUALITY : QUAL_BALANCED;
}

static const char *aspect_name(int a)
{
    return a == ASPECT_STRETCH ? "stretch" : a == ASPECT_16_9 ? "16:9" : "4:3";
}

static int aspect_from_name(const char *v)
{
    return !strcmp(v, "stretch") ? ASPECT_STRETCH : !strcmp(v, "16:9") ? ASPECT_16_9 : ASPECT_4_3;
}

/* Render scale in halves: 1 = half size, 2 = native, 4 = 2x. */
static uint32_t scale_halves(void)
{
    switch (s_set.quality) {
    case QUAL_SPEED:   return 1;
    case QUAL_QUALITY: return (uint32_t)(s_set.res_scale < 2 ? 2 : s_set.res_scale) * 2;
    default:           return (uint32_t)s_set.res_scale * 2;
    }
}
static int      s_smoke_bright  = 55;
static int      s_smoke_opacity = 35;

#include "nv2a_texel.h"

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void settings_path(void)
{
    const char *dir = getenv("VEXX_CONFIG_DIR");
    char exe[PATH_MAX - 32], *slash;
    ssize_t n;

    if (s_ini[0]) return;
    if (dir && *dir) {
        snprintf(s_ini, sizeof s_ini, "%s/vexx_settings.ini", dir);
        return;
    }
    n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = '\0';
        slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            snprintf(s_ini, sizeof s_ini, "%s/vexx_settings.ini", exe);
            return;
        }
    }
    snprintf(s_ini, sizeof s_ini, "vexx_settings.ini");
}

/* A minimal reader for the same ini layout the Windows build writes. */
static void settings_load(void)
{
    char line[256], sect[32] = "";
    FILE *f;

    settings_path();
    f = fopen(s_ini, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *p = line, *eq, *k, *v, *end;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == ';' || *p == '#' || *p == '\n' || !*p) continue;
        if (*p == '[') {
            end = strchr(p, ']');
            if (end) { *end = '\0'; snprintf(sect, sizeof sect, "%s", p + 1); }
            continue;
        }
        eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        k = p; v = eq + 1;
        for (end = k + strlen(k); end > k && (end[-1] == ' ' || end[-1] == '\t'); ) *--end = '\0';
        while (*v == ' ' || *v == '\t') v++;
        for (end = v + strlen(v); end > v && (end[-1] == '\n' || end[-1] == '\r'
                                            || end[-1] == ' '); ) *--end = '\0';
        if (!strcmp(sect, "graphics")) {
            if (!strcmp(k, "resolution_scale")) s_set.res_scale = clampi(atoi(v), 1, 4);
            else if (!strcmp(k, "quality")) s_set.quality = quality_from_name(v);
            else if (!strcmp(k, "texture_filter")) s_set.filter = !strcmp(v, "point") ? FILT_POINT : FILT_BILINEAR;
            else if (!strcmp(k, "vsync")) s_set.vsync = atoi(v) ? 1 : 0;
            else if (!strcmp(k, "fps_cap")) s_set.fps_cap = clampi(atoi(v), 0, 1000);
        } else if (!strcmp(sect, "display")) {
            if (!strcmp(k, "fullscreen")) s_set.fullscreen = atoi(v) ? 1 : 0;
            else if (!strcmp(k, "window_scale")) s_set.window_scale = clampi(atoi(v), 1, 4);
            else if (!strcmp(k, "aspect")) s_set.aspect = aspect_from_name(v);
        } else if (!strcmp(sect, "effects")) {
            if (!strcmp(k, "smoke_brightness")) s_smoke_bright = clampi(atoi(v), 0, 100);
            else if (!strcmp(k, "smoke_opacity")) s_smoke_opacity = clampi(atoi(v), 0, 100);
        } else if (!strcmp(sect, "controls")) {
            if (!strcmp(k, "remap")) snprintf(s_pad_remap, sizeof s_pad_remap, "%s", v);
            else if (!strcmp(k, "invert")) snprintf(s_pad_invert, sizeof s_pad_invert, "%s", v);
        }
    }
    fclose(f);
}

/* Hand the settings that live outside this file to the toolkit, through the
 * environment it reads. Anything already set (Vexx.sh, a shell) wins. */
static void settings_apply_env(void)
{
    const char *q = getenv("VEXX_QUALITY");
    if (q && *q) s_set.quality = quality_from_name(q);
    if (s_pad_remap[0])  setenv("RECOMP_PAD_REMAP", s_pad_remap, 0);
    if (s_pad_invert[0]) setenv("RECOMP_PAD_INVERT", s_pad_invert, 0);
    /* A 4:3 picture should not be drawn for a 16:9 screen: tell the game
     * the TV is widescreen only when it will be shown that way. */
    setenv("RECOMP_VIDEO_WIDESCREEN", s_set.aspect == ASPECT_4_3 ? "0" : "1", 0);
}

static void settings_save(void)
{
    FILE *f;
    settings_path();
    f = fopen(s_ini, "w");
    if (!f) return;
    fprintf(f, "[graphics]\n");
    fprintf(f, "; quality: speed (half resolution, fastest), balanced, quality (2x)\n");
    fprintf(f, "quality=%s\n", quality_name(s_set.quality));
    fprintf(f, "resolution_scale=%d\n", s_set.res_scale);
    fprintf(f, "texture_filter=%s\n", s_set.filter == FILT_POINT ? "point" : "bilinear");
    fprintf(f, "vsync=%d\n", s_set.vsync);
    fprintf(f, "fps_cap=%d\n", s_set.fps_cap);
    fprintf(f, "[display]\n");
    fprintf(f, "fullscreen=%d\n", s_set.fullscreen);
    fprintf(f, "window_scale=%d\n", s_set.window_scale);
    fprintf(f, "; aspect: 4:3, 16:9 (the game is told the screen is widescreen), stretch\n");
    fprintf(f, "aspect=%s\n", aspect_name(s_set.aspect));
    fprintf(f, "[effects]\n");
    fprintf(f, "smoke_brightness=%d\n", s_smoke_bright);
    fprintf(f, "smoke_opacity=%d\n", s_smoke_opacity);
    fprintf(f, "[controls]\n");
    fprintf(f, "; remap: target=source pairs, e.g. a=b, b=a. Names: a b x y black white\n");
    fprintf(f, ";   left_trigger right_trigger start back dpad_up dpad_down dpad_left\n");
    fprintf(f, ";   dpad_right left_thumb right_thumb\n");
    fprintf(f, "remap=%s\n", s_pad_remap);
    fprintf(f, "; invert: any of left_x left_y right_x right_y\n");
    fprintf(f, "invert=%s\n", s_pad_invert);
    fclose(f);
}

/* ---- clocks and stats -------------------------------------------------- */

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static struct {
    uint64_t draws, tris, clears, flips, uploads, decodes, readbacks, rt_direct, evictions;
    double   decode_ms, readback_ms;
    double   last_report;
} s_st;

static uint64_t s_frame = 1;

/* Resident memory in MB, for the 1 GB handheld. */
static long rss_mb(void)
{
    long pages = 0, rss = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return -1;
    if (fscanf(f, "%ld %ld", &pages, &rss) != 2) rss = -1;
    fclose(f);
    return rss < 0 ? -1 : rss * (sysconf(_SC_PAGESIZE) / 1024) / 1024;
}

/* ---- window and context ------------------------------------------------ */

static SDL_Window   *s_win;
static SDL_GLContext s_gl;
static int           s_failed, s_ready, s_cull;
static int           s_is_fullscreen;

static GLuint s_prog, s_blit_prog, s_vbo, s_vao, s_blit_vao;
static GLint  u_alpha_test, u_alpha_func, u_alpha_ref, u_textured, u_bgra, u_tex;
static GLint  u_blit_tex, u_blit_flip;
static GLuint s_samp_lin, s_samp_pt;
static GLuint s_vb_cap, s_vb_pos;   /* vertices */

typedef struct {
    float    pos[4];
    uint32_t color;       /* 0xAARRGGBB: bytes B,G,R,A */
    float    uv[2];
} GpuVertex;

static const char k_vs[] =
    "#version 300 es\n"
    "layout(location=0) in vec4 a_pos;\n"
    "layout(location=1) in vec4 a_col;\n"
    "layout(location=2) in vec2 a_uv;\n"
    "out vec4 v_col;\n"
    "out vec2 v_uv;\n"
    "void main() { gl_Position = a_pos; v_col = a_col.bgra; v_uv = a_uv; }\n";

static const char k_fs[] =
    "#version 300 es\n"
    "precision mediump float;\n"
    "uniform sampler2D u_tex;\n"
    "uniform int u_alpha_test, u_alpha_func, u_textured, u_bgra;\n"
    "uniform float u_alpha_ref;\n"
    "in vec4 v_col;\n"
    "in vec2 v_uv;\n"
    "out vec4 o_col;\n"
    "void main() {\n"
    "    vec4 c = v_col;\n"
    "    if (u_textured != 0) {\n"
    "        vec4 t = texture(u_tex, v_uv);\n"
    "        c *= (u_bgra != 0) ? t.bgra : t;\n"
    "    }\n"
    "    if (u_alpha_test != 0) {\n"
    "        float a = c.a, r = u_alpha_ref; bool ok = true;\n"
    "        if (u_alpha_func == 0x200) ok = false;\n"
    "        else if (u_alpha_func == 0x201) ok = a <  r;\n"
    "        else if (u_alpha_func == 0x202) ok = abs(a - r) < (0.5 / 255.0);\n"
    "        else if (u_alpha_func == 0x203) ok = a <= r;\n"
    "        else if (u_alpha_func == 0x204) ok = a >  r;\n"
    "        else if (u_alpha_func == 0x205) ok = abs(a - r) >= (0.5 / 255.0);\n"
    "        else if (u_alpha_func == 0x206) ok = a >= r;\n"
    "        if (!ok) discard;\n"
    "    }\n"
    "    o_col = c;\n"
    "}\n";

/* Full-screen triangle from gl_VertexID. u_flip turns guest row order
 * (row 0 at the top) into the default framebuffer's bottom-up order. */
static const char k_blit_vs[] =
    "#version 300 es\n"
    "uniform int u_flip;\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "    vec2 uv = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "    v_uv = (u_flip != 0) ? vec2(uv.x, 1.0 - uv.y) : uv;\n"
    "    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char k_blit_fs[] =
    "#version 300 es\n"
    "precision mediump float;\n"
    "uniform sampler2D u_tex;\n"
    "in vec2 v_uv;\n"
    "out vec4 o_col;\n"
    "void main() { o_col = texture(u_tex, v_uv); }\n";

static GLuint compile_shader(GLenum type, const char *src)
{
    GLuint sh = glCreateShader(type);
    GLint ok = 0;
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(sh, sizeof log, NULL, log);
        fprintf(stderr, "[GLES] shader failed: %s\n", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static GLuint link_program(const char *vs, const char *fs)
{
    GLuint v = compile_shader(GL_VERTEX_SHADER, vs), f = compile_shader(GL_FRAGMENT_SHADER, fs), p;
    GLint ok = 0;
    if (!v || !f) return 0;
    p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetProgramInfoLog(p, sizeof log, NULL, log);
        fprintf(stderr, "[GLES] link failed: %s\n", log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

static void win_size_for_scale(int *w, int *h)
{
    SDL_DisplayMode dm;
    int ws = s_set.window_scale;
    *w = 640 * ws; *h = 480 * ws;
    if (SDL_GetDesktopDisplayMode(0, &dm) == 0)
        while ((*w > dm.w - 40 || *h > dm.h - 80) && ws > 1) { ws--; *w = 640 * ws; *h = 480 * ws; }
}

static int device_setup(void)
{
    int w, h;
    Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE;
    const char *e;

    s_cull = (e = getenv("VEXX_GPU_CULL")) && e[0] == '1';
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_WasInit(SDL_INIT_VIDEO) && SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "[GLES] SDL video unavailable: %s\n", SDL_GetError());
        return 0;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);      /* depth lives in the FBOs */
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);

    win_size_for_scale(&w, &h);
    if (s_set.fullscreen) flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    s_win = SDL_CreateWindow("Vexx", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                             w, h, flags);
    if (!s_win) {
        fprintf(stderr, "[GLES] window failed: %s\n", SDL_GetError());
        return 0;
    }
    s_is_fullscreen = s_set.fullscreen;
    s_gl = SDL_GL_CreateContext(s_win);
    if (!s_gl) {
        fprintf(stderr, "[GLES] GLES 3.0 context failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(s_win);
        s_win = NULL;
        return 0;
    }
    SDL_GL_MakeCurrent(s_win, s_gl);
    if (SDL_GL_SetSwapInterval(s_set.vsync ? 1 : 0) != 0 && s_set.vsync)
        fprintf(stderr, "[GLES] vsync not available: %s\n", SDL_GetError());
    SDL_ShowCursor(s_is_fullscreen ? SDL_DISABLE : SDL_ENABLE);
    fprintf(stderr, "[GLES] %s | %s | %s\n", (const char *)glGetString(GL_VENDOR),
            (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));

    {
        SDL_DisplayMode dm;
        int dw = 0, dh = 0, i, n;
        if (SDL_GetCurrentDisplayMode(0, &dm) == 0)
            fprintf(stderr, "[GLES] display %dx%d @ %d Hz, video driver %s\n",
                    dm.w, dm.h, dm.refresh_rate, SDL_GetCurrentVideoDriver());
        SDL_GL_GetDrawableSize(s_win, &dw, &dh);
        fprintf(stderr, "[GLES] drawable %dx%d\n", dw, dh);
        /* The pad has to be an SDL game controller to reach the game. */
        if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) == 0) {
            n = SDL_NumJoysticks();
            fprintf(stderr, "[INPUT] %d joystick(s)\n", n);
            for (i = 0; i < n; i++)
                fprintf(stderr, "[INPUT]   %d: \"%s\" %s\n", i,
                        SDL_JoystickNameForIndex(i) ? SDL_JoystickNameForIndex(i) : "?",
                        SDL_IsGameController(i) ? "(game controller: used)"
                                                : "(no controller mapping: ignored)");
            SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
        }
    }

    s_prog = link_program(k_vs, k_fs);
    s_blit_prog = link_program(k_blit_vs, k_blit_fs);
    if (!s_prog || !s_blit_prog) return 0;
    u_alpha_test = glGetUniformLocation(s_prog, "u_alpha_test");
    u_alpha_func = glGetUniformLocation(s_prog, "u_alpha_func");
    u_alpha_ref  = glGetUniformLocation(s_prog, "u_alpha_ref");
    u_textured   = glGetUniformLocation(s_prog, "u_textured");
    u_bgra       = glGetUniformLocation(s_prog, "u_bgra");
    u_tex        = glGetUniformLocation(s_prog, "u_tex");
    u_blit_tex   = glGetUniformLocation(s_blit_prog, "u_tex");
    u_blit_flip  = glGetUniformLocation(s_blit_prog, "u_flip");
    glUseProgram(s_prog);
    glUniform1i(u_tex, 0);
    glUseProgram(s_blit_prog);
    glUniform1i(u_blit_tex, 0);

    glGenVertexArrays(1, &s_vao);
    glGenVertexArrays(1, &s_blit_vao);
    glGenBuffers(1, &s_vbo);
    glBindVertexArray(s_vao);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    s_vb_cap = 65536;
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)s_vb_cap * sizeof(GpuVertex), NULL, GL_STREAM_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GpuVertex), (void *)16);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)20);

    glGenSamplers(1, &s_samp_lin);
    glSamplerParameteri(s_samp_lin, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glSamplerParameteri(s_samp_lin, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glSamplerParameteri(s_samp_lin, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(s_samp_lin, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenSamplers(1, &s_samp_pt);
    glSamplerParameteri(s_samp_pt, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glSamplerParameteri(s_samp_pt, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glSamplerParameteri(s_samp_pt, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(s_samp_pt, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glDisable(GL_CULL_FACE);              /* culled per triangle on the CPU */
    glDisable(GL_DITHER);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);

    /* The poll thread now owns SDL's event queue: the controllers are
     * updated by this pump, so the input side must not pump them too. */
    xbox_InputSetMainPump(1);
    s_st.last_report = now_ms();
    s_ready = 1;
    fprintf(stderr, "[GLES] ready (quality %s, %s%ux scale, %s, aspect %s, vsync %s, cap %d, settings: %s)\n",
            quality_name(s_set.quality), scale_halves() == 1 ? "0." : "",
            scale_halves() == 1 ? 5u : scale_halves() / 2,
            s_is_fullscreen ? "fullscreen" : "windowed", aspect_name(s_set.aspect),
            s_set.vsync ? "on" : "off", s_set.fps_cap, s_ini);
    return 1;
}

static int device_init(void)
{
    if (s_ready) return 1;
    if (s_failed) return 0;
    if (!device_setup()) {
        s_failed = 1;
        if (s_gl) { SDL_GL_DeleteContext(s_gl); s_gl = NULL; }
        if (s_win) { SDL_DestroyWindow(s_win); s_win = NULL; }
        nv2a_backend_register(NULL);
        fprintf(stderr, "[GLES] setup failed: falling back to the CPU rasteriser\n");
        return 0;
    }
    return 1;
}

/* ---- render targets ----------------------------------------------------- */

typedef struct {
    uint32_t va, w, h, pitch, bpp;
    uint32_t rw, rh, scale;       /* scale in halves: 2 = guest size */
    GLuint   tex, fbo;            /* rw x rh, guest row order */
    GLuint   rtex, rfbo;          /* w x h resolve when scale != 2 */
    GLuint   attached_depth;      /* renderbuffer currently on fbo */
    int      dirty;
    uint64_t last_used, drawn_frame;
} Target;

typedef struct {
    uint32_t va, w, h;
    GLuint   rb;
    uint64_t last_used;
} Depth;

#define MAX_TARGETS 12
#define MAX_DEPTHS  8
static Target   s_tg[MAX_TARGETS];
static Depth    s_dp[MAX_DEPTHS];
static uint64_t s_use_clock;
static uint8_t *s_rb_buf;
static size_t   s_rb_cap;

static void target_release(Target *t)
{
    if (t->fbo) glDeleteFramebuffers(1, &t->fbo);
    if (t->rfbo) glDeleteFramebuffers(1, &t->rfbo);
    if (t->tex) glDeleteTextures(1, &t->tex);
    if (t->rtex) glDeleteTextures(1, &t->rtex);
    memset(t, 0, sizeof *t);
}

static void *rb_buffer(size_t n)
{
    if (n > s_rb_cap) {
        free(s_rb_buf);
        s_rb_buf = (uint8_t *)malloc(n);
        s_rb_cap = s_rb_buf ? n : 0;
    }
    return s_rb_buf;
}

/* Copy a target back into guest memory (A8R8G8B8 or R5G6B5), at guest size. */
static void readback(Target *t)
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    uint32_t x, y;
    double t0 = now_ms();
    uint32_t *px = (uint32_t *)rb_buffer((size_t)t->w * t->h * 4);

    if (!px) return;
    if (t->rfbo) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, t->fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, t->rfbo);
        glBlitFramebuffer(0, 0, t->rw, t->rh, 0, 0, t->w, t->h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, t->rfbo);
    } else {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, t->fbo);
    }
    glReadPixels(0, 0, t->w, t->h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    for (y = 0; y < t->h; y++) {
        const uint32_t *src = px + (size_t)y * t->w;     /* bytes R,G,B,A */
        uint8_t *dst = mem + (uintptr_t)t->va + (size_t)y * t->pitch;
        if (t->bpp == 4) {
            uint32_t *d = (uint32_t *)dst;
            for (x = 0; x < t->w; x++) {
                uint32_t p = src[x];                      /* 0xAABBGGRR */
                d[x] = (p & 0xFF00FF00u) | ((p & 0xFF) << 16) | ((p >> 16) & 0xFF);
            }
        } else {
            for (x = 0; x < t->w; x++) {
                uint32_t p = src[x], r = p & 0xFF, g = (p >> 8) & 0xFF, b = (p >> 16) & 0xFF;
                ((uint16_t *)dst)[x] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
            }
        }
    }
    t->dirty = 0;
    s_st.readbacks++;
    s_st.readback_ms += now_ms() - t0;
}

/* Seed a new target with what guest memory holds. */
static void target_seed(Target *t)
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    uint32_t *px = (uint32_t *)rb_buffer((size_t)t->w * t->h * 4), x, y;
    GLuint tmp = 0, rfbo = 0;

    if (!px) return;
    for (y = 0; y < t->h; y++) {
        const uint8_t *src = mem + (uintptr_t)t->va + (size_t)y * t->pitch;
        uint32_t *dst = px + (size_t)y * t->w;
        for (x = 0; x < t->w; x++) {
            uint32_t p;
            if (t->bpp == 4) {
                p = ((const uint32_t *)src)[x];
            } else {
                uint16_t q = ((const uint16_t *)src)[x];
                uint32_t r = (q >> 11) & 31, g = (q >> 5) & 63, b = q & 31;
                p = 0xFF000000u | ((r * 255 / 31) << 16) | ((g * 255 / 63) << 8) | (b * 255 / 31);
            }
            dst[x] = (p & 0xFF00FF00u) | ((p & 0xFF) << 16) | ((p >> 16) & 0xFF);   /* -> R,G,B,A bytes */
        }
    }
    if (t->scale == 2) {
        glBindTexture(GL_TEXTURE_2D, t->tex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, t->w, t->h, GL_RGBA, GL_UNSIGNED_BYTE, px);
        return;
    }
    /* Scaled: upload at guest size, then stretch into the target. */
    glGenTextures(1, &tmp);
    glBindTexture(GL_TEXTURE_2D, tmp);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, t->w, t->h);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, t->w, t->h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glGenFramebuffers(1, &rfbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, rfbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tmp, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, t->fbo);
    glBlitFramebuffer(0, 0, t->w, t->h, 0, 0, t->rw, t->rh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &rfbo);
    glDeleteTextures(1, &tmp);
}

static GLuint make_color_tex(uint32_t w, uint32_t h)
{
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return tex;
}

static GLuint make_fbo(GLuint tex)
{
    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        glDeleteFramebuffers(1, &fbo);
        fbo = 0;
    }
    return fbo;
}

static Target *target_for(const Nv2aSurface *s)
{
    uint32_t w, h = s->height, bpp = s->bytes_per_pixel, sc = scale_halves();
    Target *t, *victim = NULL;
    int i;

    if (!bpp || !s->pitch || !h) return NULL;
    w = s->pitch / bpp;
    if (w > 4096) w = 4096;
    if (h > 4096) h = 4096;
    while (sc > 2 && (w * sc / 2 > 4096 || h * sc / 2 > 4096)) sc -= 2;
    for (i = 0; i < MAX_TARGETS; i++) {
        t = &s_tg[i];
        if (t->tex && t->va == s->color_va && t->w == w && t->h == h && t->bpp == bpp
            && t->scale == sc) {
            t->pitch = s->pitch;
            t->last_used = ++s_use_clock;
            return t;
        }
    }
    for (i = 0; i < MAX_TARGETS; i++) {
        t = &s_tg[i];
        if (!t->tex) { victim = t; break; }
        if (!victim || t->last_used < victim->last_used) victim = t;
    }
    if (victim->tex) {
        if (victim->dirty) readback(victim);
        target_release(victim);
    }
    victim->va = s->color_va; victim->w = w; victim->h = h;
    victim->pitch = s->pitch; victim->bpp = bpp;
    victim->scale = sc;
    victim->rw = (w * sc + 1) / 2; victim->rh = (h * sc + 1) / 2;
    victim->tex = make_color_tex(victim->rw, victim->rh);
    victim->fbo = make_fbo(victim->tex);
    if (!victim->fbo) { target_release(victim); return NULL; }
    if (sc != 2) {
        victim->rtex = make_color_tex(w, h);
        victim->rfbo = make_fbo(victim->rtex);
        if (!victim->rfbo) { target_release(victim); return NULL; }
    }
    victim->last_used = ++s_use_clock;
    victim->dirty = 0;
    target_seed(victim);
    return victim;
}

static GLuint depth_for(uint32_t zeta_va, uint32_t w, uint32_t h)
{
    Depth *d, *victim = NULL;
    int i;

    if (!zeta_va) return 0;
    for (i = 0; i < MAX_DEPTHS; i++) {
        d = &s_dp[i];
        if (d->rb && d->va == zeta_va && d->w == w && d->h == h) {
            d->last_used = ++s_use_clock;
            return d->rb;
        }
    }
    for (i = 0; i < MAX_DEPTHS; i++) {
        d = &s_dp[i];
        if (!d->rb) { victim = d; break; }
        if (!victim || d->last_used < victim->last_used) victim = d;
    }
    if (victim->rb) {
        for (i = 0; i < MAX_TARGETS; i++)       /* forget it wherever it is attached */
            if (s_tg[i].attached_depth == victim->rb) s_tg[i].attached_depth = 0;
        glDeleteRenderbuffers(1, &victim->rb);
        memset(victim, 0, sizeof *victim);
    }
    glGenRenderbuffers(1, &victim->rb);
    glBindRenderbuffer(GL_RENDERBUFFER, victim->rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    victim->va = zeta_va; victim->w = w; victim->h = h;
    victim->last_used = ++s_use_clock;
    return victim->rb;
}

/* ---- textures ---------------------------------------------------------- */

typedef struct {
    uint32_t offset, w, h, pitch, color;
    uint64_t hash;
    uint64_t checked_frame, last_used;
    GLuint   tex;
} TexEntry;

#define MAX_TEXTURES 512
static TexEntry  s_tx[MAX_TEXTURES];
/* The R36S's GPU shares the 1 GB of system RAM, so cached textures are
 * held to a byte budget as well as a count (VEXX_TEX_BUDGET_MB, default
 * 96 MB); the least recently used go first. */
static size_t    s_tex_bytes, s_tex_budget;
static uint32_t *s_decode;
static size_t    s_decode_cap;

/* Bytes the raw texture occupies when this path can hash it, else 0. */
static size_t tex_raw_bytes(const Nv2aTexture *t, int *palettised)
{
    uint32_t bb = d3d8_format_dxt_block_bytes(t->color), lf, bits;
    *palettised = 0;
    if (bb)
        return (size_t)((t->width + 3) / 4) * ((t->height + 3) / 4) * bb;
    if (t->color == 0x0B) {
        if (!t->palette) return 0;
        *palettised = 1;
        return (size_t)t->width * t->height;
    }
    if (d3d8_format_is_swizzled(t->color)) {
        lf = lin_twin(t->color);
        bits = lin_bits(lf);
        if (!bits || lf == t->color) return 0;
        return (size_t)t->width * t->height * bits / 8;
    }
    bits = lin_bits(t->color);
    if (!bits || !t->pitch) return 0;
    return (size_t)t->pitch * t->height;
}

/* Decode into s_decode; 1 on success. Same paths as the D3D11 back end,
 * except DXT is always decoded (no BCn on Mali). */
static int tex_decode_fast(const Nv2aTexture *t, const uint8_t *src)
{
    uint32_t x, y, w = t->width, h = t->height;
    uint32_t *out = s_decode;

    if (d3d8_format_dxt_block_bytes(t->color)) {
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++)
                if (!d3d8_dxt_decode_texel(src, t->color, x, y, w, &out[(size_t)y * w + x]))
                    return 0;
        return 1;
    }
    if (t->color == 0x0B) {
        const uint32_t *pal = (const uint32_t *)((const uint8_t *)xbox_GetMemoryOffset()
                                                 + (uintptr_t)t->palette);
        uint32_t mx, my, oy = 0;
        xbox_swizzle_masks(w, h, &mx, &my);
        for (y = 0; y < h; y++) {
            uint32_t ox = 0;
            for (x = 0; x < w; x++) {
                out[(size_t)y * w + x] = pal[src[ox | oy]];
                ox = (ox - mx) & mx;
            }
            oy = (oy - my) & my;
        }
        return 1;
    }
    if (d3d8_format_is_swizzled(t->color)) {
        uint32_t lf = lin_twin(t->color), mx, my, oy = 0;
        xbox_swizzle_masks(w, h, &mx, &my);
        for (y = 0; y < h; y++) {
            uint32_t ox = 0;
            for (x = 0; x < w; x++) {
                out[(size_t)y * w + x] = texel(lf, src, ox | oy);
                ox = (ox - mx) & mx;
            }
            oy = (oy - my) & my;
        }
        return 1;
    }
    for (y = 0; y < h; y++) {
        const uint8_t *row = src + (size_t)y * t->pitch;
        for (x = 0; x < w; x++)
            out[(size_t)y * w + x] = texel(t->color, row, x);
    }
    return 1;
}

/* The title samples a surface it rendered: use the target directly. */
static Target *target_as_texture(const Nv2aTexture *t)
{
    static int enabled = -1;
    uint32_t bb = d3d8_format_dxt_block_bytes(t->color);
    uint32_t bits = d3d8_format_is_swizzled(t->color) ? lin_bits(lin_twin(t->color))
                                                       : lin_bits(t->color);
    int i;
    if (enabled < 0) {
        const char *e = getenv("VEXX_GPU_RT_DIRECT");
        enabled = !(e && e[0] == '0');
    }
    if (!enabled || bb || bits < 16 || t->color == 0x24 || t->color == 0x25
        || lin_twin(t->color) == 0x16 || lin_twin(t->color) == 0x17)
        return NULL;
    for (i = 0; i < MAX_TARGETS; i++) {
        Target *g = &s_tg[i];
        if (g->tex && g->va == t->offset && t->width <= g->w && t->height <= g->h) {
            g->last_used = ++s_use_clock;
            return g;
        }
    }
    return NULL;
}

static GLuint texture_for(const Nv2aTexture *t)
{
    TexEntry *e = NULL, *victim = NULL;
    const uint8_t *src;
    size_t n, raw;
    uint64_t h = 0;
    int i, pal;
    double t0;

    if (!t || !t->width || !t->height || t->width > 4096 || t->height > 4096)
        return 0;

    for (i = 0; i < MAX_TARGETS; i++)
        if (s_tg[i].tex && s_tg[i].dirty && s_tg[i].va == t->offset)
            readback(&s_tg[i]);

    for (i = 0; i < MAX_TEXTURES; i++) {
        TexEntry *c = &s_tx[i];
        if (c->tex && c->offset == t->offset && c->w == t->width && c->h == t->height
            && c->pitch == t->pitch && c->color == t->color) { e = c; break; }
    }
    if (e && e->checked_frame == s_frame) {
        e->last_used = ++s_use_clock;
        return e->tex;
    }

    t0 = now_ms();
    src = (const uint8_t *)xbox_GetMemoryOffset() + (uintptr_t)t->offset;
    n = (size_t)t->width * t->height;
    raw = tex_raw_bytes(t, &pal);
    if (raw) {
        h = hash_bytes(src, raw);
        if (pal)
            h = (h * 1099511628211ull) ^ hash_bytes((const uint8_t *)xbox_GetMemoryOffset()
                                                    + (uintptr_t)t->palette, 256 * 4);
        if (e && e->hash == h) {
            e->checked_frame = s_frame;
            e->last_used = ++s_use_clock;
            s_st.decode_ms += now_ms() - t0;
            return e->tex;
        }
    }
    if (n > s_decode_cap) {
        free(s_decode);
        s_decode = (uint32_t *)malloc(n * sizeof *s_decode);
        s_decode_cap = s_decode ? n : 0;
        if (!s_decode) return 0;
    }
    if (!(raw && tex_decode_fast(t, src)) && !nv2a_backend_decode_texture(t, s_decode)) {
        static uint8_t s_warned[256];
        if (!s_warned[t->color & 0xFF]) {
            s_warned[t->color & 0xFF] = 1;
            fprintf(stderr, "[GLES] texture format 0x%02X (%ux%u) not decoded: drawn untextured\n",
                    t->color, t->width, t->height);
        }
        s_st.decode_ms += now_ms() - t0;
        return 0;
    }
    if (!raw) {
        h = hash64(s_decode, n);
        if (e && e->hash == h) {
            e->checked_frame = s_frame;
            e->last_used = ++s_use_clock;
            s_st.decode_ms += now_ms() - t0;
            return e->tex;
        }
    }
    s_st.decodes++;
    s_st.decode_ms += now_ms() - t0;

    if (!e) {
        size_t need = (size_t)t->width * t->height * 4;
        if (!s_tex_budget) {
            const char *b = getenv("VEXX_TEX_BUDGET_MB");
            long mb = b ? atol(b) : 96;
            s_tex_budget = (size_t)(mb < 16 ? 16 : mb) << 20;
        }
        /* Over budget: drop the least recently used, but never one used
         * this frame (the draw that is about to happen may need it). */
        while (s_tex_bytes + need > s_tex_budget) {
            TexEntry *old = NULL;
            for (i = 0; i < MAX_TEXTURES; i++) {
                TexEntry *c = &s_tx[i];
                if (c->tex && c->checked_frame != s_frame
                    && (!old || c->last_used < old->last_used)) old = c;
            }
            if (!old) break;
            s_tex_bytes -= (size_t)old->w * old->h * 4;
            glDeleteTextures(1, &old->tex);
            memset(old, 0, sizeof *old);
            s_st.evictions++;
        }
        for (i = 0; i < MAX_TEXTURES; i++) {
            TexEntry *c = &s_tx[i];
            if (!c->tex) { victim = c; break; }
            if (!victim || c->last_used < victim->last_used) victim = c;
        }
        if (victim->tex) {
            s_tex_bytes -= (size_t)victim->w * victim->h * 4;
            glDeleteTextures(1, &victim->tex);
            memset(victim, 0, sizeof *victim);
        }
        s_tex_bytes += need;
        glGenTextures(1, &victim->tex);
        glBindTexture(GL_TEXTURE_2D, victim->tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, t->width, t->height);
        victim->offset = t->offset; victim->w = t->width; victim->h = t->height;
        victim->pitch = t->pitch; victim->color = t->color;
        e = victim;
    } else {
        glBindTexture(GL_TEXTURE_2D, e->tex);
    }
    /* 0xAARRGGBB words are bytes B,G,R,A: uploaded as RGBA, swapped back
     * in the shader (u_bgra). */
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, t->width, t->height, GL_RGBA, GL_UNSIGNED_BYTE, s_decode);
    e->hash = h;
    s_st.uploads++;
    e->checked_frame = s_frame;
    e->last_used = ++s_use_clock;
    return e->tex;
}

static void textures_flush(void)
{
    int i;
    for (i = 0; i < MAX_TEXTURES; i++)
        if (s_tx[i].tex) { glDeleteTextures(1, &s_tx[i].tex); memset(&s_tx[i], 0, sizeof s_tx[i]); }
    s_tex_bytes = 0;
}

/* ---- samplers ------------------------------------------------------------ */

static GLuint s_samp[6][6];

static GLenum addr_mode(uint32_t a)
{
    switch (a) {
    case 1:  return GL_REPEAT;
    case 2:  return GL_MIRRORED_REPEAT;
    default: return GL_CLAMP_TO_EDGE;        /* GLES 3.0 has no border colour */
    }
}

static GLuint sampler(uint32_t au, uint32_t av)
{
    GLenum f = s_set.filter == FILT_POINT ? GL_NEAREST : GL_LINEAR;
    if (au > 5) au = 3;
    if (av > 5) av = 3;
    if (s_samp[au][av]) return s_samp[au][av];
    glGenSamplers(1, &s_samp[au][av]);
    glSamplerParameteri(s_samp[au][av], GL_TEXTURE_MIN_FILTER, f);
    glSamplerParameteri(s_samp[au][av], GL_TEXTURE_MAG_FILTER, f);
    glSamplerParameteri(s_samp[au][av], GL_TEXTURE_WRAP_S, addr_mode(au));
    glSamplerParameteri(s_samp[au][av], GL_TEXTURE_WRAP_T, addr_mode(av));
    return s_samp[au][av];
}

/* ---- render state (cached: Mali's driver charges per call) ------------- */

static struct {
    int      valid;
    GLuint   fbo;
    uint32_t vw, vh;
    int      blend;
    uint32_t bsrc, bdst, beq, bcolor, cmask;
    int      depth_test;
    uint32_t depth_func, depth_write;
    int      stencil;
    uint32_t sfunc, sref, smask, swmask, sfail, szfail, szpass;
} s_rs;

static int blend_factor_ok(uint32_t f)
{
    return f == 0 || f == 1 || (f >= 0x300 && f <= 0x308) || (f >= 0x8001 && f <= 0x8004);
}

static GLenum blend_eq(uint32_t eq)
{
    switch (eq) {
    case 0x800A: case 0x800B: case 0x8007: case 0x8008: return (GLenum)eq;
    default: return GL_FUNC_ADD;
    }
}

static GLenum stencil_op(uint32_t op)
{
    switch (op) {
    case 0x0000: case 0x1E01: case 0x1E02: case 0x1E03: case 0x150A: case 0x8507: case 0x8508:
        return (GLenum)op;
    default: return GL_KEEP;
    }
}

static GLenum cmp_func(uint32_t f)
{
    return (f >= 0x200 && f <= 0x207) ? (GLenum)f : GL_ALWAYS;
}

static void apply_state(const Nv2aRenderState *r, int have_depth)
{
    uint32_t cm = r->color_mask;
    int blend = !!r->blend_enable;
    int dt = have_depth && r->depth_test_enable;
    int st = have_depth && r->stencil_enable;

    if (!s_rs.valid || s_rs.cmask != cm) {
        glColorMask((cm & 0x00010000u) != 0, (cm & 0x00000100u) != 0,
                    (cm & 0x00000001u) != 0, (cm & 0x01000000u) != 0);
        s_rs.cmask = cm;
    }
    if (!s_rs.valid || s_rs.blend != blend) {
        if (blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
        s_rs.blend = blend;
    }
    if (blend && (!s_rs.valid || s_rs.bsrc != r->blend_src || s_rs.bdst != r->blend_dst
                  || s_rs.beq != r->blend_eq || s_rs.bcolor != r->blend_color)) {
        GLenum src = blend_factor_ok(r->blend_src) ? (GLenum)r->blend_src : GL_ONE;
        GLenum dst = blend_factor_ok(r->blend_dst) ? (GLenum)r->blend_dst : GL_ONE;
        GLenum eq = blend_eq(r->blend_eq);
        if (eq == GL_MIN || eq == GL_MAX) src = dst = GL_ONE;
        glBlendFunc(src, dst);
        glBlendEquation(eq);
        glBlendColor(((r->blend_color >> 16) & 0xFF) / 255.0f, ((r->blend_color >> 8) & 0xFF) / 255.0f,
                     (r->blend_color & 0xFF) / 255.0f, ((r->blend_color >> 24) & 0xFF) / 255.0f);
        s_rs.bsrc = r->blend_src; s_rs.bdst = r->blend_dst;
        s_rs.beq = r->blend_eq; s_rs.bcolor = r->blend_color;
    }
    if (!s_rs.valid || s_rs.depth_test != dt) {
        if (dt) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
        s_rs.depth_test = dt;
    }
    if (dt && (!s_rs.valid || s_rs.depth_func != r->depth_func)) {
        glDepthFunc(cmp_func(r->depth_func));
        s_rs.depth_func = r->depth_func;
    }
    if (!s_rs.valid || s_rs.depth_write != !!r->depth_write) {
        glDepthMask(r->depth_write ? GL_TRUE : GL_FALSE);
        s_rs.depth_write = !!r->depth_write;
    }
    if (!s_rs.valid || s_rs.stencil != st) {
        if (st) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST);
        s_rs.stencil = st;
    }
    if (st && (!s_rs.valid || s_rs.sfunc != r->stencil_func || s_rs.sref != (r->stencil_ref & 0xFF)
               || s_rs.smask != (r->stencil_func_mask & 0xFF))) {
        glStencilFunc(cmp_func(r->stencil_func), (GLint)(r->stencil_ref & 0xFF),
                      r->stencil_func_mask & 0xFF);
        s_rs.sfunc = r->stencil_func; s_rs.sref = r->stencil_ref & 0xFF;
        s_rs.smask = r->stencil_func_mask & 0xFF;
    }
    if (st && (!s_rs.valid || s_rs.sfail != r->stencil_fail || s_rs.szfail != r->stencil_zfail
               || s_rs.szpass != r->stencil_zpass)) {
        glStencilOp(stencil_op(r->stencil_fail), stencil_op(r->stencil_zfail),
                    stencil_op(r->stencil_zpass));
        s_rs.sfail = r->stencil_fail; s_rs.szfail = r->stencil_zfail; s_rs.szpass = r->stencil_zpass;
    }
    if (!s_rs.valid || s_rs.swmask != (r->stencil_write_mask & 0xFF)) {
        glStencilMask(r->stencil_write_mask & 0xFF);
        s_rs.swmask = r->stencil_write_mask & 0xFF;
    }
    s_rs.valid = 1;
}

/* Bind a target (and its depth) for drawing. */
static Target *bind_target(const Nv2aSurface *s, const Nv2aRenderState *r, int *have_depth)
{
    Target *t = target_for(s);
    GLuint rb;

    if (!t) return NULL;
    rb = depth_for(r ? r->zeta_va : 0, t->rw, t->rh);
    if (!s_rs.valid || s_rs.fbo != t->fbo) {
        glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
        s_rs.fbo = t->fbo;
    }
    if (t->attached_depth != rb) {
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb);
        t->attached_depth = rb;
    }
    if (!s_rs.valid || s_rs.vw != t->rw || s_rs.vh != t->rh) {
        glViewport(0, 0, t->rw, t->rh);
        s_rs.vw = t->rw; s_rs.vh = t->rh;
    }
    if (have_depth) *have_depth = rb != 0;
    return t;
}

/* ---- events, present ----------------------------------------------------- */

static void set_fullscreen(int on)
{
    if (!s_win || on == s_is_fullscreen) return;
    SDL_SetWindowFullscreen(s_win, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    SDL_ShowCursor(on ? SDL_DISABLE : SDL_ENABLE);
    s_is_fullscreen = on;
}

/* Leave without losing a save: the game writes its saves through ordinary
 * file calls, and on a handheld those can still sit in the page cache when
 * the power switch is used. sync() puts them on the SD card first. */
void vexx_quit_clean(const char *why)
{
    fprintf(stderr, "[GLES] %s: saving and exiting\n", why);
    fflush(stdout);
    fflush(stderr);
    sync();
    _exit(0);
}

/* Select+Start (Back+Start on an Xbox layout) held for a second quits. Both
 * are game buttons, so a quick press of either still reaches the game. */
#define QUIT_HOLD_MS 1000.0
static int    s_back_down, s_start_down;
static double s_combo_since;

static void quit_combo_event(const SDL_Event *ev)
{
    int down;
    if (ev->type != SDL_CONTROLLERBUTTONDOWN && ev->type != SDL_CONTROLLERBUTTONUP) return;
    down = ev->type == SDL_CONTROLLERBUTTONDOWN;
    if (ev->cbutton.button == SDL_CONTROLLER_BUTTON_BACK) s_back_down = down;
    else if (ev->cbutton.button == SDL_CONTROLLER_BUTTON_START) s_start_down = down;
    else return;
    s_combo_since = (s_back_down && s_start_down) ? now_ms() : 0.0;
}

static void quit_combo_check(void)
{
    if (s_combo_since > 0.0 && now_ms() - s_combo_since >= QUIT_HOLD_MS)
        vexx_quit_clean("Select+Start held");
}

static void pump(void)
{
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        quit_combo_event(&ev);
        switch (ev.type) {
        case SDL_QUIT:
            vexx_quit_clean("window closed");
        case SDL_WINDOWEVENT:
            if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST)
                xbox_InputKeysClear();
            break;
        case SDL_KEYDOWN:
            if (ev.key.keysym.sym == SDLK_F11
                || (ev.key.keysym.sym == SDLK_RETURN && (ev.key.keysym.mod & KMOD_ALT))) {
                if (!ev.key.repeat) {
                    s_set.fullscreen = !s_is_fullscreen;
                    set_fullscreen(s_set.fullscreen);
                    settings_save();
                }
                break;
            }
            xbox_InputSdlEvent(&ev);
            break;
        default:
            xbox_InputSdlEvent(&ev);
            break;
        }
    }
    quit_combo_check();
}

static void pump_maybe(void)
{
    static double last;
    double now;
    if (!s_win) return;
    now = now_ms();
    if (now - last >= 8.0) { last = now; pump(); }
}

static Target *front_target(void)
{
    Target *best = NULL;
    int i;
    for (i = 0; i < MAX_TARGETS; i++) {
        Target *t = &s_tg[i];
        if (!t->tex || t->drawn_frame != s_frame) continue;
        if (!best || (uint64_t)t->rw * t->rh > (uint64_t)best->rw * best->rh
            || ((uint64_t)t->rw * t->rh == (uint64_t)best->rw * best->rh && t->last_used > best->last_used))
            best = t;
    }
    if (!best)
        for (i = 0; i < MAX_TARGETS; i++) {
            Target *t = &s_tg[i];
            if (t->tex && (!best || t->drawn_frame > best->drawn_frame)) best = t;
        }
    return best;
}

static void frame_cap(void)
{
    static double next;
    double now, period;
    if (s_set.fps_cap <= 0) return;
    period = 1000.0 / s_set.fps_cap;
    now = now_ms();
    if (!next || now - next > period * 4) next = now;
    next += period;
    while ((now = now_ms()) < next) {
        double ms = next - now;
        struct timespec ts;
        if (ms < 0.3) continue;
        ms -= 0.2;
        ts.tv_sec = (time_t)(ms / 1000.0);
        ts.tv_nsec = (long)((ms - ts.tv_sec * 1000.0) * 1e6);
        nanosleep(&ts, NULL);
    }
}

static void present(void)
{
    int dw = 0, dh = 0;
    float x = 0, y = 0, w, h;
    Target *t;

    SDL_GL_GetDrawableSize(s_win, &dw, &dh);
    if (dw <= 0 || dh <= 0) return;
    w = (float)dw; h = (float)dh;
    if (s_set.aspect != ASPECT_STRETCH) {
        float ax = s_set.aspect == ASPECT_16_9 ? 16.0f : 4.0f;
        float ay = s_set.aspect == ASPECT_16_9 ? 9.0f : 3.0f;
        if (w * ay > h * ax) { float nw = h * ax / ay; x = (w - nw) * 0.5f; w = nw; }
        else { float nh = w * ay / ax; y = (h - nh) * 0.5f; h = nh; }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, dw, dh);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    t = front_target();
    if (t) {
        glViewport((GLint)x, (GLint)y, (GLsizei)w, (GLsizei)h);
        glUseProgram(s_blit_prog);
        glUniform1i(u_blit_flip, 1);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, t->tex);
        glBindSampler(0, s_set.filter == FILT_POINT ? s_samp_pt : s_samp_lin);
        glBindVertexArray(s_blit_vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    SDL_GL_SwapWindow(s_win);
    s_rs.valid = 0;               /* the blit changed state behind the cache */
    frame_cap();
}

/* ---- the three callbacks ---------------------------------------------- */

static void be_clear(const Nv2aSurface *s, const Nv2aRenderState *r,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    Target *t;
    int have_depth = 0;
    GLbitfield bits = 0;

    if (!device_init()) return;
    pump_maybe();
    t = bind_target(s, r, &have_depth);
    if (!t) return;
    if (flags & 0xF0) {
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        s_rs.cmask = 0x01010101u;
        glClearColor(((argb >> 16) & 0xFF) / 255.0f, ((argb >> 8) & 0xFF) / 255.0f,
                     (argb & 0xFF) / 255.0f, ((argb >> 24) & 0xFF) / 255.0f);
        bits |= GL_COLOR_BUFFER_BIT;
        t->dirty = 1;
        t->drawn_frame = s_frame;
    }
    if ((flags & 0x3) && have_depth) {
        if (flags & 0x1) {
            glDepthMask(GL_TRUE);
            s_rs.depth_write = 1;
            glClearDepthf((float)(zstencil >> 8) / Z24_MAX);
            bits |= GL_DEPTH_BUFFER_BIT;
        }
        if (flags & 0x2) {
            glStencilMask(0xFF);
            s_rs.swmask = 0xFF;
            glClearStencil((GLint)(zstencil & 0xFF));
            bits |= GL_STENCIL_BUFFER_BIT;
        }
    }
    if (bits) glClear(bits);
    s_st.clears++;
}

static GpuVertex *s_cpu_verts;
static uint32_t   s_cpu_cap;

static int culled(const Nv2aRenderState *r, const Nv2aVertex *v)
{
    float area;
    int ccw, front;
    if (!s_cull || !r->cull_enable) return 0;
    if (r->cull_face == 0x408) return 1;
    area = (v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y);
    ccw = area < 0.0f;
    front = (r->front_face == 0x900) ? !ccw : ccw;
    return r->cull_face == 0x404 ? front : !front;
}

static void be_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *r = b->state;
    GLuint tex = 0;
    int bgra = 1, have_depth = 0;
    Target *t;
    float inv_w, inv_h, inv_tw = 1.0f, inv_th = 1.0f;
    uint32_t i, n = 0;
    void *dst;

    if (!b->count || !device_init()) return;
    pump_maybe();

    if (b->texture) {
        Target *rt = target_as_texture(b->texture);
        if (rt && rt->va == s->color_va)
            rt = NULL;                        /* sampling the surface being drawn */
        if (rt) {
            tex = rt->tex;                    /* RGBA already, guest row order */
            bgra = 0;
            inv_tw = 1.0f / (float)rt->w;
            inv_th = 1.0f / (float)rt->h;
            s_st.rt_direct++;
        } else {
            tex = texture_for(b->texture);
            if (tex) {
                inv_tw = 1.0f / (float)b->texture->width;
                inv_th = 1.0f / (float)b->texture->height;
            }
        }
    }

    t = bind_target(s, r, &have_depth);
    if (!t) return;

    if (b->count > s_cpu_cap) {
        free(s_cpu_verts);
        s_cpu_cap = b->count + 1024;
        s_cpu_verts = (GpuVertex *)malloc(sizeof(GpuVertex) * s_cpu_cap);
        if (!s_cpu_verts) { s_cpu_cap = 0; return; }
    }
    /* y down in NDC: the FBO holds guest row 0 at GL row 0. */
    inv_w = 2.0f / (float)t->w;
    inv_h = 2.0f / (float)t->h;
    for (i = 0; i + 2 < b->count; i += 3) {
        uint32_t k;
        if (culled(r, &b->vertices[i])) continue;
        for (k = 0; k < 3; k++) {
            const Nv2aVertex *v = &b->vertices[i + k];
            GpuVertex *o = &s_cpu_verts[n++];
            float w = (v->rhw > 1e-20f && isfinite(v->rhw)) ? 1.0f / v->rhw : 1.0f;
            float z = v->z / Z24_MAX;
            if (!isfinite(z) || z < 0.0f) z = 0.0f;
            if (z > 1.0f) z = 1.0f;
            o->pos[0] = (v->x * inv_w - 1.0f) * w;
            o->pos[1] = (v->y * inv_h - 1.0f) * w;
            o->pos[2] = (2.0f * z - 1.0f) * w;
            o->pos[3] = w;
            o->color = v->diffuse;
            o->uv[0] = v->u * inv_tw;
            o->uv[1] = v->v * inv_th;
        }
    }
    if (!n) return;

    glBindVertexArray(s_vao);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    if (n > s_vb_cap) {
        s_vb_cap = n + 16384;
        s_vb_pos = 0;
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)s_vb_cap * sizeof(GpuVertex), NULL, GL_STREAM_DRAW);
    }
    /* Append; orphan the buffer only when it is full, so the driver never
     * waits for draws still reading the earlier part. */
    if (s_vb_pos + n > s_vb_cap) {
        s_vb_pos = 0;
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)s_vb_cap * sizeof(GpuVertex), NULL, GL_STREAM_DRAW);
    }
    dst = glMapBufferRange(GL_ARRAY_BUFFER, (GLintptr)s_vb_pos * sizeof(GpuVertex),
                           (GLsizeiptr)n * sizeof(GpuVertex),
                           GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
    if (!dst) return;
    memcpy(dst, s_cpu_verts, sizeof(GpuVertex) * n);
    glUnmapBuffer(GL_ARRAY_BUFFER);

    glUseProgram(s_prog);
    glUniform1i(u_alpha_test, r->alpha_test_enable ? 1 : 0);
    glUniform1i(u_alpha_func, (GLint)r->alpha_func);
    glUniform1f(u_alpha_ref, (float)(r->alpha_ref & 0xFF) / 255.0f);
    glUniform1i(u_textured, tex ? 1 : 0);
    glUniform1i(u_bgra, bgra);
    if (tex) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glBindSampler(0, sampler(b->texture->addr_u, b->texture->addr_v));
    }
    apply_state(r, have_depth);
    glDrawArrays(GL_TRIANGLES, (GLint)s_vb_pos, (GLsizei)n);
    s_vb_pos += n;
    t->dirty = 1;
    t->drawn_frame = s_frame;
    s_st.draws++;
    s_st.tris += n / 3;
}

static void be_flip(void)
{
    double now;

    if (!s_ready) return;
    pump();
    present();
    s_st.flips++;
    s_frame++;

    now = now_ms();
    if (now - s_st.last_report >= 10000.0) {
        double secs = (now - s_st.last_report) / 1000.0;
        fprintf(stderr, "[GLES] %.1f flips/s | draws %llu tris %llu clears %llu | "
                        "tex decodes %llu (%.1f ms) uploads %llu | readbacks %llu (%.1f ms) | rt-direct %llu | "
                        "textures %zu MB (%llu evicted) | rss %ld MB\n",
                s_st.flips / secs, (unsigned long long)s_st.draws,
                (unsigned long long)s_st.tris, (unsigned long long)s_st.clears,
                (unsigned long long)s_st.decodes, s_st.decode_ms,
                (unsigned long long)s_st.uploads,
                (unsigned long long)s_st.readbacks, s_st.readback_ms,
                (unsigned long long)s_st.rt_direct, s_tex_bytes >> 20,
                (unsigned long long)s_st.evictions, rss_mb());
        memset(&s_st, 0, sizeof s_st);
        s_st.last_report = now;
    }
}

static const Nv2aBackend k_backend = { be_clear, be_draw, be_flip };

/* Called from main_posix.c before the game starts. */
void vexx_gpu_backend_install(void)
{
    const char *e = getenv("VEXX_GPU");
    if (e && !strcmp(e, "cpu")) {
        fprintf(stderr, "[GLES] VEXX_GPU=cpu: using the CPU rasteriser\n");
        return;
    }
    settings_load();
    settings_path();
    if (access(s_ini, F_OK) != 0)
        settings_save();                 /* first run: write the defaults */
    settings_apply_env();
    nv2a_backend_register(&k_backend);
    fprintf(stderr, "[GLES] OpenGL ES 3.0 back end registered (VEXX_GPU=cpu to disable)\n");
}

/* For tests: drop every cached texture (filter change) and target. */
void vexx_gpu_backend_reset_caches(void)
{
    int i;
    if (!s_ready) return;
    textures_flush();
    for (i = 0; i < MAX_TARGETS; i++)
        if (s_tg[i].tex) { if (s_tg[i].dirty) readback(&s_tg[i]); target_release(&s_tg[i]); }
    s_rs.valid = 0;
}

#endif /* !_WIN32 */
