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
 *   - Vertex programs run on the GPU: draw_program() turns each into a GLSL
 *     vertex shader (nv2a_glsl.h) and hands it the title's own vertices.
 *     Interpreting them was most of what the drawing thread did on an ARM
 *     core. Batches that cannot go that way arrive in draw(), transformed.
 *   - The register combiners become fragment shaders, one per program.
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
 *   - Textures are decoded on the CPU into 0xAARRGGBB words (B,G,R,A bytes),
 *     uploaded as RGBA with red and blue swapped by the texture's swizzle.
 *     Mali has no S3TC, so DXT is decoded on the CPU too, once per change.
 *   - vexx_settings.ini beside the executable holds resolution scale, a
 *     speed/quality preset, filtering, vsync, frame cap, fullscreen, aspect,
 *     volume and the pad layout; clicking both sticks or F10 opens a menu
 *     for most of it (nv2a_gles_menu.h).
 *   - Holding Select+Start (Back+Start) for a second quits cleanly: the
 *     save files are flushed to the SD card before the process ends.
 *   - The window and the GL context live on the NV2A poll thread, which
 *     is where every callback arrives; events are pumped there and handed
 *     to the toolkit's SDL input (keyboard table and game controllers).
 *
 * Off with VEXX_GPU=cpu (the toolkit's CPU rasteriser comes back).
 */
#if !defined(_WIN32) || defined(VEXX_GLES)

#define _GNU_SOURCE
#include <SDL.h>
#include <GLES3/gl3.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <limits.h>
#include <signal.h>
#if defined(_WIN32)
/* The handheld's renderer on a PC, through ANGLE: a way to look at it without
 * a device (VEXX_RENDERER_GLES in CMakeLists.txt). Keyboard and pad go through
 * the toolkit's own Windows input. */
#include <windows.h>
#define strcasecmp _stricmp
#define PATH_MAX   MAX_PATH
#else
#include <strings.h>
#include <unistd.h>
#endif

#include "../../xboxrecomp/src/kernel/nv2a_backend.h"
#include "../../xboxrecomp/src/kernel/nv2a_vsh_interp.h"
#include "../../xboxrecomp/src/d3d/d3d8_swizzle.h"
#include "nv2a_glsl.h"

extern ptrdiff_t xbox_GetMemoryOffset(void);

/* The toolkit's SDL input (src/input): keyboard table and controllers. */
#if defined(_WIN32)
static void xbox_InputSdlEvent(const SDL_Event *ev) { (void)ev; }
static void xbox_InputSetMainPump(int on) { (void)on; }
#else
extern void xbox_InputSdlEvent(const SDL_Event *ev);
extern void xbox_InputSetMainPump(int on);
#endif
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
/* Never faster than this (VSync off or not there). The game's script counts
 * on frames as long as the console's: above some 400 a second the space check
 * screen stayed black (fixed for the memory card screens in recomp_manual.c;
 * others may do the same). */
#define FPS_CEILING 240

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
static char     s_language[16] = "english";    /* [game] language */
static int      s_smoke_bright  = 55;
static int      s_smoke_opacity = 35;
static int      s_volume = 100;          /* [audio] volume, percent */
/* [controls] swap_ab, swap_xy, swap_shoulders: for pads whose labels sit the
 * other way round. Applied over remap=, which wins where both name a button. */
static int      s_swap_ab, s_swap_xy, s_swap_sh;
/* [graphics] vertex_upload and run_ahead: things to try when a handheld's
 * driver draws wrongly (issue #19). */
static int      s_safe_upload;
static int      s_run_ahead = 1;
extern void     xbox_InputPadReload(void);   /* xboxrecomp src/input */
/* [game] background, the Direct3D back end's key: "play" keeps the sound while
 * another window has the focus; "mute" (and its "pause") turns it off. */
static char     s_background[8] = "mute";

/* The combiners dim the smoke here, so its texture is read as the hardware
 * reads it (nv2a_texel.h). */
#define VEXX_G8B8_LITERAL 1
#include "nv2a_texel.h"

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void settings_path(void)
{
    const char *dir = getenv("VEXX_CONFIG_DIR");
#if !defined(_WIN32)
    char exe[PATH_MAX - 32], *slash;
    ssize_t n;
#endif

    if (s_ini[0]) return;
    if (dir && *dir) {
        snprintf(s_ini, sizeof s_ini, "%s/vexx_settings.ini", dir);
        return;
    }
#if !defined(_WIN32)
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
#endif
    snprintf(s_ini, sizeof s_ini, "vexx_settings.ini");
}

/* The [keys] section, as written: the same names as the Windows build's
 * (a=Space, start=Enter, ..., diagonal=round). Kept whole, comments and all,
 * so that settings_save does not lose it. */
static char s_keys_text[4096];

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
        if (!strcmp(sect, "keys") && *p != '[' && *p != '\n' && *p != '\r' && *p) {
            size_t n = strlen(s_keys_text), m = strcspn(p, "\r\n");
            if (n + m + 2 <= sizeof s_keys_text) snprintf(s_keys_text + n, m + 2, "%.*s\n", (int)m, p);
        }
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
            else if (!strcmp(k, "vertex_upload")) s_safe_upload = !strcmp(v, "safe");
            else if (!strcmp(k, "run_ahead")) s_run_ahead = atoi(v) ? 1 : 0;
        } else if (!strcmp(sect, "display")) {
            if (!strcmp(k, "fullscreen")) s_set.fullscreen = atoi(v) ? 1 : 0;
            else if (!strcmp(k, "window_scale")) s_set.window_scale = clampi(atoi(v), 1, 4);
            else if (!strcmp(k, "aspect")) s_set.aspect = aspect_from_name(v);
        } else if (!strcmp(sect, "audio")) {
            if (!strcmp(k, "volume")) s_volume = clampi(atoi(v), 0, 100);
        } else if (!strcmp(sect, "effects")) {
            if (!strcmp(k, "smoke_brightness")) s_smoke_bright = clampi(atoi(v), 0, 100);
            else if (!strcmp(k, "smoke_opacity")) s_smoke_opacity = clampi(atoi(v), 0, 100);
        } else if (!strcmp(sect, "controls")) {
            if (!strcmp(k, "remap")) snprintf(s_pad_remap, sizeof s_pad_remap, "%s", v);
            else if (!strcmp(k, "invert")) snprintf(s_pad_invert, sizeof s_pad_invert, "%s", v);
            else if (!strcmp(k, "swap_ab")) s_swap_ab = atoi(v) ? 1 : 0;
            else if (!strcmp(k, "swap_xy")) s_swap_xy = atoi(v) ? 1 : 0;
            else if (!strcmp(k, "swap_shoulders")) s_swap_sh = atoi(v) ? 1 : 0;
        } else if (!strcmp(sect, "game")) {
            if (!strcmp(k, "language")) snprintf(s_language, sizeof s_language, "%s", v);
            else if (!strcmp(k, "background")) snprintf(s_background, sizeof s_background, "%s", v);
        }
    }
    fclose(f);
}

/* Hand the settings that live outside this file to the toolkit, through the
 * environment it reads. Anything already set (Vexx.sh, a shell) wins. */
#if defined(_WIN32)
static void setenv(const char *k, const char *v, int over)
{
    if (over || !getenv(k)) _putenv_s(k, v);
}
#endif

/* One RECOMP_KEY_* variable for each line of [keys] (src/input/keyboard.c). */
static void keys_apply_env(void)
{
    const char *p = s_keys_text;
    for (; *p; p += strcspn(p, "\n") + 1) {
        char line[160], var[48] = "RECOMP_KEY_", *v, *end;
        size_t n = strlen(var), i;
        snprintf(line, sizeof line, "%.*s", (int)strcspn(p, "\n"), p);
        if (line[0] == ';' || line[0] == '#' || !(v = strchr(line, '='))) continue;
        *v++ = '\0';
        for (i = 0; line[i] && line[i] != ' ' && line[i] != '\t' && n + 1 < sizeof var; i++)
            var[n++] = (char)(line[i] >= 'a' && line[i] <= 'z' ? line[i] - 32 : line[i]);
        var[n] = '\0';
        while (*v == ' ' || *v == '\t') v++;
        for (end = v + strlen(v); end > v && (end[-1] == ' ' || end[-1] == '\t'); ) *--end = '\0';
        if (*v) setenv(var, v, 0);
    }
}

/* RECOMP_PAD_REMAP for the input code: the swaps, then remap= (the later
 * entry wins there). A value from the shell is left alone until a swap is
 * turned on or off. */
static void pad_apply(int changed)
{
    char map[512];

    if (!changed && (getenv("RECOMP_PAD_REMAP")
                     || !(s_swap_ab || s_swap_xy || s_swap_sh || s_pad_remap[0])))
        return;
    snprintf(map, sizeof map, "%s%s%s%s",
             s_swap_ab ? "a=b, b=a, " : "",
             s_swap_xy ? "x=y, y=x, " : "",
             s_swap_sh ? "black=left_trigger, left_trigger=black, "
                         "white=right_trigger, right_trigger=white, " : "",
             s_pad_remap);
    setenv("RECOMP_PAD_REMAP", map, 1);
    xbox_InputPadReload();
}

static void settings_apply_env(void)
{
    const char *q = getenv("VEXX_QUALITY");
    if (q && *q) s_set.quality = quality_from_name(q);
    pad_apply(0);
    if (!s_run_ahead)    setenv("VEXX_AHEAD", "0", 0);
    if (s_pad_invert[0]) setenv("RECOMP_PAD_INVERT", s_pad_invert, 0);
    /* A 4:3 picture should not be drawn for a 16:9 screen: tell the game
     * the TV is widescreen only when it will be shown that way. */
    setenv("RECOMP_VIDEO_WIDESCREEN", s_set.aspect == ASPECT_4_3 ? "0" : "1", 0);
    setenv("VEXX_LANGUAGE", s_language, 0);     /* applied before the game starts */
    keys_apply_env();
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
    fprintf(f, "; if models are drawn with long streaks, try vertex_upload=safe, then\n");
    fprintf(f, ";   run_ahead=0 (both are slower)\n");
    fprintf(f, "vertex_upload=%s\n", s_safe_upload ? "safe" : "fast");
    fprintf(f, "run_ahead=%d\n", s_run_ahead);
    fprintf(f, "[display]\n");
    fprintf(f, "fullscreen=%d\n", s_set.fullscreen);
    fprintf(f, "window_scale=%d\n", s_set.window_scale);
    fprintf(f, "; aspect: 4:3, 16:9 (the game is told the screen is widescreen), stretch\n");
    fprintf(f, "aspect=%s\n", aspect_name(s_set.aspect));
    fprintf(f, "[audio]\n");
    fprintf(f, "volume=%d\n", s_volume);
    fprintf(f, "[effects]\n");
    fprintf(f, "smoke_brightness=%d\n", s_smoke_bright);
    fprintf(f, "smoke_opacity=%d\n", s_smoke_opacity);
    fprintf(f, "[controls]\n");
    fprintf(f, "; remap: target=source pairs, e.g. a=b, b=a. Names: a b x y black white\n");
    fprintf(f, ";   left_trigger right_trigger start back dpad_up dpad_down dpad_left\n");
    fprintf(f, ";   dpad_right left_thumb right_thumb\n");
    fprintf(f, "remap=%s\n", s_pad_remap);
    fprintf(f, "; swaps: 1 = on. Shoulders: L1 with L2 and R1 with R2\n");
    fprintf(f, "swap_ab=%d\nswap_xy=%d\nswap_shoulders=%d\n", s_swap_ab, s_swap_xy, s_swap_sh);
    fprintf(f, "; invert: any of left_x left_y right_x right_y\n");
    fprintf(f, "invert=%s\n", s_pad_invert);
    fprintf(f, "[game]\n");
    fprintf(f, "; language of the text and menus: english, french, german, spanish or italian\n");
    fprintf(f, "language=%s\n", s_language);
    fprintf(f, "; in the background: mute or play\n");
    fprintf(f, "background=%s\n", s_background);
    fprintf(f, "[keys]\n");
    if (s_keys_text[0]) {
        fputs(s_keys_text, f);
    } else {
        fprintf(f, "; keyboard: control=keys, e.g. a=Space or left_stick_up=W, Up. Controls as\n");
        fprintf(f, ";   above, plus left_stick_up/down/left/right and right_stick_up/...\n");
        fprintf(f, ";   diagonal=round keeps two keys from being faster than one.\n");
    }
    fclose(f);
}

/* ---- clocks and stats -------------------------------------------------- */

static double now_ms(void)
{
#if defined(_WIN32)
    return (double)SDL_GetPerformanceCounter() * 1000.0 / (double)SDL_GetPerformanceFrequency();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
#endif
}

static struct {
    uint64_t draws, tris, clears, flips, uploads, decodes, readbacks, rt_direct, evictions;
    uint64_t copies;             /* targets copied to be sampled while drawn on */
    uint64_t cpu_draws;          /* batches the executor had to transform */
    uint64_t programs;           /* shader programs built */
    double   decode_ms, readback_ms, build_ms;
    double   last_report;
} s_st;

static uint64_t s_frame = 1;

/* Resident memory in MB, for the 1 GB handheld. */
static long rss_mb(void)
{
#if defined(_WIN32)
    return -1;
#else
    long pages = 0, rss = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return -1;
    if (fscanf(f, "%ld %ld", &pages, &rss) != 2) rss = -1;
    fclose(f);
    return rss < 0 ? -1 : rss * (sysconf(_SC_PAGESIZE) / 1024) / 1024;
#endif
}

/* ---- window and context ------------------------------------------------ */

static SDL_Window   *s_win;
static SDL_GLContext s_gl;
static int           s_failed, s_ready, s_cull;
static int           s_is_fullscreen;

static GLuint s_blit_prog, s_vao, s_blit_vao;
static GLint  u_blit_tex, u_blit_flip;
static GLuint s_samp_lin, s_samp_pt;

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
    /* Detached, or the driver keeps each shader's source and compiled form for
     * as long as the program: megabytes a level. */
    glDetachShader(p, v);
    glDetachShader(p, f);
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

static int rings_init(void);

static int device_setup(void)
{
    int w, h;
    Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE;
    const char *e;

    /* Faces turned away are dropped, as on the console: half of a tile GPU's
     * triangle work. The executor then has to keep a strip's winding when it
     * takes one apart, which it does only if asked. VEXX_GPU_CULL=0: draw all. */
    s_cull = !((e = getenv("VEXX_GPU_CULL")) && e[0] == '0');
    if (s_cull)
#if defined(_WIN32)
        _putenv("RECOMP_STRIP_ALT_WINDING=1");
#else
        setenv("RECOMP_STRIP_ALT_WINDING", "1", 1);
#endif
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
#if defined(_WIN32)
    SDL_SetHint(SDL_HINT_OPENGL_ES_DRIVER, "1");     /* libEGL.dll, not WGL */
#endif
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
        /* The pad has to be an SDL game controller to reach the game. The
         * subsystem stays up: the input layer opens the pads but never starts
         * SDL itself, and pump() is what updates them. */
        if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) == 0) {
            n = SDL_NumJoysticks();
            fprintf(stderr, "[INPUT] %d joystick(s)\n", n);
            for (i = 0; i < n; i++)
                fprintf(stderr, "[INPUT]   %d: \"%s\" %s\n", i,
                        SDL_JoystickNameForIndex(i) ? SDL_JoystickNameForIndex(i) : "?",
                        SDL_IsGameController(i) ? "(game controller: used)"
                                                : "(no controller mapping: ignored)");
        } else {
            fprintf(stderr, "[INPUT] SDL controllers unavailable: %s\n", SDL_GetError());
        }
    }

    s_blit_prog = link_program(k_blit_vs, k_blit_fs);
    if (!s_blit_prog) return 0;
    u_blit_tex   = glGetUniformLocation(s_blit_prog, "u_tex");
    u_blit_flip  = glGetUniformLocation(s_blit_prog, "u_flip");
    glUseProgram(s_blit_prog);
    glUniform1i(u_blit_tex, 0);

    glGenVertexArrays(1, &s_vao);
    glGenVertexArrays(1, &s_blit_vao);
    glBindVertexArray(s_vao);
    if (!rings_init()) return 0;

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

    glDisable(GL_CULL_FACE);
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

extern uint32_t xbox_ContiguousTurnover(uint32_t va, uint32_t size);

/* ---- surfaces the title has freed ---- */

/* A target or depth buffer stands for guest memory, and the title frees that
 * memory when it leaves a level. Kept past that, a dirty one was read back
 * over whatever had been loaded there since (a 256 x 256 picture across the
 * next level's texture records: crashes and wrong textures), and could be
 * sampled in place of a new texture at the same address. So each remembers
 * how often its pages had changed hands when it was made. */
typedef struct { uint32_t all, own; } Owner;

static uint32_t owner_bytes(uint32_t pitch, uint32_t h) { return pitch && h ? pitch * h : 1; }

static void owner_note(Owner *o, uint32_t va, uint32_t bytes)
{
    o->all = xbox_ContiguousTurnover(0, 0);     /* first: a change in between is looked at again */
    o->own = xbox_ContiguousTurnover(va, bytes);
}

static int owner_gone(Owner *o, uint32_t va, uint32_t bytes)
{
    uint32_t all = xbox_ContiguousTurnover(0, 0);
    if (all == o->all) return 0;
    if (xbox_ContiguousTurnover(va, bytes) != o->own) return 1;
    o->all = all;
    return 0;
}

/* ---- render targets ----------------------------------------------------- */

typedef struct {
    uint32_t va, w, h, pitch, bpp;
    uint32_t rw, rh, scale;       /* scale in halves: 2 = guest size */
    GLuint   tex, fbo;            /* rw x rh, guest row order */
    GLuint   rtex, rfbo;          /* w x h resolve when scale != 2 */
    GLuint   attached_depth;      /* depth texture currently on fbo */
    int      dirty;
    uint64_t last_used, drawn_frame;
    Owner    owner;
} Target;

typedef struct {
    uint32_t va, w, h;
    uint32_t gw, gh;              /* guest size */
    GLuint   rb;                  /* a texture: shadow maps are sampled */
    uint64_t last_used, cleared;  /* cleared: frame */
    Owner    owner;
} Depth;

#define MAX_TARGETS 12
#define MAX_DEPTHS  8
static int      s_fbo_moved;      /* a copy changed the bound framebuffer or the scissor */
static Target   s_tg[MAX_TARGETS];
static Depth    s_dp[MAX_DEPTHS];
static uint64_t s_use_clock;
static uint8_t *s_rb_buf;
static size_t   s_rb_cap;

/* Texture and sampler per unit, so a draw rebinds only what changed. */
static GLuint s_bound_tex[4], s_bound_samp[4];
static int    s_unit;

static void bind_tex(int unit, GLuint tex)
{
    if (s_bound_tex[unit] == tex) return;
    if (s_unit != unit) { glActiveTexture(GL_TEXTURE0 + unit); s_unit = unit; }
    glBindTexture(GL_TEXTURE_2D, tex);
    s_bound_tex[unit] = tex;
}

static void bind_samp(int unit, GLuint samp)
{
    if (s_bound_samp[unit] == samp) return;
    glBindSampler(unit, samp);
    s_bound_samp[unit] = samp;
}

/* A deleted name may come back for a new texture: forget it. */
static void delete_tex(GLuint *tex)
{
    int i;
    for (i = 0; i < 4; i++)
        if (s_bound_tex[i] == *tex) s_bound_tex[i] = 0;
    glDeleteTextures(1, tex);
    *tex = 0;
}

/* To upload into or to change: on unit 0, made active. */
static void bind_tex_edit(GLuint tex)
{
    if (s_unit != 0) { glActiveTexture(GL_TEXTURE0); s_unit = 0; }
    glBindTexture(GL_TEXTURE_2D, tex);
    s_bound_tex[0] = tex;
}

static void target_release(Target *t)
{
    if (t->fbo) glDeleteFramebuffers(1, &t->fbo);
    if (t->rfbo) glDeleteFramebuffers(1, &t->rfbo);
    if (t->tex) delete_tex(&t->tex);
    if (t->rtex) delete_tex(&t->rtex);
    memset(t, 0, sizeof *t);
}

static void depth_release(Depth *d)
{
    int i;
    for (i = 0; i < MAX_TARGETS; i++)           /* forget it wherever it is attached */
        if (s_tg[i].attached_depth == d->rb) s_tg[i].attached_depth = 0;
    delete_tex(&d->rb);
    memset(d, 0, sizeof *d);
}

/* Let go of what the title has freed. Only where no Target or Depth is held. */
static void drop_freed(void)
{
    int i;
    for (i = 0; i < MAX_TARGETS; i++)
        if (s_tg[i].tex && owner_gone(&s_tg[i].owner, s_tg[i].va, owner_bytes(s_tg[i].pitch, s_tg[i].h)))
        {
            target_release(&s_tg[i]);
            s_fbo_moved = 1;            /* it may have been the bound one */
        }
    for (i = 0; i < MAX_DEPTHS; i++)
        if (s_dp[i].rb && owner_gone(&s_dp[i].owner, s_dp[i].va, owner_bytes(s_dp[i].gw * 2, s_dp[i].gh)))
            depth_release(&s_dp[i]);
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

    if (owner_gone(&t->owner, t->va, owner_bytes(t->pitch, t->h))) {
        t->dirty = 0;                   /* not its memory any more */
        return;
    }

    if (!px) return;
    s_fbo_moved = 1;
    glDisable(GL_SCISSOR_TEST);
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
    s_fbo_moved = 1;
    glDisable(GL_SCISSOR_TEST);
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
        bind_tex_edit(t->tex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, t->w, t->h, GL_RGBA, GL_UNSIGNED_BYTE, px);
        return;
    }
    /* Scaled: upload at guest size, then stretch into the target. */
    glGenTextures(1, &tmp);
    bind_tex_edit(tmp);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, t->w, t->h);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, t->w, t->h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glGenFramebuffers(1, &rfbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, rfbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tmp, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, t->fbo);
    glBlitFramebuffer(0, 0, t->w, t->h, 0, 0, t->rw, t->rh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &rfbo);
    delete_tex(&tmp);
}

static GLuint make_color_tex(uint32_t w, uint32_t h)
{
    GLuint tex = 0;
    glGenTextures(1, &tex);
    bind_tex_edit(tex);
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
    s_fbo_moved = 1;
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
    drop_freed();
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
    owner_note(&victim->owner, victim->va, owner_bytes(victim->pitch, h));
    target_seed(victim);
    return victim;
}

static GLuint depth_for(uint32_t zeta_va, uint32_t w, uint32_t h, uint32_t gw, uint32_t gh)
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
    if (victim->rb) depth_release(victim);
    glGenTextures(1, &victim->rb);
    bind_tex_edit(victim->rb);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH24_STENCIL8, w, h);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    victim->va = zeta_va; victim->w = w; victim->h = h;
    victim->gw = gw; victim->gh = gh;
    owner_note(&victim->owner, zeta_va, owner_bytes(gw * 2, gh));   /* 16 bits at least */
    victim->last_used = ++s_use_clock;
    return victim->rb;
}

/* The depth buffer a depth texture names (a shadow map the title drew). */
static Depth *depth_as_texture(const Nv2aTexture *t)
{
    Depth *best = NULL;
    int i;
    for (i = 0; i < MAX_DEPTHS; i++) {
        Depth *d = &s_dp[i];
        if (d->rb && ((d->va ^ t->offset) & 0x03FFFFFFu) == 0
            && (!best || d->last_used > best->last_used))
            best = d;
    }
    return best;
}

/* ---- textures ---------------------------------------------------------- */

typedef struct {
    uint32_t offset, w, h, pitch, color;
    uint32_t levels;               /* the title's own mip levels in use, 1 = none */
    int      bump;                 /* blue and green stored with the sign bit flipped */
    uint64_t hash, probe;
    uint64_t checked_frame, full_frame, last_used;
    size_t   bytes;                /* on the GPU */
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

/* What this path knows about a format: raw size, and whether tex_decode_fast
 * can convert it. */
typedef struct {
    size_t raw;            /* bytes of level 0, 0 = unknown */
    int    palettised;     /* 0x0B: index bytes + 256-entry palette */
} TexPlan;

static size_t level_bytes(const Nv2aTexture *t, uint32_t w, uint32_t h)
{
    uint32_t bb = d3d8_format_dxt_block_bytes(t->color);
    if (bb) return (size_t)((w + 3) / 4) * ((h + 3) / 4) * bb;
    if (t->color == 0x0B) return (size_t)w * h;
    return (size_t)w * h * lin_bits(lin_twin(t->color)) / 8;
}

static void tex_plan(const Nv2aTexture *t, TexPlan *pl)
{
    uint32_t lf, bits;
    pl->palettised = 0;
    pl->raw = 0;
    if (d3d8_format_dxt_block_bytes(t->color)) {
        pl->raw = level_bytes(t, t->width, t->height);
    } else if (t->color == 0x0B) {
        if (!t->palette) return;
        pl->palettised = 1;
        pl->raw = (size_t)t->width * t->height;
    } else if (d3d8_format_is_swizzled(t->color)) {
        lf = lin_twin(t->color);
        if (lin_bits(lf) && lf != t->color) pl->raw = level_bytes(t, t->width, t->height);
    } else {
        bits = lin_bits(t->color);
        if (bits && t->pitch) pl->raw = (size_t)t->pitch * t->height;
    }
}

static int guest_range_ok(uint32_t va, size_t bytes)
{
    /* The console's RAM: identity mapped low, and cached at 0x80000000. */
    uint32_t pa = va & 0x7FFFFFFFu;
    return va && pa < 0x08000000u && bytes <= 0x08000000u - pa;
}

/* The mip levels the title stored after level 0 and asks to be sampled (a
 * mipmapping MIN filter), and the bytes of all of them. 1: level 0 only.
 * On a tile-based GPU they save bandwidth as well as shimmer. */
static uint32_t stored_levels(const Nv2aTexture *t, const TexPlan *pl, size_t *bytes)
{
    uint32_t n = t->levels, w = t->width, h = t->height, l, min = (t->filter >> 16) & 0xFF;
    *bytes = pl->raw;
    if (!pl->raw || t->linear || t->pitch || n < 2 || min < 3 || min > 6) return 1;
    *bytes = 0;
    for (l = 0; l < n; l++) {
        *bytes += level_bytes(t, w, h);
        if (w == 1 && h == 1) { l++; break; }
        w = w > 1 ? w >> 1 : 1;
        h = h > 1 ? h >> 1 : 1;
    }
    if (!guest_range_ok(t->offset, *bytes)) { *bytes = pl->raw; return 1; }
    return l;
}

/* A whole 4x4 block at once; the same arithmetic as d3d8_dxt_decode_texel,
 * which works out the block's palettes again for every texel. */
static void dxt_block(const uint8_t *b, uint32_t fmt, uint32_t bb, uint32_t out[16])
{
    uint32_t c[4], a[16], i, c0, c1, idx, three;

    if (bb == 16) {
        if (fmt == 0x0E) {
            for (i = 0; i < 16; i++) a[i] = x4((b[i >> 1] >> ((i & 1) * 4)) & 15u) << 24;
        } else {
            uint32_t p[8];
            uint64_t bits = 0;
            p[0] = b[0]; p[1] = b[1];
            for (i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
            if (p[0] > p[1]) {
                for (i = 1; i < 7; i++) p[i + 1] = ((7 - i) * p[0] + i * p[1]) / 7;
            } else {
                for (i = 1; i < 5; i++) p[i + 1] = ((5 - i) * p[0] + i * p[1]) / 5;
                p[6] = 0; p[7] = 255;
            }
            for (i = 0; i < 16; i++, bits >>= 3) a[i] = p[bits & 7] << 24;
        }
        b += 8;
    } else {
        for (i = 0; i < 16; i++) a[i] = 0xFF000000u;
    }
    c0 = (uint32_t)b[0] | (uint32_t)b[1] << 8;
    c1 = (uint32_t)b[2] | (uint32_t)b[3] << 8;
    c[0] = x5(c0 >> 11) << 16 | x6((c0 >> 5) & 63) << 8 | x5(c0 & 31);
    c[1] = x5(c1 >> 11) << 16 | x6((c1 >> 5) & 63) << 8 | x5(c1 & 31);
    three = !(c0 > c1 || bb == 16);
    c[2] = c[3] = 0;
    for (i = 0; i < 24; i += 8) {
        uint32_t m0 = (c[0] >> i) & 255, m1 = (c[1] >> i) & 255;
        if (three) {
            c[2] |= ((m0 + m1) / 2) << i;
        } else {
            c[2] |= ((2 * m0 + m1) / 3) << i;
            c[3] |= ((m0 + 2 * m1) / 3) << i;
        }
    }
    idx = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
    for (i = 0; i < 16; i++, idx >>= 2)
        out[i] = (three && (idx & 3) == 3) ? 0 : a[i] | c[idx & 3];
}

/* Decode one level into s_decode (big enough); 1 on success. */
static int tex_decode_fast(const Nv2aTexture *t, const uint8_t *src)
{
    uint32_t x, y, w = t->width, h = t->height, bb = d3d8_format_dxt_block_bytes(t->color);
    uint32_t *out = s_decode;

    if (bb) {
        uint32_t px[16], i, j;
        for (y = 0; y < h; y += 4)
            for (x = 0; x < w; x += 4, src += bb) {
                uint32_t bw = w - x < 4 ? w - x : 4, bh = h - y < 4 ? h - y : 4;
                dxt_block(src, t->color, bb, px);
                for (j = 0; j < bh; j++)
                    for (i = 0; i < bw; i++)
                        out[(size_t)(y + j) * w + x + i] = px[j * 4 + i];
            }
        return 1;
    }
    if (t->color == 0x0B || d3d8_format_is_swizzled(t->color)) {
        const uint32_t *pal = t->color == 0x0B ? (const uint32_t *)((const uint8_t *)xbox_GetMemoryOffset()
                                                                    + (uintptr_t)t->palette) : NULL;
        uint32_t lf = lin_twin(t->color), mx, my, oy = 0;
        xbox_swizzle_masks(w, h, &mx, &my);
        for (y = 0; y < h; y++) {
            uint32_t ox = 0;
            if (pal)
                for (x = 0; x < w; x++, ox = (ox - mx) & mx) *out++ = pal[src[ox | oy]];
            else if (lf == 0x12)
                for (x = 0; x < w; x++, ox = (ox - mx) & mx) *out++ = ((const uint32_t *)src)[ox | oy];
            else
                for (x = 0; x < w; x++, ox = (ox - mx) & mx) *out++ = texel(lf, src, ox | oy);
            oy = (oy - my) & my;
        }
        return 1;
    }
    for (y = 0; y < h; y++) {
        const uint8_t *row = src + (size_t)y * t->pitch;
        if (t->color == 0x24 || t->color == 0x25) {
            yuv_row(t->color, row, out, w);
            out += w;
            continue;
        }
        for (x = 0; x < w; x++)
            *out++ = texel(t->color, row, x);
    }
    return 1;
}

/* A few dozen words spread over a texture, as a cheap "did it change". The
 * full hash still runs every TEX_FULL_EVERY frames. Hashing every texture in
 * use every frame reads megabytes per frame, which this memory bus feels.
 * Pictures the CPU draws (linear formats: movies, text) are always hashed. */
#define TEX_FULL_EVERY 24
static uint64_t tex_probe(const uint8_t *p, size_t n)
{
    size_t step = (n / 48) & ~(size_t)7, i;
    uint64_t h = 1469598103934665603ull, w;
    for (i = 0; i + 8 <= n; i += step) {
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 1099511628211ull;
        h ^= h >> 29;
    }
    return h;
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

static uint16_t s_tx_hint[1024];         /* where a texture was found last, + 1 */

static void tex_drop(TexEntry *e)
{
    s_tex_bytes -= e->bytes;
    delete_tex(&e->tex);
    memset(e, 0, sizeof *e);
}

static int tex_match(const TexEntry *c, const Nv2aTexture *t, int bump)
{
    return c->tex && c->offset == t->offset && c->w == t->width && c->h == t->height
        && c->pitch == t->pitch && c->color == t->color && c->bump == bump;
}

static TexEntry *texture_for(const Nv2aTexture *t, int bump)
{
    TexEntry *e = NULL, *victim = NULL;
    const uint8_t *src;
    TexPlan pl;
    size_t n, bytes;
    uint64_t h = 0, probe = 0;
    uint32_t levels, l, slot = ((t->offset >> 7) ^ (t->offset >> 17)) & 1023;
    int i, dyn;
    double t0;

    if (!t->width || !t->height || t->width > 4096 || t->height > 4096)
        return NULL;

    for (i = 0; i < MAX_TARGETS; i++)
        if (s_tg[i].tex && s_tg[i].dirty && s_tg[i].va == t->offset)
            readback(&s_tg[i]);

    if (s_tx_hint[slot] && tex_match(&s_tx[s_tx_hint[slot] - 1], t, bump))
        e = &s_tx[s_tx_hint[slot] - 1];
    for (i = 0; !e && i < MAX_TEXTURES; i++)
        if (tex_match(&s_tx[i], t, bump)) { e = &s_tx[i]; s_tx_hint[slot] = (uint16_t)(i + 1); }
    if (e && e->checked_frame == s_frame) {
        e->last_used = ++s_use_clock;
        return e;
    }

    tex_plan(t, &pl);
    levels = stored_levels(t, &pl, &bytes);
    if (e && e->levels != levels) {          /* same texels, other mip use: rebuild */
        tex_drop(e);
        e = NULL;
    }
    if (!guest_range_ok(t->offset, pl.raw ? pl.raw : 4)
        || (pl.palettised && !guest_range_ok(t->palette, 256 * 4)))
        return NULL;
    src = (const uint8_t *)xbox_GetMemoryOffset() + (uintptr_t)t->offset;
    n = (size_t)t->width * t->height;
    dyn = !pl.raw || pl.raw < 4096 || t->pitch;
    if (!dyn) {
        probe = tex_probe(src, pl.raw);
        if (e && e->probe == probe && s_frame < e->full_frame) {
            e->checked_frame = s_frame;
            e->last_used = ++s_use_clock;
            return e;
        }
    }
    t0 = now_ms();
    if (pl.raw) {
        h = hash_bytes(src, bytes);
        if (pl.palettised)
            h = (h * 1099511628211ull) ^ hash_bytes((const uint8_t *)xbox_GetMemoryOffset()
                                                    + (uintptr_t)t->palette, 256 * 4);
        if (e && e->hash == h) goto same;
    }
    if (n > s_decode_cap) {
        free(s_decode);
        s_decode = (uint32_t *)malloc(n * sizeof *s_decode);
        s_decode_cap = s_decode ? n : 0;
        if (!s_decode) return NULL;
    }
    if (!(pl.raw && tex_decode_fast(t, src)) && !nv2a_backend_decode_texture(t, s_decode)) {
        static uint8_t s_warned[256];
        if (!s_warned[t->color & 0xFF]) {
            s_warned[t->color & 0xFF] = 1;
            fprintf(stderr, "[GLES] texture format 0x%02X (%ux%u) not decoded: drawn untextured\n",
                    t->color, t->width, t->height);
        }
        s_st.decode_ms += now_ms() - t0;
        return NULL;
    }
    if (!pl.raw) {
        h = hash64(s_decode, n);
        if (e && e->hash == h) goto same;
    }
    s_st.decodes++;

    if (!e) {
        size_t need = n * 4;
        if (levels > 1) need += need / 3;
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
            tex_drop(old);
            s_st.evictions++;
        }
        for (i = 0; i < MAX_TEXTURES; i++) {
            TexEntry *c = &s_tx[i];
            if (!c->tex) { victim = c; break; }
            if (!victim || c->last_used < victim->last_used) victim = c;
        }
        if (victim->tex) tex_drop(victim);
        s_tex_bytes += need;
        glGenTextures(1, &victim->tex);
        bind_tex_edit(victim->tex);
        glTexStorage2D(GL_TEXTURE_2D, (GLsizei)levels, GL_RGBA8, t->width, t->height);
        /* 0xAARRGGBB words are bytes B,G,R,A, uploaded as RGBA. */
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_BLUE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
        victim->offset = t->offset; victim->w = t->width; victim->h = t->height;
        victim->pitch = t->pitch; victim->color = t->color;
        victim->levels = levels; victim->bump = bump; victim->bytes = need;
        e = victim;
        s_tx_hint[slot] = (uint16_t)(e - s_tx + 1);
    } else {
        bind_tex_edit(e->tex);
    }
    {
        Nv2aTexture m = *t;
        for (l = 0; l < levels; l++) {
            if (l) {
                src += level_bytes(t, m.width, m.height);
                m.width  = m.width  > 1 ? m.width  >> 1 : 1;
                m.height = m.height > 1 ? m.height >> 1 : 1;
                tex_decode_fast(&m, src);
            }
            if (bump) {
                size_t k, c = (size_t)m.width * m.height;
                for (k = 0; k < c; k++) s_decode[k] ^= 0x00008080u;
            }
            glTexSubImage2D(GL_TEXTURE_2D, (GLint)l, 0, 0, m.width, m.height,
                            GL_RGBA, GL_UNSIGNED_BYTE, s_decode);
        }
    }
    e->hash = h;
    s_st.uploads++;
same:
    e->probe = probe;
    /* Spread the full checks of textures loaded together over the frames. */
    e->full_frame = s_frame + TEX_FULL_EVERY + (uint64_t)((e - s_tx) & 15);
    e->checked_frame = s_frame;
    e->last_used = ++s_use_clock;
    s_st.decode_ms += now_ms() - t0;
    return e;
}

static void textures_flush(void)
{
    int i;
    for (i = 0; i < MAX_TEXTURES; i++)
        if (s_tx[i].tex) { delete_tex(&s_tx[i].tex); memset(&s_tx[i], 0, sizeof s_tx[i]); }
    s_tex_bytes = 0;
}

/* ---- samplers ------------------------------------------------------------ */

static GLuint s_samp[4][4][2];

static GLenum addr_mode(uint32_t a)
{
    switch (a) {
    case 1:  return GL_REPEAT;
    case 2:  return GL_MIRRORED_REPEAT;
    default: return GL_CLAMP_TO_EDGE;        /* 4, border: done in the shader */
    }
}

static GLuint sampler(uint32_t au, uint32_t av, int mips)
{
    int point = s_set.filter == FILT_POINT;
    GLuint *o;
    if (au > 2) au = 3;
    if (av > 2) av = 3;
    o = &s_samp[au][av][mips];
    if (*o) return *o;
    glGenSamplers(1, o);
    glSamplerParameteri(*o, GL_TEXTURE_MIN_FILTER,
                        !mips ? (point ? GL_NEAREST : GL_LINEAR)
                              : point ? GL_NEAREST_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_NEAREST);
    glSamplerParameteri(*o, GL_TEXTURE_MAG_FILTER, point ? GL_NEAREST : GL_LINEAR);
    glSamplerParameteri(*o, GL_TEXTURE_WRAP_S, addr_mode(au));
    glSamplerParameteri(*o, GL_TEXTURE_WRAP_T, addr_mode(av));
    return *o;
}

/* Shadow maps: the GPU compares r / q with the four depths around it. */
static GLuint shadow_sampler(uint32_t func)
{
    static const GLenum k[8] = { GL_NEVER, GL_GREATER, GL_EQUAL, GL_GEQUAL,
                                 GL_LESS, GL_NOTEQUAL, GL_LEQUAL, GL_ALWAYS };
    static GLuint s[8];
    func &= 7;
    if (s[func]) return s[func];
    glGenSamplers(1, &s[func]);
    glSamplerParameteri(s[func], GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glSamplerParameteri(s[func], GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glSamplerParameteri(s[func], GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(s[func], GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(s[func], GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
    glSamplerParameteri(s[func], GL_TEXTURE_COMPARE_FUNC, (GLint)k[func]);
    return s[func];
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
    int      offset, scissor;
    float    ofactor, ounits;
    int      sc[4];
    int      cull;               /* 0 or the GL face + winding, packed */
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

static float s_squeeze = 1.0f;   /* of the flat picture being drawn (16:9) */

/* The title's window clip, as a scissor in target pixels. Rows run the same
 * way as the target's. */
static void apply_scissor(const Nv2aRenderState *r, const Target *t)
{
    int on = r->scissor_enable != 0;
    if (on) {
        float k = s_squeeze, w = (float)t->w;
        float fx0 = (float)r->scissor_x0, fx1 = (float)r->scissor_x1;
        int x0, y0, x1, y1;
        if (k != 1.0f && fx0 > 1.0f) fx0 = w * 0.5f + (fx0 - w * 0.5f) * k;
        if (k != 1.0f && fx1 < w - 1.0f) fx1 = w * 0.5f + (fx1 - w * 0.5f) * k;
        x0 = (int)(fx0 * t->scale / 2); x1 = (int)(fx1 * t->scale / 2);
        y0 = (int)(r->scissor_y0 * t->scale / 2); y1 = (int)(r->scissor_y1 * t->scale / 2);
        if (x1 < x0) x1 = x0;
        if (y1 < y0) y1 = y0;
        if (!s_rs.valid || s_rs.sc[0] != x0 || s_rs.sc[1] != y0 || s_rs.sc[2] != x1 || s_rs.sc[3] != y1) {
            glScissor(x0, y0, x1 - x0, y1 - y0);
            s_rs.sc[0] = x0; s_rs.sc[1] = y0; s_rs.sc[2] = x1; s_rs.sc[3] = y1;
        }
    }
    if (!s_rs.valid || s_rs.scissor != on) {
        if (on) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
        s_rs.scissor = on;
    }
}

static void apply_state(const Nv2aRenderState *r, const Target *t, int have_depth)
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
    {
        int off = r->offset_enable != 0;
        if (!s_rs.valid || s_rs.offset != off) {
            if (off) glEnable(GL_POLYGON_OFFSET_FILL); else glDisable(GL_POLYGON_OFFSET_FILL);
            s_rs.offset = off;
        }
        if (off && (!s_rs.valid || s_rs.ofactor != r->offset_factor || s_rs.ounits != r->offset_units)) {
            glPolygonOffset(r->offset_factor, r->offset_units);
            s_rs.ofactor = r->offset_factor; s_rs.ounits = r->offset_units;
        }
    }
    {   /* The target's rows run downwards, so the title's clockwise is GL's
         * counter-clockwise. */
        int cull = s_cull && r->cull_enable ? (int)((r->cull_face & 0xFFF) << 1 | (r->front_face == 0x900)) : 0;
        if (!s_rs.valid || s_rs.cull != cull) {
            if (cull) {
                glEnable(GL_CULL_FACE);
                glCullFace(r->cull_face == 0x404 ? GL_FRONT : r->cull_face == 0x408 ? GL_FRONT_AND_BACK : GL_BACK);
                glFrontFace(r->front_face == 0x900 ? GL_CCW : GL_CW);
            } else glDisable(GL_CULL_FACE);
            s_rs.cull = cull;
        }
    }
    apply_scissor(r, t);
    s_rs.valid = 1;
}

/* Bind a target (and its depth) for drawing. */
static Target *bind_target(const Nv2aSurface *s, const Nv2aRenderState *r, int *have_depth)
{
    Target *t = target_for(s);
    GLuint rb;

    if (!t) return NULL;
    rb = depth_for(r ? r->zeta_va : 0, t->rw, t->rh, t->w, t->h);
    if (s_fbo_moved) {
        s_rs.fbo = 0;
        s_rs.scissor = -1;
        s_fbo_moved = 0;
    }
    if (!s_rs.valid || s_rs.fbo != t->fbo) {
        glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
        s_rs.fbo = t->fbo;
    }
    if (t->attached_depth != rb) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, rb, 0);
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

/* Leave without losing a save: main_posix.c waits until the game has finished
 * writing and puts the files on the disk. Returns, and the game goes on until
 * then. */
void vexx_quit_clean(const char *why)
{
    static int asked;
    if (asked) return;
    asked = 1;
    fprintf(stderr, "[GLES] %s: saving and exiting\n", why);
    fflush(stdout);
    fflush(stderr);
#if defined(_WIN32)
    _exit(0);
#else
    {
        extern void vexx_quit_request(void);
        vexx_quit_request();
    }
#endif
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

#include "nv2a_gles_menu.h"

static void pump(void)
{
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        quit_combo_event(&ev);
        if (menu_event(&ev)) continue;
        switch (ev.type) {
        case SDL_QUIT:
            vexx_quit_clean("window closed");
            break;
        case SDL_WINDOWEVENT:
            if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                xbox_InputKeysClear();
                if (strcmp(s_background, "play")) xa2_set_volume(0.0f);
            } else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
                xa2_set_volume(s_volume / 100.0f);
            }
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
    menu_poll();
    quit_combo_check();
}

static void pump_maybe(void)
{
    static double last;
    static unsigned calls;
    double now;
    if (!s_win || (++calls & 31)) return;      /* once per draw: the clock costs more */
    now = now_ms();
    if (now - last >= 8.0) { last = now; pump(); }
}

/* How much wider than 4:3 the game's cameras should see (recomp_manual.c).
 * The R36S screen is 4:3; a 16:9 picture gets the wider view. */
float vexx_view_widen(void)
{
    return s_set.aspect == ASPECT_16_9 ? 4.0f / 3.0f : 1.0f;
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

struct Prog;
static struct Prog *s_cur_prog;

static void frame_cap(void)
{
    static double next;
    double now, period;
    period = 1000.0 / (s_set.fps_cap > 0 && s_set.fps_cap < FPS_CEILING ? s_set.fps_cap
                                                                        : FPS_CEILING);
    now = now_ms();
    if (!next || now - next > period * 4) {    /* far too late: do not wait on top of it */
        next = now;
        return;
    }
    next += period;
    while ((now = now_ms()) < next) {
        double ms = next - now;
#if defined(_WIN32)
        if (ms > 2.0) Sleep((DWORD)(ms - 1.5));
#else
        struct timespec ts;
        if (ms < 0.3) continue;
        ms -= 0.2;
        ts.tv_sec = (time_t)(ms / 1000.0);
        ts.tv_nsec = (long)((ms - ts.tv_sec * 1000.0) * 1e6);
        nanosleep(&ts, NULL);
#endif
    }
}

/* VEXX_SHOT=<file.bmp>[,<seconds>]: the window's picture, written over and
 * over every so many seconds (5). It is read from the GPU, so it works with
 * the screen off and on a machine with no screen at all. */
static void shot_maybe(int w, int h)
{
    static char path[512];
    static double every, next;
    uint8_t *px, *row, head[54] = { 'B', 'M' };
    uint32_t stride = ((uint32_t)w * 3u + 3u) & ~3u, size = 54u + stride * (uint32_t)h, v;
    FILE *f;
    int x, y;

    if (every < 0) return;
    if (!every) {
        const char *e = getenv("VEXX_SHOT"), *c;
        every = -1;
        if (!e || !*e) return;
        c = strrchr(e, ',');
        snprintf(path, sizeof path, "%.*s", c ? (int)(c - e) : (int)strlen(e), e);
        every = c ? atof(c + 1) * 1000.0 : 5000.0;
        if (every < 100.0) every = 100.0;
        next = now_ms() + every;
    }
    if (now_ms() < next) return;
    next = now_ms() + every;
    px = malloc((size_t)w * h * 4);
    row = calloc(1, stride);
    f = px && row ? fopen(path, "wb") : NULL;
    if (f) {
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
        memcpy(head + 2, &size, 4);
        v = 54; memcpy(head + 10, &v, 4);
        v = 40; memcpy(head + 14, &v, 4);
        memcpy(head + 18, &w, 4); memcpy(head + 22, &h, 4);
        head[26] = 1; head[28] = 24;
        fwrite(head, 1, 54, f);
        for (y = 0; y < h; y++) {      /* both are bottom row first */
            const uint8_t *s = px + (size_t)y * w * 4;
            for (x = 0; x < w; x++) {
                row[x * 3] = s[x * 4 + 2]; row[x * 3 + 1] = s[x * 4 + 1]; row[x * 3 + 2] = s[x * 4];
            }
            fwrite(row, 1, stride, f);
        }
        fclose(f);
    }
    free(px);
    free(row);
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
    t = front_target();
    if (t && t->attached_depth) {
        /* A depth buffer the title clears every frame need not be written out
         * of the GPU's tile memory. */
        int i;
        for (i = 0; i < MAX_DEPTHS; i++)
            if (s_dp[i].rb == t->attached_depth && s_dp[i].cleared == s_frame) {
                const GLenum k = GL_DEPTH_STENCIL_ATTACHMENT;
                glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
                glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &k);
            }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, dw, dh);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (t) {
        glViewport((GLint)x, (GLint)y, (GLsizei)w, (GLsizei)h);
        glUseProgram(s_blit_prog);
        glUniform1i(u_blit_flip, 1);
        bind_tex(0, t->tex);
        bind_samp(0, s_set.filter == FILT_POINT ? s_samp_pt : s_samp_lin);
        glBindVertexArray(s_blit_vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    menu_draw(dw, dh);
    shot_maybe(dw, dh);
    SDL_GL_SwapWindow(s_win);
    menu_apply();
    s_rs.valid = 0;               /* the blit changed state behind the cache */
    s_cur_prog = NULL;
    frame_cap();
}

/* ---- the three callbacks ---------------------------------------------- */

static void be_clear(const Nv2aSurface *s, const Nv2aRenderState *r,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    Target *t;
    int have_depth = 0, i;
    GLbitfield bits = 0;

    if (!device_init()) return;
    pump_maybe();
    t = bind_target(s, r, &have_depth);
    if (!t) return;
    if (s_rs.scissor || !s_rs.valid) { glDisable(GL_SCISSOR_TEST); s_rs.scissor = 0; }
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
            /* Z16 keeps its value in the low bits */
            glClearDepthf((float)(r && r->zeta_bits == 16 ? zstencil & 0xFFFF : zstencil >> 8) / Z24_MAX);
            for (i = 0; i < MAX_DEPTHS; i++)
                if (s_dp[i].rb && s_dp[i].rb == t->attached_depth) s_dp[i].cleared = s_frame;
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

/* ---- shader programs ----------------------------------------------------
 *
 * One GL program per (vertex program, combiner program, what the stages have
 * bound, alpha function). The sources are written by nv2a_glsl.h. */

typedef struct {
    uint64_t vp;                 /* vertex program, 0 = Nv2aVertex input */
    uint32_t color_attrs, packed_attrs, fog_mode;
    uint32_t bound, clip, bump, alpha;
    uint32_t rc[4 + 32];
    uint32_t pad;
} ProgKey;

typedef struct Prog {
    ProgKey    key;
    uint64_t   hash;
    int        state;            /* 1 usable, -1 cannot be built */
    GLuint     id;
    GlslLink   lk;
    GlslConsts k;
    GLint      u_vp, u_fog, u_aa, u_c0, u_c1, u_fc0, u_fc1, u_fogc, u_aref, u_uvs, u_bmat, u_bord;
    GLint      u_c[192];
    /* what the uniforms hold (GL starts them at 0) */
    float      c[192][4];
    float      vp[4], fog[2], aa[2], uvs[4][4], bmat[4][4], bord[4];
    uint32_t   f0[8], f1[8], fc0, fc1, fogc, aref;
} Prog;

#define MAX_PROGS 512
static Prog    *s_progs[MAX_PROGS];
static int      s_nprogs;
static uint16_t s_prog_slot[2048];       /* open addressing on the key's hash: index + 1 */

/* ---- built programs on disk ----------------------------------------------
 * A handheld's driver takes tens of milliseconds to compile one, which shows
 * as a hitch when something new comes into view. What it made is kept beside
 * the settings file and loaded the next time. */
static char     s_pc_path[PATH_MAX + 64];
static int      s_pc_on = -1;
typedef struct { uint64_t hash; uint32_t format, size; void *data; } PcBlob;
static PcBlob  *s_pc;
static int      s_npc;
static uint64_t s_pc_driver;             /* the file is only good for one driver */

static void pc_load(void)
{
    const char *e = getenv("VEXX_SHADER_CACHE");
    GLint formats = 0;
    char id[512], *slash;
    FILE *f;
    uint64_t head[2];

    s_pc_on = 0;
    if (e && e[0] == '0') return;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
    if (formats <= 0 || !s_ini[0]) return;
    snprintf(s_pc_path, sizeof s_pc_path, "%s", s_ini);
    slash = strrchr(s_pc_path, '/');
    if (!slash) slash = strrchr(s_pc_path, '\\');
    snprintf(slash ? slash + 1 : s_pc_path, 32, "vexx_shaders.bin");
    snprintf(id, sizeof id, "%s|%s|%s|%d", (const char *)glGetString(GL_VENDOR),
             (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION),
             GLSL_REVISION);
    s_pc_driver = hash_bytes((const uint8_t *)id, strlen(id));
    s_pc_on = 1;
    f = fopen(s_pc_path, "rb");
    if (f && fread(head, sizeof head, 1, f) == 1 && head[0] == s_pc_driver) {
        PcBlob b;
        while (fread(&b.hash, 8, 1, f) == 1 && fread(&b.format, 4, 1, f) == 1
               && fread(&b.size, 4, 1, f) == 1 && b.size && b.size < (4u << 20)
               && s_npc < MAX_PROGS) {
            PcBlob *n;
            b.data = malloc(b.size);
            if (!b.data || fread(b.data, b.size, 1, f) != 1) { free(b.data); break; }
            n = (PcBlob *)realloc(s_pc, sizeof *s_pc * (size_t)(s_npc + 1));
            if (!n) { free(b.data); break; }
            s_pc = n;
            s_pc[s_npc++] = b;
        }
        fclose(f);
        fprintf(stderr, "[GLES] %d shader programs from %s\n", s_npc, s_pc_path);
        return;
    }
    if (f) fclose(f);
    f = fopen(s_pc_path, "wb");
    if (!f) { s_pc_on = 0; return; }
    head[0] = s_pc_driver; head[1] = 0;
    fwrite(head, sizeof head, 1, f);
    fclose(f);
}

static GLuint pc_find(uint64_t hash)
{
    int i;
    if (s_pc_on < 0) pc_load();
    for (i = 0; i < s_npc; i++)
        if (s_pc[i].hash == hash) {
            GLuint p = glCreateProgram();
            GLint ok = 0;
            glProgramBinary(p, s_pc[i].format, s_pc[i].data, (GLsizei)s_pc[i].size);
            glGetProgramiv(p, GL_LINK_STATUS, &ok);
            if (ok) return p;
            glDeleteProgram(p);
            return 0;
        }
    return 0;
}

static void pc_store(uint64_t hash, GLuint p)
{
    GLint size = 0;
    GLsizei got = 0;
    GLenum format = 0;
    void *data;
    FILE *f;
    if (s_pc_on <= 0) return;
    glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &size);
    if (size <= 0 || !(data = malloc((size_t)size))) return;
    glGetProgramBinary(p, size, &got, &format, data);
    if (got > 0 && (f = fopen(s_pc_path, "ab")) != NULL) {
        uint32_t h[2];
        h[0] = format; h[1] = (uint32_t)got;
        fwrite(&hash, 8, 1, f);
        fwrite(h, sizeof h, 1, f);
        fwrite(data, (size_t)got, 1, f);
        fclose(f);
    }
    free(data);
}

static void prog_build(Prog *p, const Nv2aCombiner *rc, const Nv2aProgramBatch *pb,
                       const uint32_t *bump_input)
{
    static GlslText vs, fs;
    static const char *const names[4] = { "u_t0", "u_t1", "u_t2", "u_t3" };
    const ProgKey *k = &p->key;
    double t0 = now_ms();
    uint64_t h;
    int i;

    p->state = -1;
    memset(&p->lk, 0, sizeof p->lk);
    glsl_link_from_rc(rc, k->bound, &p->lk);
    p->lk.fog_mode = k->fog_mode;
    p->lk.color_attrs = k->color_attrs;
    p->lk.packed_attrs = k->packed_attrs;
    if (pb) {
        if (!glsl_vertex(&vs, pb->program, pb->start, NV2A_VSH_SLOTS, &p->lk, &p->k)) {
            fprintf(stderr, "[GLES] vertex program at %u stays on the CPU\n", pb->start);
            return;
        }
    } else {
        glsl_vertex_plain(&vs, &p->lk);
    }
    if (!glsl_fragment(&fs, rc, k->bound, k->clip, bump_input, k->alpha, &p->lk)) return;
    h = hash_bytes((const uint8_t *)vs.s, vs.n) * 31 ^ hash_bytes((const uint8_t *)fs.s, fs.n);
    p->id = pc_find(h);
    if (!p->id) {
        p->id = link_program(vs.s, fs.s);
        if (p->id) pc_store(h, p->id);
    }
    if (!p->id || getenv("VEXX_GLSL_DUMP"))
        fprintf(stderr, "[GLES] program %d:\n%s\n----\n%s\n", s_nprogs, vs.s, fs.s);
    if (!p->id) return;
#define LOC(n) p->n = glGetUniformLocation(p->id, #n)
    LOC(u_vp); LOC(u_fog); LOC(u_aa); LOC(u_c0); LOC(u_c1); LOC(u_fc0); LOC(u_fc1);
    LOC(u_fogc); LOC(u_aref); LOC(u_uvs); LOC(u_bmat); LOC(u_bord);
#undef LOC
    for (i = 0; i < p->k.n; i++) {
        char n[16];
        snprintf(n, sizeof n, "u_c[%d]", i);
        p->u_c[i] = glGetUniformLocation(p->id, n);
    }
    glUseProgram(p->id);
    s_cur_prog = NULL;
    for (i = 0; i < 4; i++) {
        GLint u = glGetUniformLocation(p->id, names[i]);
        if (u >= 0) glUniform1i(u, i);
    }
    p->state = 1;
    s_st.programs++;
    s_st.build_ms += now_ms() - t0;
}

static Prog *prog_for(const ProgKey *key, const Nv2aCombiner *rc, const Nv2aProgramBatch *pb,
                      const uint32_t *bump_input)
{
    static Prog *last;
    uint64_t h;
    uint32_t i;
    Prog *p;

    if (last && !memcmp(&last->key, key, sizeof *key)) return last;
    h = hash_bytes((const uint8_t *)key, sizeof *key);
    for (i = (uint32_t)(h ^ (h >> 32)) & 2047; s_prog_slot[i]; i = (i + 1) & 2047) {
        p = s_progs[s_prog_slot[i] - 1];
        if (p->hash == h && !memcmp(&p->key, key, sizeof *key)) return last = p;
    }
    if (s_nprogs == MAX_PROGS) {         /* never seen: start over */
        int j;
        for (j = 0; j < s_nprogs; j++) {
            if (s_progs[j]->id) glDeleteProgram(s_progs[j]->id);
            free(s_progs[j]);
        }
        memset(s_prog_slot, 0, sizeof s_prog_slot);
        s_nprogs = 0;
        s_cur_prog = last = NULL;
        i = (uint32_t)(h ^ (h >> 32)) & 2047;
    }
    p = (Prog *)calloc(1, sizeof *p);
    if (!p) return NULL;
    p->key = *key;
    p->hash = h;
    s_progs[s_nprogs++] = p;
    s_prog_slot[i] = (uint16_t)s_nprogs;
    prog_build(p, rc, pb, bump_input);
    return last = p;
}

/* ---- vertex and index memory ----------------------------------------------
 * Two buffers written front to back. A full one is orphaned, so the driver
 * never waits for draws that still read the earlier part. */
typedef struct {
    GLuint   buf;
    GLenum   target;
    size_t   cap, pos;
    uint8_t *copy;               /* vertex_upload=safe: filled here, then */
    size_t   copy_cap, pending;  /* handed to GL whole */
} Ring;
static Ring s_vring = { 0, GL_ARRAY_BUFFER, 0, 0, NULL, 0, 0 };
static Ring s_iring = { 0, GL_ELEMENT_ARRAY_BUFFER, 0, 0, NULL, 0, 0 };

static int rings_init(void)
{
    s_vring.cap = 4u << 20;
    s_iring.cap = 1u << 20;
    glGenBuffers(1, &s_vring.buf);
    glGenBuffers(1, &s_iring.buf);
    glBindBuffer(GL_ARRAY_BUFFER, s_vring.buf);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)s_vring.cap, NULL, GL_STREAM_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_iring.buf);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)s_iring.cap, NULL, GL_STREAM_DRAW);
    return s_vring.buf && s_iring.buf;
}

static void *ring_map(Ring *r, size_t n, size_t *at)
{
    n = (n + 15) & ~(size_t)15;
    if (s_safe_upload) {
        if (n > r->copy_cap) {
            uint8_t *p = realloc(r->copy, n);
            if (!p) return NULL;
            r->copy = p;
            r->copy_cap = n;
        }
        r->pending = n;
        r->pos = r->cap;         /* back to fast: starts a new buffer */
        *at = 0;
        return r->copy;
    }
    r->pending = 0;
    if (r->pos + n > r->cap) {
        if (n > r->cap) r->cap = n + n / 2;
        glBufferData(r->target, (GLsizeiptr)r->cap, NULL, GL_STREAM_DRAW);
        r->pos = 0;
    }
    *at = r->pos;
    r->pos += n;
    return glMapBufferRange(r->target, (GLintptr)*at, (GLsizeiptr)n,
                            GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
}

/* After writing what ring_map returned. */
static void ring_unmap(Ring *r)
{
    if (r->pending) glBufferData(r->target, (GLsizeiptr)r->pending, r->copy, GL_STREAM_DRAW);
    else glUnmapBuffer(r->target);
    r->pending = 0;
}

/* ---- attributes ------------------------------------------------------------ */
static uint32_t s_arrays;                /* enabled arrays */
static float    s_attr_val[16][4];
static uint32_t s_attr_known;            /* s_attr_val is what GL holds */

static void attr_arrays(uint32_t used, uint32_t arrays)
{
    uint32_t a, d = (s_arrays ^ arrays) & (used | s_arrays);
    for (a = 0; d; a++, d >>= 1)
        if (d & 1) {
            if ((arrays >> a) & 1) glEnableVertexAttribArray(a);
            else glDisableVertexAttribArray(a);
        }
    s_arrays = arrays;
}

static void attr_value(uint32_t a, const float *v)
{
    if (((s_attr_known >> a) & 1) && !memcmp(s_attr_val[a], v, 16)) return;
    glVertexAttrib4fv(a, v);
    memcpy(s_attr_val[a], v, 16);
    s_attr_known |= 1u << a;
}

/* ---- stages --------------------------------------------------------------- */
typedef struct {
    GLuint tex, samp;
    float  sx, sy, border;
} StageTex;

/* A copy of the target being drawn, for a batch that samples it. */
static GLuint target_copy(Target *t)
{
    static GLuint tex, fbo;
    static uint32_t w, h;
    if (w != t->rw || h != t->rh) {
        if (fbo) glDeleteFramebuffers(1, &fbo);
        if (tex) delete_tex(&tex);
        w = t->rw; h = t->rh;
        tex = make_color_tex(w, h);
        fbo = make_fbo(tex);
        if (!fbo) { w = h = 0; return 0; }
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, t->fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
    if (s_rs.scissor || !s_rs.valid) { glDisable(GL_SCISSOR_TEST); s_rs.scissor = 0; }
    glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    s_rs.fbo = 0;
    s_st.copies++;
    return tex;
}

/* What a stage samples and the factor that normalises its coordinates; the
 * FS_* bits it adds to `bound`. 0: nothing to sample (it then reads white). */
static uint32_t stage_texture(const Nv2aTexture *t, const Nv2aSurface *s, int st, int bump,
                              uint32_t shadow_func, StageTex *o)
{
    float tw = t->linear ? 1.0f : (float)t->width, th = t->linear ? 1.0f : (float)t->height;
    uint32_t bits = 1u << st;
    Target *rt;

    if (t->color >= 0x2A && t->color <= 0x31) {       /* a shadow map */
        Depth *d = depth_as_texture(t);
        if (!d) return 0;
        o->tex = d->rb;
        o->samp = shadow_sampler(shadow_func);
        o->sx = tw / (float)d->gw;
        o->sy = th / (float)d->gh;
        o->border = (float)(t->color == 0x2C || t->color == 0x30 ? t->border & 0xFFFF
                                                                 : t->border >> 8) / Z24_MAX;
        bits |= FS_SHADOW(st) | (shadow_func & 7) << 20;
        if (t->border_color && t->addr_u == 4) bits |= FS_BORDER_U(st);
        if (t->border_color && t->addr_v == 4) bits |= FS_BORDER_V(st);
        return bits;
    }
    if (t->addr_u == 4) bits |= FS_BORDER_U(st);
    if (t->addr_v == 4) bits |= FS_BORDER_V(st);
    rt = target_as_texture(t);
    if (rt) {
        o->tex = rt->va == s->color_va ? target_copy(rt) : rt->tex;
        if (!o->tex) return 0;
        o->samp = sampler(t->addr_u, t->addr_v, 0);
        o->sx = tw / (float)rt->w;
        o->sy = th / (float)rt->h;
        s_st.rt_direct++;
        return bits;
    }
    {
        TexEntry *e = texture_for(t, bump);
        if (!e) return 0;
        o->tex = e->tex;
        o->samp = sampler(t->addr_u, t->addr_v, e->levels > 1);
        o->sx = tw / (float)t->width;
        o->sy = th / (float)t->height;
        if (bump) bits |= FS_BUMP(st);
        return bits;
    }
}

/* Stage 0 texel * diffuse, for batches without combiner state. */
static const Nv2aCombiner k_plain_rc = {
    { 0x08040000 }, { 0x18140000 }, { 0xC0 }, { 0xC0 }, { 0 }, { 0 }, 0, 0, 0, 0, 1, 1
};

/* ---- a draw ---------------------------------------------------------------- */

static int cover_sheet(const Nv2aSurface *s, const Nv2aBatch *b, uint32_t n, float k)
{
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, r0 = 1e9f, r1 = -1e9f;
    float w = (float)s->width, h = (float)s->height;
    uint32_t i;
    if (n < 4 || n > 6 || !b->state->blend_enable || b->state->depth_write) return 0;
    for (i = 0; i < n; i++) {
        const Nv2aVertex *v = &b->vertices[i];
        if (v->x < x0) x0 = v->x;
        if (v->x > x1) x1 = v->x;
        if (v->y < y0) y0 = v->y;
        if (v->y > y1) y1 = v->y;
        if (v->rhw < r0) r0 = v->rhw;
        if (v->rhw > r1) r1 = v->rhw;
    }
    if (r0 <= 0.0f || r0 == 1.0f || r1 - r0 > r0 * 0.001f) return 0;
    if (y0 > 1.0f || y1 < h - 1.0f || (x0 <= 0.0f && x1 >= w)) return 0;
    return w * 0.5f + (x0 - w * 0.5f) * k <= 0.0f && w * 0.5f + (x1 - w * 0.5f) * k >= w;
}

/* The game's flat pictures on a 16:9 view: see flat_squeeze() in the Direct3D
 * back end, which this follows. */
static float flat_squeeze(const Nv2aSurface *s, const Nv2aBatch *b)
{
    float k = vexx_view_widen();
    uint32_t i, n = b->indices ? b->vertex_count : b->count;
    if (k == 1.0f || s->width < 640u * (s->aa_sx ? s->aa_sx : 1u)) return 1.0f;
    if (cover_sheet(s, b, n, k)) return k;
    if (b->state->depth_test_enable) return 1.0f;
    for (i = 0; i < n; i++)
        if (b->vertices[i].rhw != 1.0f) return 1.0f;
    return 1.0f / k;
}

typedef struct {
    Prog    *p;
    StageTex tex[4];
    Target  *t;
    int      have_depth;
} Draw;

static void uniform_rgba(GLint u, uint32_t c, uint32_t *have)
{
    if (*have == c) return;
    *have = c;
    if (u >= 0)
        glUniform4f(u, ((c >> 16) & 0xFF) / 255.0f, ((c >> 8) & 0xFF) / 255.0f,
                    (c & 0xFF) / 255.0f, (c >> 24) / 255.0f);
}

static void uniform_factors(GLint u, const uint32_t *c, uint32_t *have)
{
    float f[8][4];
    int i;
    if (!memcmp(have, c, 32)) return;
    memcpy(have, c, 32);
    if (u < 0) return;
    for (i = 0; i < 8; i++) nv2a_rc_unpack(c[i], f[i]);
    glUniform4fv(u, 8, f[0]);
}

/* Textures, program, target, state and uniforms. 1: ready to draw. 0: the
 * vertex program cannot run here. -1: nothing to draw. */
static int draw_begin(const Nv2aSurface *s, const Nv2aBatch *b, const Nv2aProgramBatch *pb,
                      uint64_t vp, uint32_t color_attrs, uint32_t packed_attrs, Draw *d)
{
    const Nv2aCombiner *rc = b->rc ? b->rc : &k_plain_rc;
    const Nv2aRenderState *r = b->state;
    uint32_t bound = 0, bumps = 0, n, i;
    const Nv2aTexture *stex[4];
    ProgKey key;
    Prog *p;
    float v[4], uvs[4][4];
    int st;

    memset(d, 0, sizeof *d);
    memset(&key, 0, sizeof key);
    for (st = 0; st < 4; st++) {
        uint32_t mode = (rc->stage_program >> (st * 5)) & 0x1F;
        stex[st] = b->rc ? b->stage_tex[st] : st ? NULL : b->texture;
        if (mode == 5) key.clip = b->clip_plane_mode;
        if (mode == 6 || mode == 7) {
            key.bump |= (b->bump_input[st] & 0xF) << (st * 4);
            if (st && b->bump_input[st] < (uint32_t)st) bumps |= 1u << b->bump_input[st];
        }
    }
    for (st = 0; st < 4; st++)           /* before binding: may read a target back */
        if (stex[st])
            bound |= stage_texture(stex[st], s, st, (int)((bumps >> st) & 1u), b->shadow_func, &d->tex[st]);
    if (!b->rc && !pb && (bound & 1u)) { /* Nv2aVertex.u, v are texels */
        d->tex[0].sx /= stex[0]->linear ? 1.0f : (float)stex[0]->width;
        d->tex[0].sy /= stex[0]->linear ? 1.0f : (float)stex[0]->height;
    }

    key.vp = vp;
    key.color_attrs = color_attrs;
    key.packed_attrs = packed_attrs;
    key.fog_mode = pb ? pb->fog_mode : 0;
    key.bound = bound;
    key.alpha = r->alpha_test_enable && r->alpha_func != 0x207 ? r->alpha_func : 0;
    n = rc->control & 0xFF;
    if (n > 8) n = 8;
    key.rc[0] = rc->control; key.rc[1] = rc->stage_program;
    key.rc[2] = rc->final0;  key.rc[3] = rc->final1;
    for (i = 0; i < n; i++) {
        key.rc[4 + i * 4] = rc->color_icw[i]; key.rc[5 + i * 4] = rc->alpha_icw[i];
        key.rc[6 + i * 4] = rc->color_ocw[i]; key.rc[7 + i * 4] = rc->alpha_ocw[i];
    }
    p = d->p = prog_for(&key, rc, pb, b->bump_input);
    if (!p || p->state != 1) return pb ? 0 : -1;

    d->t = bind_target(s, r, &d->have_depth);
    if (!d->t) return -1;
    apply_state(r, d->t, d->have_depth);

    if (s_cur_prog != p) {
        if (!s_cur_prog) glBindVertexArray(s_vao);
        glUseProgram(p->id);
        s_cur_prog = p;
    }
    for (st = 0; st < 4; st++)
        if (bound & (1u << st)) {
            bind_tex(st, d->tex[st].tex);
            bind_samp(st, d->tex[st].samp);
        }

    v[0] = 2.0f / (float)d->t->w; v[1] = 2.0f / (float)d->t->h;
    v[2] = 1.0f / Z24_MAX;        v[3] = s_squeeze;
    if (memcmp(p->vp, v, 16)) { memcpy(p->vp, v, 16); glUniform4fv(p->u_vp, 1, v); }
    if (n) {
        uniform_factors(p->u_c0, rc->factor0, p->f0);
        uniform_factors(p->u_c1, rc->factor1, p->f1);
    }
    uniform_rgba(p->u_fc0, rc->final_c0, &p->fc0);
    uniform_rgba(p->u_fc1, rc->final_c1, &p->fc1);
    uniform_rgba(p->u_fogc, b->fog_color, &p->fogc);
    if (key.alpha && p->aref != (r->alpha_ref & 0xFF)) {
        p->aref = r->alpha_ref & 0xFF;
        glUniform1f(p->u_aref, (float)p->aref / 255.0f);
    }
    if (bound) {
        memset(uvs, 0, sizeof uvs);
        for (st = 0; st < 4; st++) {
            uvs[st][0] = d->tex[st].sx; uvs[st][1] = d->tex[st].sy;
            if (key.bump) { uvs[st][2] = b->bump_lum[st][0]; uvs[st][3] = b->bump_lum[st][1]; }
            v[st] = d->tex[st].border;
        }
        if (memcmp(p->uvs, uvs, sizeof uvs)) {
            memcpy(p->uvs, uvs, sizeof uvs);
            if (p->u_uvs >= 0) glUniform4fv(p->u_uvs, 4, uvs[0]);
        }
        if (p->u_bord >= 0 && memcmp(p->bord, v, 16)) { memcpy(p->bord, v, 16); glUniform4fv(p->u_bord, 1, v); }
        if (p->u_bmat >= 0 && memcmp(p->bmat, b->bump_mat, sizeof p->bmat)) {
            memcpy(p->bmat, b->bump_mat, sizeof p->bmat);
            glUniform4fv(p->u_bmat, 4, p->bmat[0]);
        }
    }
    return 1;
}

static void draw_end(Draw *d, uint32_t tris)
{
    d->t->dirty = 1;
    d->t->drawn_frame = s_frame;
    s_st.draws++;
    s_st.tris += tris;
}

/* The batch as vertices the executor transformed. */
static void be_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    uint32_t nv = b->indices ? b->vertex_count : b->count, i;
    size_t at, iat = 0;
    Draw d;
    void *m;

    if (!b->count || !device_init()) return;
    pump_maybe();
    s_squeeze = flat_squeeze(s, b);
    if (draw_begin(s, b, NULL, 0, 0, 0, &d) != 1) return;
    m = ring_map(&s_vring, (size_t)nv * sizeof(Nv2aVertex), &at);
    if (!m) return;
    memcpy(m, b->vertices, (size_t)nv * sizeof(Nv2aVertex));
    ring_unmap(&s_vring);
    if (b->indices) {
        m = ring_map(&s_iring, (size_t)b->count * (nv <= 65536 ? 2 : 4), &iat);
        if (!m) return;
        if (nv <= 65536) for (i = 0; i < b->count; i++) ((uint16_t *)m)[i] = (uint16_t)b->indices[i];
        else memcpy(m, b->indices, (size_t)b->count * 4);
        ring_unmap(&s_iring);
    }
#define VX(a, n, ty, norm, f) \
    glVertexAttribPointer(a, n, ty, norm, sizeof(Nv2aVertex), (void *)(at + offsetof(Nv2aVertex, f)))
    VX(0, 4, GL_FLOAT, GL_FALSE, x);
    VX(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, diffuse);
    VX(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, specular);
    VX(3, 1, GL_FLOAT, GL_FALSE, fog);
    if (b->rc) {
        for (i = 0; i < 4; i++) VX(4 + i, 4, GL_FLOAT, GL_FALSE, tc[i]);
    } else {
        VX(4, 2, GL_FLOAT, GL_FALSE, u);
    }
#undef VX
    attr_arrays(0xFF, b->rc ? 0xFFu : 0x1Fu);
    if (b->indices)
        glDrawElements(GL_TRIANGLES, (GLsizei)b->count, nv <= 65536 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT,
                       (void *)iat);
    else
        glDrawArrays(GL_TRIANGLES, 0, (GLsizei)b->count);
    draw_end(&d, b->count / 3);
    s_st.cpu_draws++;
}

static uint32_t attr_bytes(const Nv2aAttribute *a)
{
    switch (a->type) {
    case 0: case 6: return 4;
    case 1: case 5: return 2 * a->size;
    case 4:         return a->size;
    default:        return 4 * a->size;
    }
}

/* Vertex numbers of the triangles (quads, and anything else GL ES lacks, as a
 * list). Returns how many; `out` NULL only counts. */
static uint32_t quad_indices(const Nv2aProgramBatch *b, uint16_t *o16, uint32_t *o32)
{
    uint32_t i, n = 0, step = b->prim == 8 ? 4 : 2, lo = b->min_index, k;
    if (!o16 && !o32) return b->count < 4 ? 0 : b->prim == 8 ? b->count / 4 * 6 : (b->count / 2 - 1) * 6;
    for (i = 0; i + 3 < b->count; i += step) {
        static const uint8_t q[2][6] = { { 0, 1, 2, 0, 2, 3 }, { 0, 1, 3, 0, 3, 2 } };
        for (k = 0; k < 6; k++, n++) {
            uint32_t v = b->idx[i + q[step == 2][k]] - lo;
            if (o16) o16[n] = (uint16_t)v; else o32[n] = v;
        }
    }
    return n;
}

static int be_draw_program(const Nv2aSurface *s, const Nv2aProgramBatch *pb)
{
    static struct { uint32_t serial, start; uint64_t hash; } cur;
    static const uint8_t *g_lo[16], *g_hi[16];
    uint32_t color = 0, packed = 0, arrays = 0, a, used, range, ngroup = 0, group[16], i, count, tris;
    const Nv2aRenderState *r = pb->batch->state;
    float widen;
    size_t total = 0, at = 0, iat = 0, goff[16];
    GLenum mode;
    int indexed, wide, ok;
    uint8_t *m;
    Draw d;
    Prog *p;

    if (!device_init()) return 0;
    if (pb->count < 3 || pb->prim < 5 || pb->prim > 10) return 1;     /* nothing the executor would draw */
    range = pb->max_index - pb->min_index + 1;
    if (range > (1u << 20) || range > pb->count * 64 + 4096) return 0;
    widen = vexx_view_widen();
    s_squeeze = 1.0f;
    if (widen != 1.0f && s->width >= 640u * (s->aa_sx ? s->aa_sx : 1u)) {
        /* Scissored text and the pause screen's sheet need their corners. */
        if (r->scissor_enable || (pb->count <= 6 && r->blend_enable && !r->depth_write)) return 0;
        if (!r->depth_test_enable) s_squeeze = 1.0f / widen;
    }
    pump_maybe();

    if (cur.serial != pb->program_serial || cur.start != pb->start || !cur.hash) {
        uint32_t n = vp_length(pb->program, pb->start, NV2A_VSH_SLOTS);
        if (!n) return 0;
        cur.serial = pb->program_serial; cur.start = pb->start;
        cur.hash = hash_bytes((const uint8_t *)pb->program[pb->start], (size_t)n * 16) | 1;
    }
    for (a = 0; a < 16; a++) {
        const Nv2aAttribute *at_ = &pb->attr[a];
        if (!at_->base) continue;
        if (at_->type > 6 || at_->type == 3) return 0;
        arrays |= 1u << a;
        if (at_->type == 0) color |= 1u << a;
        if (at_->type == 6) packed |= 1u << a;
    }
    ok = draw_begin(s, pb->batch, pb, cur.hash, color, packed, &d);
    if (ok != 1) return ok != 0;
    p = d.p;
    used = p->lk.used_attrs;
    arrays &= used;

    /* Attributes that share a vertex are copied as one block. */
    for (a = 0; a < 16; a++) {
        const Nv2aAttribute *q = &pb->attr[a];
        const uint8_t *lo, *hi;
        if (!((arrays >> a) & 1)) continue;
        lo = q->base; hi = q->base + attr_bytes(q);
        for (i = 0; i < ngroup; i++) {
            const uint8_t *l = lo < g_lo[i] ? lo : g_lo[i], *h = hi > g_hi[i] ? hi : g_hi[i];
            if (goff[i] == q->stride && (size_t)(h - l) <= q->stride) { g_lo[i] = l; g_hi[i] = h; break; }
        }
        if (i == ngroup) { g_lo[i] = lo; g_hi[i] = hi; goff[i] = q->stride; ngroup++; }
        group[a] = i;
    }
    {
        size_t bytes[16], stride;
        for (i = 0; i < ngroup; i++) {
            stride = goff[i];
            bytes[i] = (size_t)(range - 1) * stride + (size_t)(g_hi[i] - g_lo[i]);
            goff[i] = total;
            total += (bytes[i] + 15) & ~(size_t)15;
            g_lo[i] += (size_t)pb->min_index * stride;
        }
        if (total) {
            m = (uint8_t *)ring_map(&s_vring, total, &at);
            if (!m) return 1;
            for (i = 0; i < ngroup; i++) memcpy(m + goff[i], g_lo[i], bytes[i]);
            ring_unmap(&s_vring);
        }
    }
    attr_arrays(used, arrays);
    for (a = 0; a < 16; a++) {
        static const GLenum k_type[7] = { GL_UNSIGNED_BYTE, GL_SHORT, GL_FLOAT, 0, GL_UNSIGNED_BYTE,
                                          GL_SHORT, GL_UNSIGNED_INT };
        const Nv2aAttribute *q = &pb->attr[a];
        void *off;
        if (!((used >> a) & 1)) continue;
        if (!((arrays >> a) & 1)) { attr_value(a, q->value); continue; }
        off = (void *)(at + goff[group[a]]
                       + (size_t)(q->base + (size_t)pb->min_index * q->stride - g_lo[group[a]]));
        s_attr_known &= ~(1u << a);
        if (q->type == 6) glVertexAttribIPointer(a, 1, GL_UNSIGNED_INT, (GLsizei)q->stride, off);
        else glVertexAttribPointer(a, q->type == 0 ? 4 : (GLint)q->size, k_type[q->type],
                                   q->type == 2 || q->type == 5 ? GL_FALSE : GL_TRUE, (GLsizei)q->stride, off);
    }

    /* constants: only what changed since this program last drew */
    {
        int lo = -1, hi = -1, n = p->k.n, j;
        for (j = 0; j < n; j++) {
            const float *c = pb->constants[p->k.relative ? j : p->k.index[j]];
            if (!memcmp(p->c[j], c, 16)) continue;
            memcpy(p->c[j], c, 16);
            if (p->u_c[j] < 0) continue;
            if (lo >= 0 && j - hi > 4) {         /* a gap: send what there is */
                glUniform4fv(p->u_c[lo], hi - lo + 1, p->c[lo]);
                lo = -1;
            }
            if (lo < 0) lo = j;
            hi = j;
        }
        if (lo >= 0) glUniform4fv(p->u_c[lo], hi - lo + 1, p->c[lo]);
    }
    if (p->aa[0] != pb->aa_sx || p->aa[1] != pb->aa_sy) {
        p->aa[0] = pb->aa_sx; p->aa[1] = pb->aa_sy;
        glUniform2fv(p->u_aa, 1, p->aa);
    }
    if (p->u_fog >= 0 && (p->fog[0] != pb->fog_param[0] || p->fog[1] != pb->fog_param[1])) {
        p->fog[0] = pb->fog_param[0]; p->fog[1] = pb->fog_param[1];
        glUniform2fv(p->u_fog, 1, p->fog);
    }

    wide = range > 65535;                /* 0xFFFF is a restart index in some drivers */
    indexed = 1;
    count = pb->count;
    switch (pb->prim) {
    case 5:  mode = GL_TRIANGLES; count -= count % 3; tris = count / 3; indexed = !pb->in_order; break;
    case 6:  mode = GL_TRIANGLE_STRIP; tris = count - 2; indexed = !pb->in_order; break;
    case 7: case 10: mode = GL_TRIANGLE_FAN; tris = count - 2; indexed = !pb->in_order; break;
    default: mode = GL_TRIANGLES; count = quad_indices(pb, NULL, NULL); tris = count / 3; break;
    }
    if (count) {
        if (indexed) {
            void *im = ring_map(&s_iring, (size_t)count * (wide ? 4 : 2), &iat);
            if (!im) return 1;
            if (pb->prim == 8 || pb->prim == 9) {
                quad_indices(pb, wide ? NULL : (uint16_t *)im, wide ? (uint32_t *)im : NULL);
            } else if (wide) {
                for (i = 0; i < count; i++) ((uint32_t *)im)[i] = pb->idx[i] - pb->min_index;
            } else {
                for (i = 0; i < count; i++) ((uint16_t *)im)[i] = (uint16_t)(pb->idx[i] - pb->min_index);
            }
            ring_unmap(&s_iring);
            glDrawElements(mode, (GLsizei)count, wide ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, (void *)iat);
        } else {
            glDrawArrays(mode, 0, (GLsizei)count);
        }
        draw_end(&d, tris);
    }
    return 1;
}

#if defined(_WIN32)
volatile LONG vexx_flip_count;           /* main.c's stall reporter */
#else
volatile long vexx_flip_count;           /* the level tour's frame rates */
#endif

static void be_flip(void)
{
    double now;

#if defined(_WIN32)
    InterlockedIncrement(&vexx_flip_count);
#else
    vexx_flip_count++;                   /* this thread only */
#endif
    if (!s_ready) return;
    pump();
    present();
    s_st.flips++;
    s_frame++;

    now = now_ms();
    if (now - s_st.last_report >= 10000.0) {
        double secs = (now - s_st.last_report) / 1000.0;
        fprintf(stderr, "[GLES] %.1f flips/s | draws %llu (%llu on the CPU) tris %llu clears %llu | "
                        "tex decodes %llu (%.1f ms) uploads %llu | readbacks %llu (%.1f ms) | rt-direct %llu | "
                        "textures %zu MB (%llu evicted) | programs %llu (%.0f ms) | rss %ld MB\n",
                s_st.flips / secs, (unsigned long long)s_st.draws, (unsigned long long)s_st.cpu_draws,
                (unsigned long long)s_st.tris, (unsigned long long)s_st.clears,
                (unsigned long long)s_st.decodes, s_st.decode_ms,
                (unsigned long long)s_st.uploads,
                (unsigned long long)s_st.readbacks, s_st.readback_ms,
                (unsigned long long)s_st.rt_direct, s_tex_bytes >> 20,
                (unsigned long long)s_st.evictions, (unsigned long long)s_st.programs, s_st.build_ms, rss_mb());
        memset(&s_st, 0, sizeof s_st);
        s_st.last_report = now;
    }
}

static const Nv2aBackend k_backend = { be_clear, be_draw, be_flip, 1, be_draw_program };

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
    {
        FILE *f = fopen(s_ini, "r");
        if (f) fclose(f);
        else settings_save();            /* first run: write the defaults */
    }
    settings_apply_env();
    xa2_set_volume(s_volume / 100.0f);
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
