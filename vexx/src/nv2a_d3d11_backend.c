/*
 * Vexx: Direct3D 11 render back end for the NV2A pushbuffer executor.
 *
 * Why: with RECOMP_PB_EXEC alone the executor rasterises every pixel on the
 * CPU. RECOMP_PROFILE showed the game thread spending ~88% of its time in
 * D3D's kickoff spin (0x00191BD0) waiting for that rasteriser -- 2-3 fps on a
 * ThinkPad T430. This hands the already-decoded work to the GPU instead
 * (xboxrecomp/src/kernel/nv2a_backend.h): the executor still walks the
 * pushbuffer, runs vertex programs and clips, and calls clear/draw/flip here
 * with triangles in surface pixels.
 *
 * Design:
 *   - Offscreen only. Each guest colour surface gets a D3D11 render target;
 *     dirty targets are copied back into guest memory at every flip (and
 *     before a draw samples one as a texture). The toolkit's framebuffer
 *     window (RECOMP_FB_WINDOW) keeps showing guest memory exactly as before,
 *     so its keyboard input, scaling and fullscreen keep working.
 *   - Depth is the title's raw window z (Z24: 0..16777215) normalised by a
 *     fixed 2^24-1 -- never rescaled per draw (see pushbuffer-executor.md,
 *     "Window z is compared as it is").
 *   - Culling is off by default, matching the CPU rasteriser (which does not
 *     cull). VEXX_GPU_CULL=1 culls per triangle from projected positions.
 *   - Textures are decoded with nv2a_backend_decode_texture and cached per
 *     (address, size, format); a cached texture is re-decoded at most once per
 *     frame and re-uploaded only when its contents changed (FMV frames do).
 *   - Transformed batches run through their register combiners with all four
 *     texture stages (see "register combiners" below). Pre-transformed ones
 *     are stage 0 * diffuse. Not modelled: bump-env and dot-product texture
 *     modes, cube maps (sampled as 2D) and depth textures (read as white).
 *
 * All callbacks arrive on the NV2A poll thread, one at a time, so nothing
 * here locks. Off with VEXX_GPU=cpu (the CPU rasteriser comes back).
 *
 * Port window and settings (default; VEXX_WINDOW=toolkit uses the toolkit's
 * framebuffer window instead, with a readback every flip):
 *   - the back end owns the game window: a D3D11 swap chain that presents
 *     the frame straight from the GPU, so it can be rendered above 640x480;
 *     keys and mouse buttons go to the toolkit's key table exactly as the
 *     toolkit window sent them (xbox_InputKeySet and friends);
 *   - F10 opens a settings overlay; F11 / Alt+Enter toggle fullscreen;
 *   - settings persist in vexx_settings.ini beside the exe: resolution
 *     scale, texture filtering, vsync, frame cap, fullscreen, window size,
 *     aspect ratio.
 */
#if defined(_WIN32)

#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <xinput.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")

#include "../../xboxrecomp/src/kernel/nv2a_backend.h"
#include "../../xboxrecomp/src/input/input_map.h"       /* control names, binding text */
#include "../../xboxrecomp/src/d3d/d3d8_swizzle.h"   /* xbox_swizzle_masks, swizzle_deposit, DXT sizes */

extern ptrdiff_t xbox_GetMemoryOffset(void);
extern void     xbox_HostPauseSet(int on);      /* stops the game's clocks; kernel_hal.c */
extern uint32_t xbox_FileQuietMs(void);         /* since the game last changed a file */

#define Z24_MAX 16777215.0f

/* ---- device ------------------------------------------------------------ */

static ID3D11Device          *s_dev;
static ID3D11DeviceContext   *s_ctx;
static ID3D11VertexShader    *s_vs;
static ID3D11PixelShader     *s_ps;
static ID3D11InputLayout     *s_layout;
static ID3D11Buffer          *s_cb;
static ID3D11Buffer          *s_vb;
static UINT                   s_vb_cap;          /* vertices */
static ID3D11RasterizerState *s_rs;
static ID3D11RasterizerState *s_rs_scissor;      /* s_rs with the scissor test on */
static int                    s_scissor;         /* VEXX_GPU_SCISSOR (default on) */
static int                    s_failed;         /* setup failed: draw nothing */
static int                    s_ready;           /* device, shaders and states all built */
static int                    s_cull;            /* VEXX_GPU_CULL */
static int                    s_point;           /* VEXX_GPU_FILTER=point */
static const char            *s_vs_target, *s_ps_target;   /* shader models */
/* Stage 3 is sampled unless VEXX_GPU_RC_T3=0 (F9 toggles). Formerly it read as white. Sampled, it turns the level
 * geometry black in the first level (the world programs scale their lighting
 * by it); why is not known yet -- it may be a light or shadow buffer whose
 * contents this back end gets wrong. White means unshadowed. */
static int                 s_rc_stage3;
static int                 s_rc_off;    /* F8: compare with stage 0 * diffuse */

typedef struct {
    float    pos[4];
    uint32_t color;       /* 0xAARRGGBB == B8G8R8A8 in memory */
    float    uv[2];
} GpuVertex;

typedef struct {
    uint32_t alpha_test, alpha_func, textured, pad0;
    float    alpha_ref, pad1, pad2, pad3;
} PsConsts;

/* ---- stats ------------------------------------------------------------- */

static struct {
    uint64_t draws, tris, clears, flips, uploads, decodes, readbacks, rt_direct;
    double   decode_ms, readback_ms;
    ULONGLONG last_report;
} s_st;

static LARGE_INTEGER s_qpf;
static uint64_t      s_frame = 1;   /* monotonic flip count; never reset */

static double now_ms(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)s_qpf.QuadPart;
}

/* ---- settings (vexx_settings.ini) -------------------------------------- */

enum { FILT_POINT, FILT_BILINEAR, FILT_ANISO4, FILT_ANISO16, FILT_COUNT };
enum { ASPECT_4_3, ASPECT_STRETCH, ASPECT_16_9, ASPECT_COUNT };

typedef struct {
    int res_scale;      /* 1..4: internal resolution multiplier */
    int filter;         /* FILT_* */
    int vsync;          /* 0/1 */
    int fps_cap;        /* 0 = uncapped, else frames a second */
    int fullscreen;     /* 0/1 (borderless) */
    int window_scale;   /* 1..4: windowed client size = 640x480 * this */
    int aspect;         /* ASPECT_* */
    int msaa;           /* 1 (off), 2, 4 or 8 samples a pixel */
} Settings;

static Settings s_set = { 2, FILT_BILINEAR, 1, 60, 0, 2, ASPECT_4_3, 1 };
static char     s_ini[MAX_PATH];
static char     s_pad_remap[256];   /* [controls] remap, handed to the input layer */
static char     s_pad_invert[64];   /* [controls] invert */
static int      s_rumble = 1;       /* [controls] rumble */

/* [keys]: the keyboard and mouse buttons for each Xbox control, as binding
 * text ("Z", "Space, Mouse1", "none"); [mouse]: mouse camera. Both are handed
 * to the input layer as RECOMP_KEY_* / RECOMP_MKB_* at start. */
static char s_keys[INPUT_CONTROL_COUNT][64];
static char s_key_diag[16] = "round";     /* [keys] diagonal: round | full */
static int  s_mouse_look;                  /* [mouse] look */
static int  s_mouse_sens = 100;            /* [mouse] sensitivity, percent */
static int  s_mouse_invert_y;              /* [mouse] invert_y */
static char s_mouse_toggle[16] = "F7";     /* [mouse] toggle: key that grabs / frees the mouse */

/* [audio]: master volume (percent, applied live) and the speaker layout
 * (stereo, or surround: 5.1 output and the console reporting surround to the
 * game; read at start). */
static int  s_volume = 100;
static int  s_surround;
/* [game]: language of the text and menu pictures; read at start. */
static const char *const k_lang[]      = { "english", "french", "german", "spanish", "italian" };
static const char *const k_lang_name[] = { "English", "French", "German", "Spanish", "Italian" };
enum { LANG_COUNT = 5 };
static int  s_language;
/* [game] background: what the game does while another window has the focus. */
enum { BG_PLAY, BG_MUTE, BG_PAUSE, BG_COUNT };
static const char *const k_bg[]      = { "play", "mute", "pause" };
static const char *const k_bg_name[] = { "Keeps playing", "Sound off", "Pauses" };
static int  s_background = BG_MUTE;
static int  s_first_run;                      /* there was no ini: say how to open the menu */
extern void xa2_set_volume(float volume);     /* xboxrecomp src/apu */

static const char *aspect_name(int a)
{
    return a == ASPECT_STRETCH ? "stretch" : a == ASPECT_16_9 ? "16:9" : "4:3";
}

static int aspect_from_name(const char *s)
{
    return !strcmp(s, "stretch") ? ASPECT_STRETCH : !strcmp(s, "16:9") ? ASPECT_16_9 : ASPECT_4_3;
}

/* Smoke and particle textures (format G8B8). The real look comes from the
 * Xbox register combiners, which this back end does not model, so these two
 * percentages tune it by eye. [effects] in vexx_settings.ini; read at start. */
static int s_smoke_bright  = 55;   /* colour, % of the texture's value */
static int s_smoke_opacity = 35;   /* alpha,  % of the texture's value */

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void settings_path(void)
{
    char *slash;
    if (s_ini[0]) return;
    if (!GetModuleFileNameA(NULL, s_ini, MAX_PATH)) { strcpy(s_ini, "vexx_settings.ini"); return; }
    slash = strrchr(s_ini, '\\');
    if (slash) strcpy(slash + 1, "vexx_settings.ini");
    else strcpy(s_ini, "vexx_settings.ini");
}

/* The map the keyboard has when nothing is set: what the ini starts with. */
static void keys_defaults(char out[INPUT_CONTROL_COUNT][64])
{
    InputBindings b;
    int c;
    xbox_InputKeyboardBindings(&b);
    for (c = 0; c < INPUT_CONTROL_COUNT; c++) {
        if (!xbox_InputMap_BindingsFormat(&b, c, out[c], 64)) out[c][0] = 0;
        if (!out[c][0]) snprintf(out[c], 64, "none");
    }
}

static void keys_load(void)
{
    char def[INPUT_CONTROL_COUNT][64], probe[8];
    int c;
    keys_defaults(def);
    for (c = 0; c < INPUT_CONTROL_COUNT; c++) {
        const char *name = xbox_InputMap_ControlName(c);
        GetPrivateProfileStringA("keys", name, "", s_keys[c], sizeof s_keys[c], s_ini);
        if (!s_keys[c][0]) {   /* missing (or blank): the default, written back so people can find it */
            snprintf(s_keys[c], sizeof s_keys[c], "%s", def[c]);
            WritePrivateProfileStringA("keys", name, s_keys[c], s_ini);
        }
    }
    GetPrivateProfileStringA("keys", "diagonal", "round", s_key_diag, sizeof s_key_diag, s_ini);
    if (GetPrivateProfileStringA("keys", "diagonal", "\x01", probe, sizeof probe, s_ini) == 1 && probe[0] == 1)
        WritePrivateProfileStringA("keys", "diagonal", s_key_diag, s_ini);
    s_mouse_look     = GetPrivateProfileIntA("mouse", "look", 0, s_ini) ? 1 : 0;
    s_mouse_sens     = clampi(GetPrivateProfileIntA("mouse", "sensitivity", 100, s_ini), 5, 1000);
    s_mouse_invert_y = GetPrivateProfileIntA("mouse", "invert_y", 0, s_ini) ? 1 : 0;
    GetPrivateProfileStringA("mouse", "toggle", "F7", s_mouse_toggle, sizeof s_mouse_toggle, s_ini);
    if ((int)GetPrivateProfileIntA("mouse", "sensitivity", -1, s_ini) < 0) {   /* older ini */
        char v[16];
        WritePrivateProfileStringA("mouse", "look", s_mouse_look ? "1" : "0", s_ini);
        snprintf(v, sizeof v, "%d", s_mouse_sens);
        WritePrivateProfileStringA("mouse", "sensitivity", v, s_ini);
        WritePrivateProfileStringA("mouse", "invert_y", s_mouse_invert_y ? "1" : "0", s_ini);
        WritePrivateProfileStringA("mouse", "toggle", s_mouse_toggle, s_ini);
    }
}

static void settings_load(void)
{
    char buf[32];
    settings_path();
    s_first_run = GetFileAttributesA(s_ini) == INVALID_FILE_ATTRIBUTES;
    s_set.res_scale    = clampi(GetPrivateProfileIntA("graphics", "resolution_scale", s_set.res_scale, s_ini), 1, 4);
    GetPrivateProfileStringA("graphics", "texture_filter", "bilinear", buf, sizeof buf, s_ini);
    s_set.filter = !strcmp(buf, "point") ? FILT_POINT : !strcmp(buf, "anisotropic4") ? FILT_ANISO4
                 : !strcmp(buf, "anisotropic16") ? FILT_ANISO16 : FILT_BILINEAR;
    s_set.msaa         = clampi(GetPrivateProfileIntA("graphics", "antialiasing", 0, s_ini), 1, 8);
    s_set.msaa         = s_set.msaa >= 8 ? 8 : s_set.msaa >= 4 ? 4 : s_set.msaa >= 2 ? 2 : 1;
    s_set.vsync        = GetPrivateProfileIntA("graphics", "vsync", s_set.vsync, s_ini) ? 1 : 0;
    s_set.fps_cap      = clampi(GetPrivateProfileIntA("graphics", "fps_cap", s_set.fps_cap, s_ini), 0, 1000);
    s_set.fullscreen   = GetPrivateProfileIntA("display", "fullscreen", s_set.fullscreen, s_ini) ? 1 : 0;
    s_set.window_scale = clampi(GetPrivateProfileIntA("display", "window_scale", s_set.window_scale, s_ini), 1, 4);
    GetPrivateProfileStringA("display", "aspect", "4:3", buf, sizeof buf, s_ini);
    s_set.aspect = aspect_from_name(buf);
    GetPrivateProfileStringA("controls", "remap", "", s_pad_remap, sizeof s_pad_remap, s_ini);
    GetPrivateProfileStringA("controls", "invert", "", s_pad_invert, sizeof s_pad_invert, s_ini);
    s_rumble = GetPrivateProfileIntA("controls", "rumble", 1, s_ini) ? 1 : 0;
    xbox_InputPadRumbleEnable(s_rumble);
    keys_load();
    s_volume = clampi(GetPrivateProfileIntA("audio", "volume", s_volume, s_ini), 0, 100);
    GetPrivateProfileStringA("audio", "output", "stereo", buf, sizeof buf, s_ini);
    s_surround = !strcmp(buf, "surround");
    if ((int)GetPrivateProfileIntA("audio", "volume", -1, s_ini) < 0) {   /* older ini: add the keys */
        char v[16];
        snprintf(v, sizeof v, "%d", s_volume);
        WritePrivateProfileStringA("audio", "volume", v, s_ini);
        WritePrivateProfileStringA("audio", "output", s_surround ? "surround" : "stereo", s_ini);
    }
    GetPrivateProfileStringA("game", "language", "", buf, sizeof buf, s_ini);
    for (s_language = LANG_COUNT - 1; s_language > 0 && _stricmp(buf, k_lang[s_language]); s_language--) {}
    if (!buf[0])                                            /* older ini: add the key */
        WritePrivateProfileStringA("game", "language", k_lang[0], s_ini);
    GetPrivateProfileStringA("game", "background", "", buf, sizeof buf, s_ini);
    for (s_background = BG_COUNT - 1; s_background >= 0 && _stricmp(buf, k_bg[s_background]); s_background--) {}
    if (s_background < 0) s_background = BG_MUTE;
    if (!buf[0])
        WritePrivateProfileStringA("game", "background", k_bg[s_background], s_ini);
    s_smoke_bright  = clampi(GetPrivateProfileIntA("effects", "smoke_brightness", s_smoke_bright, s_ini), 0, 100);
    s_smoke_opacity = clampi(GetPrivateProfileIntA("effects", "smoke_opacity", s_smoke_opacity, s_ini), 0, 100);
    /* GetPrivateProfileIntA returns UINT: a missing key comes back as
     * (UINT)-1, which "< 0" on the unsigned value never caught, so an older
     * ini never got these keys written. */
    if ((int)GetPrivateProfileIntA("effects", "smoke_opacity", -1, s_ini) < 0) {   /* older ini: add the keys */
        char v[16];
        snprintf(v, sizeof v, "%d", s_smoke_bright);  WritePrivateProfileStringA("effects", "smoke_brightness", v, s_ini);
        snprintf(v, sizeof v, "%d", s_smoke_opacity); WritePrivateProfileStringA("effects", "smoke_opacity", v, s_ini);
    }
    {   /* older ini: add the [controls] keys, empty, so people can find them */
        char probe[8];
        if (GetPrivateProfileStringA("controls", "remap", "\x01", probe, sizeof probe, s_ini) == 1 && probe[0] == 1) {
            WritePrivateProfileStringA("controls", "remap", s_pad_remap, s_ini);
            WritePrivateProfileStringA("controls", "invert", s_pad_invert, s_ini);
        }
    }
}

/* Hand the settings that live outside this file to the rest of the runtime.
 * An environment variable that is already set wins, so a launch script can
 * still override the ini. */
static void settings_apply_env(void)
{
    if (s_pad_remap[0] && !getenv("RECOMP_PAD_REMAP"))   _putenv_s("RECOMP_PAD_REMAP", s_pad_remap);
    if (s_pad_invert[0] && !getenv("RECOMP_PAD_INVERT")) _putenv_s("RECOMP_PAD_INVERT", s_pad_invert);
    {
        int c;
        char v[16];
        for (c = 0; c < INPUT_CONTROL_COUNT; c++) {
            char var[48] = "RECOMP_KEY_";
            const char *name = xbox_InputMap_ControlName(c);
            size_t n = strlen(var), i;
            for (i = 0; name[i] && n + 1 < sizeof var; i++) var[n++] = (char)(name[i] >= 'a' && name[i] <= 'z' ? name[i] - 32 : name[i]);
            var[n] = 0;
            if (s_keys[c][0] && !getenv(var)) _putenv_s(var, s_keys[c]);
        }
        if (!getenv("RECOMP_KEY_DIAGONAL")) _putenv_s("RECOMP_KEY_DIAGONAL", s_key_diag);
        if (s_mouse_look && !getenv("RECOMP_MKB")) {
            _putenv_s("RECOMP_MKB", "1");
            _putenv_s("RECOMP_MKB_KEYS", "0");     /* keys and buttons are the [keys] bindings */
            snprintf(v, sizeof v, "%.2f", s_mouse_sens / 100.0);
            if (!getenv("RECOMP_MKB_SENS")) _putenv_s("RECOMP_MKB_SENS", v);
            if (s_mouse_invert_y && !getenv("RECOMP_MKB_INVERT_Y")) _putenv_s("RECOMP_MKB_INVERT_Y", "1");
            if (!getenv("RECOMP_MKB_TOGGLE")) _putenv_s("RECOMP_MKB_TOGGLE", s_mouse_toggle);
        }
    }
    /* The game asks the kernel whether the TV is widescreen. Say yes only
     * when the picture is shown wider than 4:3, or a game that honours the
     * flag would draw 16:9 into a 4:3 box and look squeezed. */
    if (!getenv("RECOMP_VIDEO_WIDESCREEN"))
        _putenv_s("RECOMP_VIDEO_WIDESCREEN", s_set.aspect == ASPECT_4_3 ? "0" : "1");
    /* Read by the audio device (5.1 voice), the DSP stage (speaker bins) and
     * the kernel (the console's audio setting), all at their start. */
    if (s_surround && !getenv("RECOMP_AUDIO_SURROUND"))
        _putenv_s("RECOMP_AUDIO_SURROUND", "1");
    /* Applied in main.c, before the game starts. */
    if (s_language && !getenv("VEXX_LANGUAGE"))
        _putenv_s("VEXX_LANGUAGE", k_lang[s_language]);
}

static void settings_save(void)
{
    static const char *const fnames[FILT_COUNT] = { "point", "bilinear", "anisotropic4", "anisotropic16" };
    char v[16];
    settings_path();
    snprintf(v, sizeof v, "%d", s_set.res_scale);    WritePrivateProfileStringA("graphics", "resolution_scale", v, s_ini);
    WritePrivateProfileStringA("graphics", "texture_filter", fnames[s_set.filter], s_ini);
    WritePrivateProfileStringA("graphics", "antialiasing", s_set.msaa == 8 ? "8" : s_set.msaa == 4 ? "4"
                               : s_set.msaa == 2 ? "2" : "0", s_ini);
    snprintf(v, sizeof v, "%d", s_set.vsync);        WritePrivateProfileStringA("graphics", "vsync", v, s_ini);
    snprintf(v, sizeof v, "%d", s_set.fps_cap);      WritePrivateProfileStringA("graphics", "fps_cap", v, s_ini);
    snprintf(v, sizeof v, "%d", s_set.fullscreen);   WritePrivateProfileStringA("display", "fullscreen", v, s_ini);
    snprintf(v, sizeof v, "%d", s_set.window_scale); WritePrivateProfileStringA("display", "window_scale", v, s_ini);
    WritePrivateProfileStringA("display", "aspect", aspect_name(s_set.aspect), s_ini);
    snprintf(v, sizeof v, "%d", s_volume);        WritePrivateProfileStringA("audio", "volume", v, s_ini);
    WritePrivateProfileStringA("audio", "output", s_surround ? "surround" : "stereo", s_ini);
    WritePrivateProfileStringA("game", "language", k_lang[s_language], s_ini);
    WritePrivateProfileStringA("game", "background", k_bg[s_background], s_ini);
    snprintf(v, sizeof v, "%d", s_smoke_bright);  WritePrivateProfileStringA("effects", "smoke_brightness", v, s_ini);
    snprintf(v, sizeof v, "%d", s_smoke_opacity); WritePrivateProfileStringA("effects", "smoke_opacity", v, s_ini);
    /* remap: target=source pairs, e.g. "a=b,b=a" swaps A and B. Names: a b x y
     * black white left_trigger right_trigger start back left_thumb
     * right_thumb dpad_up dpad_down dpad_left dpad_right.
     * invert: any of left_x left_y right_x right_y. Read at start. */
    WritePrivateProfileStringA("controls", "remap", s_pad_remap, s_ini);
    WritePrivateProfileStringA("controls", "invert", s_pad_invert, s_ini);
    WritePrivateProfileStringA("controls", "rumble", s_rumble ? "1" : "0", s_ini);
}

static int s_port_window;   /* the back end owns the window (else the toolkit's) */

/* ---- shaders ----------------------------------------------------------- */

static const char k_hlsl[] =
"cbuffer C : register(b0) {\n"
"    uint alpha_test; uint alpha_func; uint textured; uint pad0;\n"
"    float alpha_ref; float pad1; float pad2; float pad3;\n"
"};\n"
"Texture2D tex0 : register(t0);\n"
"SamplerState samp0 : register(s0);\n"
"struct VSIn  { float4 pos : POSITION; float4 col : COLOR; float2 uv : TEXCOORD; };\n"
"struct PSIn  { float4 pos : SV_Position; float4 col : COLOR; float2 uv : TEXCOORD; };\n"
"PSIn vs_main(VSIn i) { PSIn o; o.pos = i.pos; o.col = i.col; o.uv = i.uv; return o; }\n"
"float4 ps_main(PSIn i) : SV_Target {\n"
"    float4 c = i.col;\n"
"    if (textured) c *= tex0.Sample(samp0, i.uv);\n"
"    if (alpha_test) {\n"
"        float a = c.a, r = alpha_ref; bool ok;\n"
"        switch (alpha_func) {\n"
"        case 0x200: ok = false; break;\n"
"        case 0x201: ok = a <  r; break;\n"
"        case 0x202: ok = abs(a - r) < (0.5 / 255.0); break;\n"
"        case 0x203: ok = a <= r; break;\n"
"        case 0x204: ok = a >  r; break;\n"
"        case 0x205: ok = abs(a - r) >= (0.5 / 255.0); break;\n"
"        case 0x206: ok = a >= r; break;\n"
"        default:    ok = true; break;\n"
"        }\n"
"        if (!ok) discard;\n"
"    }\n"
"    return c;\n"
"}\n";

/* Full-screen triangle from SV_VertexID: scaling, resolve, present, overlay. */
static const char k_blit_hlsl[] =
"Texture2D t0 : register(t0);\n"
"SamplerState s0 : register(s0);\n"
"struct V { float4 p : SV_Position; float2 uv : TEXCOORD; };\n"
"V vs_blit(uint id : SV_VertexID) {\n"
"    V o; float2 uv = float2((id << 1) & 2, id & 2);\n"
"    o.uv = uv; o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); return o;\n"
"}\n"
"float4 ps_blit(V i) : SV_Target { return t0.Sample(s0, i.uv); }\n";

static ID3D11VertexShader *s_blit_vs;
static ID3D11PixelShader  *s_blit_ps;
static ID3D11SamplerState *s_samp_lin, *s_samp_pt;
static ID3D11BlendState   *s_blend_alpha;

static ID3DBlob *compile_src(const char *src, size_t len, const char *entry, const char *target)
{
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = D3DCompile(src, len, "vexx_gpu", NULL, NULL,
                            entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                            &code, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "[GPU11] shader %s failed (0x%08lX): %s\n", entry,
                (unsigned long)hr,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?");
        if (err) ID3D10Blob_Release(err);
        return NULL;
    }
    if (err) ID3D10Blob_Release(err);
    return code;
}

/* ---- compiled shaders kept between runs ----
 *
 * The compiler takes tens of milliseconds a shader, and it runs when an effect
 * is first drawn: a visible hitch, the same ones again in every session. The
 * results are kept in vexx_shaders.bin beside the settings: a header, then one
 * record after another, found by a hash of the shader's text, entry point and
 * model. A changed generator gives other text, so old records are only unused.
 * A file that makes no sense is started afresh; deleting it is harmless. */
#define SHC_MAGIC 0x31435356u          /* "VSC1" */
#define SHC_MAX   (16u << 20)
typedef struct { uint64_t hash; uint32_t len, sum; } ShcRecord;
static uint8_t *s_shc;                 /* the file as it was at the start */
static size_t   s_shc_len;
static char     s_shc_path[MAX_PATH];

static uint64_t shc_hash(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n--) h = (h ^ *b++) * 1099511628211ull;
    return h;
}

static void shc_open(void)
{
    static const uint32_t magic = SHC_MAGIC;
    const char *e = getenv("VEXX_SHADER_CACHE");
    size_t at = 4, n;
    char *slash;
    FILE *f;

    if (e && e[0] == '0') return;
    snprintf(s_shc_path, sizeof s_shc_path, "%s", s_ini);
    slash = strrchr(s_shc_path, '\\');
    n = slash ? (size_t)(slash + 1 - s_shc_path) : 0;
    if (n + 17 > sizeof s_shc_path) { s_shc_path[0] = 0; return; }
    strcpy(s_shc_path + n, "vexx_shaders.bin");
    f = fopen(s_shc_path, "rb");
    if (f) {
        s_shc = (uint8_t *)malloc(SHC_MAX);
        if (s_shc) s_shc_len = fread(s_shc, 1, SHC_MAX, f);
        fclose(f);
        if (s_shc && s_shc_len >= 4 && s_shc_len < SHC_MAX && !memcmp(s_shc, &magic, 4)) {
            while (at < s_shc_len) {
                ShcRecord r;
                if (s_shc_len - at < sizeof r) break;
                memcpy(&r, s_shc + at, sizeof r);
                if (!r.len || r.len > s_shc_len - at - sizeof r
                    || r.sum != (uint32_t)shc_hash(r.hash, s_shc + at + sizeof r, r.len)) break;
                at += sizeof r + r.len;
            }
            if (at == s_shc_len) return;
        } else {
            at = 0;
        }
        fprintf(stderr, "[GPU11] vexx_shaders.bin is damaged or full: %u of %u bytes kept\n",
                (unsigned)at, (unsigned)s_shc_len);
    } else {
        at = 0;
    }
    s_shc_len = at;                             /* the records before the damage are good */
    f = fopen(s_shc_path, "wb");
    if (!f) { s_shc_path[0] = 0; return; }      /* a folder we may not write to */
    if (at) fwrite(s_shc, 1, at, f);
    else    fwrite(&magic, 4, 1, f);
    fclose(f);
}

static uint64_t shc_key(const char *src, size_t len, const char *entry, const char *target)
{
    uint64_t h = 14695981039346656037ull;
    h = shc_hash(h, target, strlen(target) + 1);
    h = shc_hash(h, entry, strlen(entry) + 1);
    return shc_hash(h, src, len);
}

static ID3DBlob *shc_find(uint64_t h)
{
    ShcRecord r;
    ID3DBlob *b = NULL;
    size_t at;
    for (at = 4; at + sizeof r <= s_shc_len; at += sizeof r + r.len) {
        memcpy(&r, s_shc + at, sizeof r);
        if (r.hash == h && SUCCEEDED(D3DCreateBlob(r.len, &b))) {
            memcpy(ID3D10Blob_GetBufferPointer(b), s_shc + at + sizeof r, r.len);
            return b;
        }
    }
    return NULL;
}

/* Any thread. */
static void shc_store(uint64_t h, ID3DBlob *b)
{
    static SRWLOCK lock = SRWLOCK_INIT;
    size_t n = ID3D10Blob_GetBufferSize(b);
    ShcRecord r;
    uint8_t *rec;
    FILE *f;

    if (!s_shc_path[0] || !(rec = (uint8_t *)malloc(sizeof r + n))) return;
    r.hash = h;
    r.len = (uint32_t)n;
    memcpy(rec + sizeof r, ID3D10Blob_GetBufferPointer(b), n);
    r.sum = (uint32_t)shc_hash(h, rec + sizeof r, n);
    memcpy(rec, &r, sizeof r);
    AcquireSRWLockExclusive(&lock);
    f = fopen(s_shc_path, "ab");
    if (f) {                            /* one write: a second copy may be running */
        setvbuf(f, NULL, _IONBF, 0);
        fwrite(rec, 1, sizeof r + n, f);
        fclose(f);
    }
    ReleaseSRWLockExclusive(&lock);
    free(rec);
}

static ID3DBlob *compile_kept(const char *src, size_t len, const char *entry, const char *target)
{
    uint64_t h = shc_key(src, len, entry, target);
    ID3DBlob *b = shc_find(h);
    if (b) return b;
    b = compile_src(src, len, entry, target);
    if (b) shc_store(h, b);
    return b;
}

static ID3DBlob *compile(const char *entry, const char *target)
{
    return compile_kept(k_hlsl, sizeof(k_hlsl) - 1, entry, target);
}

static int device_setup(void);

static int device_init(void)
{
    if (s_ready) return 1;
    if (s_failed) return 0;
    if (!device_setup()) {
        /* Hand the work back to the CPU rasteriser rather than draw nothing. */
        s_failed = 1;
        nv2a_backend_register(NULL);
        fprintf(stderr, "[GPU11] setup failed: falling back to the CPU rasteriser\n");
        return 0;
    }
    return 1;
}

static int device_setup(void)
{
    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
    };
    D3D_FEATURE_LEVEL got;
    ID3DBlob *vsb, *psb;
    HRESULT hr;
    const char *e;

    QueryPerformanceFrequency(&s_qpf);
    s_cull = (e = getenv("VEXX_GPU_CULL")) && e[0] == '1';
    s_point = (e = getenv("VEXX_GPU_FILTER")) && !strcmp(e, "point");

    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                           levels, 3, D3D11_SDK_VERSION, &s_dev, &got, &s_ctx);
    if (FAILED(hr)) {
        fprintf(stderr, "[GPU11] hardware device failed (0x%08lX), trying WARP\n",
                (unsigned long)hr);
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0,
                               levels, 3, D3D11_SDK_VERSION, &s_dev, &got, &s_ctx);
    }
    if (FAILED(hr)) {
        fprintf(stderr, "[GPU11] no D3D11 device (0x%08lX); nothing will draw\n",
                (unsigned long)hr);
        s_failed = 1;
        return 0;
    }

    {   /* Which adapter, for the log. */
        IDXGIDevice *xd = NULL;
        IDXGIAdapter *ad = NULL;
        DXGI_ADAPTER_DESC desc;
        if (SUCCEEDED(ID3D11Device_QueryInterface(s_dev, &IID_IDXGIDevice, (void **)&xd))) {
            if (SUCCEEDED(IDXGIDevice_GetAdapter(xd, &ad))) {
                if (SUCCEEDED(IDXGIAdapter_GetDesc(ad, &desc)))
                    fprintf(stderr, "[GPU11] device on %ls (feature level %x.%x)\n",
                            desc.Description, (got >> 12) & 0xF, (got >> 8) & 0xF);
                IDXGIAdapter_Release(ad);
            }
            IDXGIDevice_Release(xd);
        }
    }

    s_vs_target = got >= D3D_FEATURE_LEVEL_11_0 ? "vs_5_0" : "vs_4_0";
    s_ps_target = got >= D3D_FEATURE_LEVEL_11_0 ? "ps_5_0" : "ps_4_0";
    shc_open();
    vsb = compile("vs_main", s_vs_target);
    psb = compile("ps_main", s_ps_target);
    if (!vsb || !psb) { s_failed = 1; return 0; }
    ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(vsb),
                                    ID3D10Blob_GetBufferSize(vsb), NULL, &s_vs);
    ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(psb),
                                   ID3D10Blob_GetBufferSize(psb), NULL, &s_ps);
    {
        D3D11_INPUT_ELEMENT_DESC il[3] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR",    0, DXGI_FORMAT_B8G8R8A8_UNORM,     0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        };
        ID3D11Device_CreateInputLayout(s_dev, il, 3, ID3D10Blob_GetBufferPointer(vsb),
                                       ID3D10Blob_GetBufferSize(vsb), &s_layout);
    }
    ID3D10Blob_Release(vsb);
    ID3D10Blob_Release(psb);
    if (!s_vs || !s_ps || !s_layout) {
        fprintf(stderr, "[GPU11] shader objects failed\n");
        s_failed = 1;
        return 0;
    }
    {
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = sizeof(PsConsts);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_cb);
    }
    {
        D3D11_RASTERIZER_DESC rd;
        memset(&rd, 0, sizeof rd);
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;     /* culled per triangle on the CPU */
        rd.DepthClipEnable = FALSE;        /* window z is the title's, unclipped */
        ID3D11Device_CreateRasterizerState(s_dev, &rd, &s_rs);
        rd.ScissorEnable = TRUE;           /* the title's window clip (draw_state) */
        ID3D11Device_CreateRasterizerState(s_dev, &rd, &s_rs_scissor);
        s_scissor = !((e = getenv("VEXX_GPU_SCISSOR")) && e[0] == '0');
    }
    if (!s_cb || !s_rs) {
        fprintf(stderr, "[GPU11] constant buffer / rasterizer state failed\n");
        s_failed = 1;
        return 0;
    }
    {   /* blit pipeline: scaling, resolve, present, overlay */
        const char *vt = got >= D3D_FEATURE_LEVEL_11_0 ? "vs_5_0" : "vs_4_0";
        const char *pt = got >= D3D_FEATURE_LEVEL_11_0 ? "ps_5_0" : "ps_4_0";
        ID3DBlob *bv = compile_src(k_blit_hlsl, sizeof(k_blit_hlsl) - 1, "vs_blit", vt);
        ID3DBlob *bp = compile_src(k_blit_hlsl, sizeof(k_blit_hlsl) - 1, "ps_blit", pt);
        D3D11_SAMPLER_DESC sd;
        D3D11_BLEND_DESC bd;
        if (!bv || !bp) { s_failed = 1; return 0; }
        ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(bv),
                                        ID3D10Blob_GetBufferSize(bv), NULL, &s_blit_vs);
        ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(bp),
                                       ID3D10Blob_GetBufferSize(bp), NULL, &s_blit_ps);
        ID3D10Blob_Release(bv);
        ID3D10Blob_Release(bp);
        memset(&sd, 0, sizeof sd);
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ID3D11Device_CreateSamplerState(s_dev, &sd, &s_samp_lin);
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        ID3D11Device_CreateSamplerState(s_dev, &sd, &s_samp_pt);
        memset(&bd, 0, sizeof bd);
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = 0xF;
        ID3D11Device_CreateBlendState(s_dev, &bd, &s_blend_alpha);
        if (!s_blit_vs || !s_blit_ps || !s_samp_lin || !s_samp_pt || !s_blend_alpha) {
            fprintf(stderr, "[GPU11] blit pipeline failed\n");
            s_failed = 1;
            return 0;
        }
    }
    s_ready = 1;
    fprintf(stderr, "[GPU11] ready\n");
    {   /* RECOMP_PROFILE: profile this (NV2A poll) thread too; main.c */
        extern void vexx_prof_watch_this_thread(const char *name);
        vexx_prof_watch_this_thread("gpu");
    }
    return 1;
}

/* ---- blit --------------------------------------------------------------- */

/* Draw `src` stretched over the rectangle (x, y, w, h) of `dst`. */
static void blit(ID3D11ShaderResourceView *src, ID3D11RenderTargetView *dst,
                 float x, float y, float w, float h, int point, ID3D11BlendState *blend)
{
    D3D11_VIEWPORT vp;
    ID3D11ShaderResourceView *none = NULL;
    ID3D11SamplerState *smp = point ? s_samp_pt : s_samp_lin;

    vp.TopLeftX = x; vp.TopLeftY = y; vp.Width = w; vp.Height = h;
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &dst, NULL);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_blit_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_blit_ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &src);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 1, &smp);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, blend, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &none);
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

/* ---- render targets (one per guest colour surface) -------------------- */

/* A guest surface is w x h pixels; its render target is rw x rh = w x h times
 * the resolution scale. Reading one back into guest memory resolves it down
 * to w x h first (linear blit into `resolve`), so the guest only ever sees
 * its own size. */
typedef struct {
    uint32_t va, w, h, pitch, bpp;
    uint32_t rw, rh, scale;
    ID3D11Texture2D          *tex, *staging, *resolve;
    ID3D11RenderTargetView   *rtv, *resolve_rtv;
    ID3D11ShaderResourceView *srv;
    /* Anti-aliasing: draws go to `ms` and `tex` is resolved from it just
     * before something reads it (target_read). NULL when it is off, and for
     * the small offscreen targets: shadow maps are sampled with their depth. */
    ID3D11Texture2D          *ms;
    ID3D11RenderTargetView   *ms_rtv;
    uint32_t                  samples;
    int                       ms_dirty;
    int                       dirty;
    uint64_t                  last_used, drawn_frame;
    Owner                     owner;
} Target;

typedef struct {
    uint32_t va, w, h, gw, gh;             /* real size; the guest's */
    uint32_t samples;
    ID3D11Texture2D          *tex;
    ID3D11DepthStencilView   *dsv;
    ID3D11ShaderResourceView *srv;         /* depth, for shadow maps */
    uint64_t                  last_used;
    Owner                     owner;
} Depth;

#define MAX_TARGETS 12
#define MAX_DEPTHS  8
static Target  s_tg[MAX_TARGETS];
static Depth   s_dp[MAX_DEPTHS];
static uint64_t s_use_clock;

static void target_release(Target *t)
{
    if (t->rtv) ID3D11RenderTargetView_Release(t->rtv);
    if (t->srv) ID3D11ShaderResourceView_Release(t->srv);
    if (t->ms_rtv) ID3D11RenderTargetView_Release(t->ms_rtv);
    if (t->ms) ID3D11Texture2D_Release(t->ms);
    if (t->resolve_rtv) ID3D11RenderTargetView_Release(t->resolve_rtv);
    if (t->tex) ID3D11Texture2D_Release(t->tex);
    if (t->resolve) ID3D11Texture2D_Release(t->resolve);
    if (t->staging) ID3D11Texture2D_Release(t->staging);
    memset(t, 0, sizeof *t);
}

static void depth_release(Depth *d)
{
    if (d->dsv) ID3D11DepthStencilView_Release(d->dsv);
    if (d->srv) ID3D11ShaderResourceView_Release(d->srv);
    if (d->tex) ID3D11Texture2D_Release(d->tex);
    memset(d, 0, sizeof *d);
}

/* Let go of what the title has freed. Only where no Target or Depth is held. */
static void drop_freed(void)
{
    int i;
    for (i = 0; i < MAX_TARGETS; i++)
        if (s_tg[i].tex && owner_gone(&s_tg[i].owner, s_tg[i].va, owner_bytes(s_tg[i].pitch, s_tg[i].h)))
            target_release(&s_tg[i]);
    for (i = 0; i < MAX_DEPTHS; i++)
        if (s_dp[i].tex && owner_gone(&s_dp[i].owner, s_dp[i].va, owner_bytes(s_dp[i].gw * 2, s_dp[i].gh)))
            depth_release(&s_dp[i]);
}

static void readback(Target *t);

/* The view to draw into, and the one to read from (resolved if need be). */
static ID3D11RenderTargetView *target_rtv(Target *t)
{
    if (!t->ms) return t->rtv;
    t->ms_dirty = 1;
    return t->ms_rtv;
}

static ID3D11ShaderResourceView *target_read(Target *t)
{
    if (t->ms && t->ms_dirty) {
        ID3D11DeviceContext_ResolveSubresource(s_ctx, (ID3D11Resource *)t->tex, 0,
                                               (ID3D11Resource *)t->ms, 0, DXGI_FORMAT_B8G8R8A8_UNORM);
        t->ms_dirty = 0;
    }
    return t->srv;
}

/* Samples for a target: only the screen-sized ones, and only as many as the
 * card does for both formats. */
static uint32_t target_samples(uint32_t w)
{
    uint32_t n = (uint32_t)s_set.msaa;
    UINT qc, qz;
    if (w < 640) return 1;
    for (; n > 1; n >>= 1)
        if (SUCCEEDED(ID3D11Device_CheckMultisampleQualityLevels(s_dev, DXGI_FORMAT_B8G8R8A8_UNORM, n, &qc)) && qc
            && SUCCEEDED(ID3D11Device_CheckMultisampleQualityLevels(s_dev, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, n, &qz)) && qz)
            return n;
    return 1;
}

/* Is [va, va+bytes) guest memory: the 64 MB of RAM, at 0 or through the
 * contiguous window? The title's surface and texture addresses are not always
 * sane -- a surface at 0xFFFFFFFF crashed target_seed. */
static int guest_range_ok(uint32_t va, size_t bytes)
{
    const uint64_t ram = 64u << 20;
    uint64_t at = va >= 0x80000000u ? va - 0x80000000u : va;
    return at + (uint64_t)bytes <= ram;
}

/* Seed a new target with what guest memory holds, so a surface the title
 * (or the CPU before us) already drew into keeps its contents. */
static void target_seed(Target *t)
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    uint32_t *px = (uint32_t *)malloc((size_t)t->w * t->h * 4), x, y;
    D3D11_TEXTURE2D_DESC td;
    D3D11_SUBRESOURCE_DATA sd;
    ID3D11Texture2D *tmp = NULL;
    ID3D11ShaderResourceView *srv = NULL;

    if (!px) return;
    for (y = 0; y < t->h; y++) {
        const uint8_t *src = mem + (uintptr_t)t->va + (size_t)y * t->pitch;
        uint32_t *dst = px + (size_t)y * t->w;
        if (t->bpp == 4) {
            memcpy(dst, src, (size_t)t->w * 4);
        } else {
            for (x = 0; x < t->w; x++) {
                uint16_t p = ((const uint16_t *)src)[x];
                uint32_t r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
                dst[x] = 0xFF000000u | ((r * 255 / 31) << 16)
                       | ((g * 255 / 63) << 8) | (b * 255 / 31);
            }
        }
    }
    memset(&td, 0, sizeof td);
    td.Width = t->w; td.Height = t->h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    sd.pSysMem = px; sd.SysMemPitch = t->w * 4; sd.SysMemSlicePitch = 0;
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, &sd, &tmp))
        && SUCCEEDED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)tmp, NULL, &srv)))
        blit(srv, target_rtv(t), 0, 0, (float)t->rw, (float)t->rh, 0, NULL);
    if (srv) ID3D11ShaderResourceView_Release(srv);
    if (tmp) ID3D11Texture2D_Release(tmp);
    free(px);
}

/* Width in real pixels: the pitch covers the whole row whatever the clip. */
static Target *target_for(const Nv2aSurface *s)
{
    uint32_t w, h = s->height, bpp = s->bytes_per_pixel, sc = (uint32_t)s_set.res_scale;
    Target *t, *victim = NULL;
    int i;

    if (!bpp || !s->pitch || !h) return NULL;
    w = s->pitch / bpp;
    if (w > 4096) w = 4096;
    if (h > 4096) h = 4096;
    if (!guest_range_ok(s->color_va, (size_t)s->pitch * h)) {
        static int warned;
        if (!warned++)
            fprintf(stderr, "[GPU11] ignoring a surface outside guest memory (0x%08X, pitch %u, height %u)\n",
                    s->color_va, s->pitch, h);
        return NULL;
    }
    while (sc > 1 && (w * sc > 8192 || h * sc > 8192)) sc--;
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
    victim->scale = sc; victim->rw = w * sc; victim->rh = h * sc;
    {
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof td);
        td.Width = victim->rw; td.Height = victim->rh; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &victim->tex))
            || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)victim->tex,
                                                          NULL, &victim->rtv))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)victim->tex,
                                                            NULL, &victim->srv))) {
            target_release(victim);
            return NULL;
        }
        victim->samples = target_samples(w);
        if (victim->samples > 1) {
            td.SampleDesc.Count = victim->samples;
            td.BindFlags = D3D11_BIND_RENDER_TARGET;
            if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &victim->ms))
                || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)victim->ms,
                                                              NULL, &victim->ms_rtv))) {
                static int warned;
                if (!warned++)
                    fprintf(stderr, "[GPU11] no %ux anti-aliasing at %ux%u (out of video memory?)\n",
                            victim->samples, victim->rw, victim->rh);
                if (victim->ms) ID3D11Texture2D_Release(victim->ms);
                victim->ms = NULL;
                victim->samples = 1;
            }
            td.SampleDesc.Count = 1;
        }
        td.Width = w; td.Height = h;
        if (sc > 1) {
            td.BindFlags = D3D11_BIND_RENDER_TARGET;
            if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &victim->resolve))
                || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)victim->resolve,
                                                              NULL, &victim->resolve_rtv))) {
                target_release(victim);
                return NULL;
            }
        }
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &victim->staging))) {
            target_release(victim);
            return NULL;
        }
    }
    victim->last_used = ++s_use_clock;
    victim->dirty = 0;
    owner_note(&victim->owner, victim->va, owner_bytes(victim->pitch, h));
    target_seed(victim);
    return victim;
}

static ID3D11DepthStencilView *depth_for(uint32_t zeta_va, const Target *t)
{
    Depth *d, *victim = NULL;
    uint32_t w = t->rw, h = t->rh;
    int i;

    if (!zeta_va) return NULL;
    for (i = 0; i < MAX_DEPTHS; i++) {
        d = &s_dp[i];
        if (d->tex && d->va == zeta_va && d->w == w && d->h == h && d->samples == t->samples) {
            d->last_used = ++s_use_clock;
            return d->dsv;
        }
    }
    for (i = 0; i < MAX_DEPTHS; i++) {
        d = &s_dp[i];
        if (!d->tex) { victim = d; break; }
        if (!victim || d->last_used < victim->last_used) victim = d;
    }
    if (victim->tex) depth_release(victim);
    {
        D3D11_TEXTURE2D_DESC td;
        D3D11_DEPTH_STENCIL_VIEW_DESC dd;
        D3D11_SHADER_RESOURCE_VIEW_DESC rd;
        memset(&td, 0, sizeof td);
        memset(&dd, 0, sizeof dd);
        memset(&rd, 0, sizeof rd);
        dd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dd.ViewDimension = t->samples > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
        rd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        rd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        rd.Texture2D.MipLevels = 1;
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
        td.SampleDesc.Count = t->samples;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_DEPTH_STENCIL | (t->samples > 1 ? 0 : D3D11_BIND_SHADER_RESOURCE);
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &victim->tex)))
            return NULL;
        if (FAILED(ID3D11Device_CreateDepthStencilView(s_dev, (ID3D11Resource *)victim->tex,
                                                       &dd, &victim->dsv))) {
            ID3D11Texture2D_Release(victim->tex);
            victim->tex = NULL;
            return NULL;
        }
        if (t->samples > 1
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)victim->tex,
                                                            &rd, &victim->srv)))
            victim->srv = NULL;         /* only shadow maps need it */
        /* A fresh buffer reads as "far" until the title clears it. */
        ID3D11DeviceContext_ClearDepthStencilView(s_ctx, victim->dsv,
                                                  D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL,
                                                  1.0f, 0);
    }
    victim->va = zeta_va; victim->w = w; victim->h = h;
    victim->gw = t->w; victim->gh = t->h; victim->samples = t->samples;
    owner_note(&victim->owner, zeta_va, owner_bytes(t->w * 2, t->h));    /* 16 bits at least */
    victim->last_used = ++s_use_clock;
    return victim->dsv;
}

/* The depth buffer a depth texture names (a shadow map the title drew). */
static Depth *depth_as_texture(const Nv2aTexture *t)
{
    Depth *best = NULL;
    int i;
    for (i = 0; i < MAX_DEPTHS; i++) {
        Depth *d = &s_dp[i];
        if (d->tex && d->srv && ((d->va ^ t->offset) & 0x03FFFFFFu) == 0
            && (!best || d->last_used > best->last_used))
            best = d;
    }
    return best;
}

/* Copy a target back into guest memory (A8R8G8B8 or R5G6B5), at guest size. */
static void readback(Target *t)
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    D3D11_MAPPED_SUBRESOURCE m;
    uint32_t x, y;
    double t0 = now_ms();

    if (owner_gone(&t->owner, t->va, owner_bytes(t->pitch, t->h))) {
        t->dirty = 0;                   /* not its memory any more */
        return;
    }
    target_read(t);
    if (t->resolve) {
        blit(t->srv, t->resolve_rtv, 0, 0, (float)t->w, (float)t->h, 0, NULL);
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)t->staging,
                                         (ID3D11Resource *)t->resolve);
    } else {
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)t->staging,
                                         (ID3D11Resource *)t->tex);
    }
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)t->staging, 0,
                                       D3D11_MAP_READ, 0, &m)))
        return;
    for (y = 0; y < t->h; y++) {
        const uint32_t *src = (const uint32_t *)((const uint8_t *)m.pData + (size_t)y * m.RowPitch);
        uint8_t *dst = mem + (uintptr_t)t->va + (size_t)y * t->pitch;
        if (t->bpp == 4) {
            memcpy(dst, src, (size_t)t->w * 4);
        } else {
            for (x = 0; x < t->w; x++) {
                uint32_t p = src[x];
                ((uint16_t *)dst)[x] = (uint16_t)(((p >> 8) & 0xF800) | ((p >> 5) & 0x07E0)
                                                  | ((p >> 3) & 0x001F));
            }
        }
    }
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)t->staging, 0);
    t->dirty = 0;
    s_st.readbacks++;
    s_st.readback_ms += now_ms() - t0;
}

/* Drop every target and depth buffer (resolution scale changed). Dirty ones
 * go back to guest memory first, so the next frame re-seeds from them. */
static void targets_flush(void)
{
    int i;
    for (i = 0; i < MAX_TARGETS; i++) {
        if (!s_tg[i].tex) continue;
        if (s_tg[i].dirty) readback(&s_tg[i]);
        target_release(&s_tg[i]);
    }
    for (i = 0; i < MAX_DEPTHS; i++) {
        if (s_dp[i].tex) depth_release(&s_dp[i]);
    }
}

/* ---- textures ---------------------------------------------------------- */

/* Fast path. The toolkit decoder (nv2a_backend_decode_texture) fetches every
 * texel through the CPU rasteriser's sampler -- wrap, format switch and a
 * fresh swizzle-mask computation per texel -- and measured ~9 ms per texture,
 * 88% of the poll thread at 12 fps. Here:
 *   - the raw guest bytes are hashed first, and an unchanged texture is not
 *     decoded at all;
 *   - DXT1/3/5 are uploaded as BC1/2/3 without decoding;
 *   - 32/16/8-bit and YUY2 formats, linear or swizzled, convert in one tight
 *     loop (swizzle offsets stepped incrementally from the toolkit's masks);
 *   - anything else still goes through the toolkit decoder.
 * VEXX_GPU_TEXFAST=0 sends everything through the toolkit decoder. */

typedef struct {
    uint32_t offset, w, h, pitch, color;
    uint32_t levels;               /* the title's own mip levels in use, 1 = none */
    int      bump;                 /* blue and green stored with the sign bit flipped */
    uint64_t hash;                 /* raw bytes when known, else decoded */
    uint64_t checked_frame, last_used;
    int      mips;                 /* full chain, regenerated on upload */
    ID3D11Texture2D          *tex;
    ID3D11ShaderResourceView *srv;
} TexEntry;

#define MAX_TEXTURES 512
static TexEntry  s_tx[MAX_TEXTURES];
static uint32_t *s_decode;
static size_t    s_decode_cap;
static int       s_texfast = -1;

/* The combiners dim the smoke here, so its texture is read as the hardware
 * reads it; only the F8 comparison mode still wants the grey stand-in. */
#define VEXX_G8B8_LITERAL (!s_rc_off)
#include "nv2a_texel.h"

typedef struct {
    int      known;        /* raw size and fast decode available */
    int      dxt;          /* upload compressed */
    DXGI_FORMAT dxgi;
    size_t   raw_bytes;
    UINT     row_pitch;    /* for the upload */
    int      palettised;   /* 0x0B: index bytes + 256-entry palette */
} TexPlan;

static void tex_plan(const Nv2aTexture *t, TexPlan *pl)
{
    uint32_t bb = d3d8_format_dxt_block_bytes(t->color), lf, bits;
    memset(pl, 0, sizeof *pl);
    pl->dxgi = DXGI_FORMAT_B8G8R8A8_UNORM;
    pl->row_pitch = t->width * 4;
    if (!s_texfast) return;
    if (bb) {
        uint32_t bw = (t->width + 3) / 4, bh = (t->height + 3) / 4;
        pl->raw_bytes = (size_t)bw * bh * bb;
        pl->known = 1;
        if ((t->width & 3) == 0 && (t->height & 3) == 0) {
            pl->dxt = 1;
            pl->dxgi = t->color == 0x0C ? DXGI_FORMAT_BC1_UNORM
                     : t->color == 0x0E ? DXGI_FORMAT_BC2_UNORM : DXGI_FORMAT_BC3_UNORM;
            pl->row_pitch = bw * bb;
        }
        return;
    }
    if (t->color == 0x0B) {                            /* SZ_I8_A8R8G8B8: palettised */
        if (!t->palette) return;
        pl->raw_bytes = (size_t)t->width * t->height;  /* one index byte per texel */
        pl->palettised = 1;
        pl->known = 1;
        return;
    }
    if (d3d8_format_is_swizzled(t->color)) {
        lf = lin_twin(t->color);
        bits = lin_bits(lf);
        if (!bits || lf == t->color) return;           /* no linear twin we know */
        pl->raw_bytes = (size_t)t->width * t->height * bits / 8;
    } else {
        bits = lin_bits(t->color);
        if (!bits || !t->pitch) return;
        pl->raw_bytes = (size_t)t->pitch * t->height;
    }
    pl->known = 1;
}

/* Bytes of one level of a swizzled or compressed texture. */
static size_t level_bytes(const Nv2aTexture *t, uint32_t w, uint32_t h)
{
    uint32_t bb = d3d8_format_dxt_block_bytes(t->color);
    if (bb) return (size_t)((w + 3) / 4) * ((h + 3) / 4) * bb;
    if (t->color == 0x0B) return (size_t)w * h;
    return (size_t)w * h * lin_bits(lin_twin(t->color)) / 8;
}

/* The mip levels the title stored after level 0 and asks to be sampled (a
 * mipmapping MIN filter), and the bytes of all of them. 1: level 0 only. */
static uint32_t stored_levels(const Nv2aTexture *t, const TexPlan *pl, size_t *bytes)
{
    uint32_t n = t->levels, w = t->width, h = t->height, l, min = (t->filter >> 16) & 0xFF;
    *bytes = pl->raw_bytes;
    if (!pl->known || t->linear || t->pitch || n < 2 || min < 3 || min > 6) return 1;
    if (d3d8_format_dxt_block_bytes(t->color) && !pl->dxt) return 1;
    *bytes = 0;
    for (l = 0; l < n; l++) {
        *bytes += level_bytes(t, w, h);
        if (w == 1 && h == 1) { l++; break; }
        w = w > 1 ? w >> 1 : 1;
        h = h > 1 ? h >> 1 : 1;
    }
    if (!guest_range_ok(t->offset, *bytes)) { *bytes = pl->raw_bytes; return 1; }
    return l;
}

/* Decode into s_decode (already big enough). 1 on success. */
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
    if (t->color == 0x0B) {                            /* palettised, swizzled indices */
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
                ox = (ox - mx) & mx;                /* next x in Morton order */
            }
            oy = (oy - my) & my;
        }
        return 1;
    }
    for (y = 0; y < h; y++) {
        const uint8_t *row = src + (size_t)y * t->pitch;
        if (t->color == 0x24 || t->color == 0x25) {      /* video */
            yuv_row(t->color, row, out + (size_t)y * w, w);
            continue;
        }
        for (x = 0; x < w; x++)
            out[(size_t)y * w + x] = texel(t->color, row, x);
    }
    return 1;
}

/* The title samples a surface it rendered (render-to-texture: reflections,
 * blur, the frontend's composited layers). Measured in the first level: one
 * readback per frame at ~10 ms, a quarter of the poll thread, plus a decode
 * and re-upload of what the GPU already had. Sample our render target
 * directly instead -- faster, and at the scaled resolution. The target is
 * linear even when the guest surface is swizzled, and the texture's texel
 * UVs are normalised against the target's guest size by the caller.
 * VEXX_GPU_RT_DIRECT=0 goes back to readback + decode. */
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
        return NULL;                      /* compressed, 8-bit or YUV: not a render target */
    for (i = 0; i < MAX_TARGETS; i++) {
        Target *g = &s_tg[i];
        if (g->tex && g->va == t->offset && t->width <= g->w && t->height <= g->h) {
            g->last_used = ++s_use_clock;
            return g;
        }
    }
    return NULL;
}

/* Upload the title's levels 1.. (level 0 is in already). */
static void bump_flip(uint32_t *px, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) px[i] ^= 0x00008080u;
}

static void upload_levels(ID3D11Texture2D *tex, const Nv2aTexture *t, const TexPlan *pl,
                          const uint8_t *src, uint32_t levels, int bump)
{
    Nv2aTexture m = *t;
    uint32_t l, bb = d3d8_format_dxt_block_bytes(t->color);
    for (l = 1; l < levels; l++) {
        src += level_bytes(t, m.width, m.height);
        m.width  = m.width  > 1 ? m.width  >> 1 : 1;
        m.height = m.height > 1 ? m.height >> 1 : 1;
        if (!pl->dxt && !tex_decode_fast(&m, src)) return;
        if (!pl->dxt && bump) bump_flip(s_decode, (size_t)m.width * m.height);
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)tex, l, NULL,
                                              pl->dxt ? (const void *)src : (const void *)s_decode,
                                              pl->dxt ? (m.width + 3) / 4 * bb : m.width * 4, 0);
    }
}

static ID3D11ShaderResourceView *texture_for(const Nv2aTexture *t, int bump)
{
    TexEntry *e = NULL, *victim = NULL;
    const uint8_t *src;
    const void *upload;
    TexPlan pl;
    size_t n, bytes;
    uint64_t h = 0;
    uint32_t levels;
    int i;
    double t0;

    if (!t || !t->width || !t->height || t->width > 4096 || t->height > 4096)
        return NULL;
    if (s_texfast < 0) {
        const char *ev = getenv("VEXX_GPU_TEXFAST");
        s_texfast = !(ev && ev[0] == '0');
    }

    /* Sampling something we rendered: put our pixels in guest memory first. */
    for (i = 0; i < MAX_TARGETS; i++)
        if (s_tg[i].tex && s_tg[i].dirty && s_tg[i].va == t->offset)
            readback(&s_tg[i]);

    for (i = 0; i < MAX_TEXTURES; i++) {
        TexEntry *c = &s_tx[i];
        if (c->tex && c->offset == t->offset && c->w == t->width && c->h == t->height
            && c->pitch == t->pitch && c->color == t->color && c->bump == bump) { e = c; break; }
    }
    tex_plan(t, &pl);
    levels = stored_levels(t, &pl, &bytes);
    if (e && e->levels != levels) {          /* same texels, other mip use: rebuild */
        ID3D11ShaderResourceView_Release(e->srv);
        ID3D11Texture2D_Release(e->tex);
        memset(e, 0, sizeof *e);
        e = NULL;
    }
    if (e && e->checked_frame == s_frame) {
        e->last_used = ++s_use_clock;
        return e->srv;
    }

    t0 = now_ms();
    if (!guest_range_ok(t->offset, pl.known ? pl.raw_bytes : 4)
        || (pl.known && pl.palettised && !guest_range_ok(t->palette, 256 * 4)))
        return NULL;
    src = (const uint8_t *)xbox_GetMemoryOffset() + (uintptr_t)t->offset;
    n = (size_t)t->width * t->height;

    if (pl.known) {
        h = hash_bytes(src, bytes);
        if (pl.palettised)
            h = (h * 1099511628211ull) ^ hash_bytes((const uint8_t *)xbox_GetMemoryOffset()
                                                    + (uintptr_t)t->palette, 256 * 4);
        if (e && e->hash == h) {                     /* unchanged: no decode */
            e->checked_frame = s_frame;
            e->last_used = ++s_use_clock;
            s_st.decode_ms += now_ms() - t0;
            return e->srv;
        }
    }
    if (!pl.dxt) {
        if (n > s_decode_cap) {
            free(s_decode);
            s_decode = (uint32_t *)malloc(n * sizeof *s_decode);
            s_decode_cap = s_decode ? n : 0;
            if (!s_decode) return NULL;
        }
        if (!(pl.known && tex_decode_fast(t, src))
            && !nv2a_backend_decode_texture(t, s_decode)) {
            static uint8_t s_warned[256];
            if (!s_warned[t->color & 0xFF]) {
                s_warned[t->color & 0xFF] = 1;
                fprintf(stderr, "[GPU11] texture format 0x%02X (%ux%u%s) not decoded: "
                                "drawn untextured\n", t->color, t->width, t->height,
                        t->color == 0x0B && !t->palette ? ", no palette" : "");
                fflush(stderr);
            }
            s_st.decode_ms += now_ms() - t0;
            return NULL;
        }
        if (!pl.known) {
            h = hash64(s_decode, n);
            if (e && e->hash == h) {
                e->checked_frame = s_frame;
                e->last_used = ++s_use_clock;
                s_st.decode_ms += now_ms() - t0;
                return e->srv;
            }
        }
        if (bump) bump_flip(s_decode, n);
        upload = s_decode;
    } else {
        upload = src;                                /* BCn straight from guest memory */
    }
    s_st.decodes++;
    s_st.decode_ms += now_ms() - t0;

    if (!e) {
        for (i = 0; i < MAX_TEXTURES; i++) {
            TexEntry *c = &s_tx[i];
            if (!c->tex) { victim = c; break; }
            if (!victim || c->last_used < victim->last_used) victim = c;
        }
        if (victim->tex) {
            ID3D11ShaderResourceView_Release(victim->srv);
            ID3D11Texture2D_Release(victim->tex);
            memset(victim, 0, sizeof *victim);
        }
        {
            /* Anisotropic filtering needs mip levels to choose from: give
             * uncompressed textures without stored levels a full chain the
             * GPU regenerates on each upload. BCn ones without stay
             * single-level (no GenerateMips). */
            int mips = levels == 1 && s_set.filter >= FILT_ANISO4 && !pl.dxt;
            D3D11_TEXTURE2D_DESC td;
            D3D11_SUBRESOURCE_DATA sd;
            memset(&td, 0, sizeof td);
            td.Width = t->width; td.Height = t->height; td.MipLevels = mips ? 0 : levels;
            td.ArraySize = 1;
            td.Format = pl.dxgi;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (mips ? D3D11_BIND_RENDER_TARGET : 0);
            td.MiscFlags = mips ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;
            sd.pSysMem = upload;
            sd.SysMemPitch = pl.row_pitch;
            sd.SysMemSlicePitch = 0;
            if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, mips || levels > 1 ? NULL : &sd, &victim->tex)))
                return NULL;
            if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)victim->tex,
                                                             NULL, &victim->srv))) {
                ID3D11Texture2D_Release(victim->tex);
                victim->tex = NULL;
                return NULL;
            }
            victim->mips = mips;
            if (mips || levels > 1)
                ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)victim->tex, 0, NULL,
                                                      upload, pl.row_pitch, 0);
            if (mips)
                ID3D11DeviceContext_GenerateMips(s_ctx, victim->srv);
            upload_levels(victim->tex, t, &pl, src, levels, bump);
        }
        victim->offset = t->offset; victim->w = t->width; victim->h = t->height;
        victim->pitch = t->pitch; victim->color = t->color;
        victim->levels = levels;
        victim->bump = bump;
        e = victim;
    } else {
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)e->tex, 0, NULL,
                                              upload, pl.row_pitch, 0);
        if (e->mips)
            ID3D11DeviceContext_GenerateMips(s_ctx, e->srv);
        upload_levels(e->tex, t, &pl, src, levels, bump);
    }
    e->hash = h;
    s_st.uploads++;
    e->checked_frame = s_frame;
    e->last_used = ++s_use_clock;
    return e->srv;
}

static void textures_flush(void)
{
    int i;
    for (i = 0; i < MAX_TEXTURES; i++) {
        if (!s_tx[i].tex) continue;
        ID3D11ShaderResourceView_Release(s_tx[i].srv);
        ID3D11Texture2D_Release(s_tx[i].tex);
        memset(&s_tx[i], 0, sizeof s_tx[i]);
    }
}

/* ---- state objects (small caches keyed by the NV2A values) ------------ */

static D3D11_BLEND blend_factor(uint32_t f, int alpha)
{
    switch (f) {
    case 0x0000: return D3D11_BLEND_ZERO;
    case 0x0001: return D3D11_BLEND_ONE;
    case 0x0300: return alpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
    case 0x0301: return alpha ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_INV_SRC_COLOR;
    case 0x0302: return D3D11_BLEND_SRC_ALPHA;
    case 0x0303: return D3D11_BLEND_INV_SRC_ALPHA;
    case 0x0304: return D3D11_BLEND_DEST_ALPHA;
    case 0x0305: return D3D11_BLEND_INV_DEST_ALPHA;
    case 0x0306: return alpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_DEST_COLOR;
    case 0x0307: return alpha ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_INV_DEST_COLOR;
    case 0x0308: return D3D11_BLEND_SRC_ALPHA_SAT;
    case 0x8001: case 0x8003: return D3D11_BLEND_BLEND_FACTOR;
    case 0x8002: case 0x8004: return D3D11_BLEND_INV_BLEND_FACTOR;
    default:     return D3D11_BLEND_ONE;
    }
}

static D3D11_BLEND_OP blend_op(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return D3D11_BLEND_OP_SUBTRACT;
    case 0x800B: return D3D11_BLEND_OP_REV_SUBTRACT;
    case 0x8007: return D3D11_BLEND_OP_MIN;
    case 0x8008: return D3D11_BLEND_OP_MAX;
    default:     return D3D11_BLEND_OP_ADD;
    }
}

typedef struct { uint32_t enable, src, dst, eq, mask; ID3D11BlendState *obj; } BlendKey;
static BlendKey s_bk[64];
static int      s_nbk;

static ID3D11BlendState *blend_state(const Nv2aRenderState *r)
{
    uint32_t mask = 0;
    D3D11_BLEND_DESC bd;
    int i;

    if (r->color_mask & 0x00010000u) mask |= D3D11_COLOR_WRITE_ENABLE_RED;
    if (r->color_mask & 0x00000100u) mask |= D3D11_COLOR_WRITE_ENABLE_GREEN;
    if (r->color_mask & 0x00000001u) mask |= D3D11_COLOR_WRITE_ENABLE_BLUE;
    if (r->color_mask & 0x01000000u) mask |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
    for (i = 0; i < s_nbk; i++)
        if (s_bk[i].enable == !!r->blend_enable && s_bk[i].src == r->blend_src
            && s_bk[i].dst == r->blend_dst && s_bk[i].eq == r->blend_eq && s_bk[i].mask == mask)
            return s_bk[i].obj;
    memset(&bd, 0, sizeof bd);
    bd.RenderTarget[0].BlendEnable = r->blend_enable ? TRUE : FALSE;
    bd.RenderTarget[0].SrcBlend = blend_factor(r->blend_src, 0);
    bd.RenderTarget[0].DestBlend = blend_factor(r->blend_dst, 0);
    bd.RenderTarget[0].BlendOp = blend_op(r->blend_eq);
    bd.RenderTarget[0].SrcBlendAlpha = blend_factor(r->blend_src, 1);
    bd.RenderTarget[0].DestBlendAlpha = blend_factor(r->blend_dst, 1);
    bd.RenderTarget[0].BlendOpAlpha = blend_op(r->blend_eq);
    if (bd.RenderTarget[0].BlendOp == D3D11_BLEND_OP_MIN
        || bd.RenderTarget[0].BlendOp == D3D11_BLEND_OP_MAX) {
        bd.RenderTarget[0].SrcBlend = bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].SrcBlendAlpha = bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    }
    bd.RenderTarget[0].RenderTargetWriteMask = (UINT8)mask;
    if (s_nbk == 64) {   /* full: recycle the oldest slot */
        ID3D11BlendState_Release(s_bk[0].obj);
        memmove(&s_bk[0], &s_bk[1], sizeof(s_bk[0]) * 63);
        s_nbk = 63;
    }
    if (FAILED(ID3D11Device_CreateBlendState(s_dev, &bd, &s_bk[s_nbk].obj)))
        return NULL;
    s_bk[s_nbk].enable = !!r->blend_enable; s_bk[s_nbk].src = r->blend_src;
    s_bk[s_nbk].dst = r->blend_dst; s_bk[s_nbk].eq = r->blend_eq; s_bk[s_nbk].mask = mask;
    return s_bk[s_nbk++].obj;
}

static D3D11_COMPARISON_FUNC cmp_func(uint32_t f)
{
    if (f >= 0x200 && f <= 0x207)
        return (D3D11_COMPARISON_FUNC)(f - 0x200 + 1);   /* same order as GL */
    return D3D11_COMPARISON_ALWAYS;
}

static D3D11_STENCIL_OP stencil_op(uint32_t op)
{
    switch (op) {
    case 0x0000: return D3D11_STENCIL_OP_ZERO;
    case 0x1E01: return D3D11_STENCIL_OP_REPLACE;
    case 0x1E02: return D3D11_STENCIL_OP_INCR_SAT;
    case 0x1E03: return D3D11_STENCIL_OP_DECR_SAT;
    case 0x150A: return D3D11_STENCIL_OP_INVERT;
    case 0x8507: return D3D11_STENCIL_OP_INCR;
    case 0x8508: return D3D11_STENCIL_OP_DECR;
    default:     return D3D11_STENCIL_OP_KEEP;
    }
}

typedef struct {
    uint32_t k[9];
    ID3D11DepthStencilState *obj;
} DepthKey;
static DepthKey s_dk[64];
static int      s_ndk;

static ID3D11DepthStencilState *depth_state(const Nv2aRenderState *r, int have_depth)
{
    uint32_t k[9];
    D3D11_DEPTH_STENCIL_DESC dd;
    int i;

    k[0] = have_depth && r->depth_test_enable;
    k[1] = r->depth_func;
    k[2] = !!r->depth_write;
    k[3] = have_depth && r->stencil_enable;
    k[4] = r->stencil_func;
    k[5] = (r->stencil_func_mask & 0xFF) | ((r->stencil_write_mask & 0xFF) << 8);
    k[6] = r->stencil_fail; k[7] = r->stencil_zfail; k[8] = r->stencil_zpass;
    for (i = 0; i < s_ndk; i++)
        if (!memcmp(s_dk[i].k, k, sizeof k))
            return s_dk[i].obj;
    memset(&dd, 0, sizeof dd);
    dd.DepthEnable = k[0] ? TRUE : FALSE;
    dd.DepthFunc = cmp_func(r->depth_func);
    dd.DepthWriteMask = k[2] ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.StencilEnable = k[3] ? TRUE : FALSE;
    dd.StencilReadMask = (UINT8)(r->stencil_func_mask & 0xFF);
    dd.StencilWriteMask = (UINT8)(r->stencil_write_mask & 0xFF);
    dd.FrontFace.StencilFunc = cmp_func(r->stencil_func);
    dd.FrontFace.StencilFailOp = stencil_op(r->stencil_fail);
    dd.FrontFace.StencilDepthFailOp = stencil_op(r->stencil_zfail);
    dd.FrontFace.StencilPassOp = stencil_op(r->stencil_zpass);
    dd.BackFace = dd.FrontFace;
    if (s_ndk == 64) {
        ID3D11DepthStencilState_Release(s_dk[0].obj);
        memmove(&s_dk[0], &s_dk[1], sizeof(s_dk[0]) * 63);
        s_ndk = 63;
    }
    if (FAILED(ID3D11Device_CreateDepthStencilState(s_dev, &dd, &s_dk[s_ndk].obj)))
        return NULL;
    memcpy(s_dk[s_ndk].k, k, sizeof k);
    return s_dk[s_ndk++].obj;
}

static ID3D11SamplerState *s_samp[6][6];

static void samplers_flush(void)
{
    int u, v;
    for (u = 0; u < 6; u++)
        for (v = 0; v < 6; v++)
            if (s_samp[u][v]) { ID3D11SamplerState_Release(s_samp[u][v]); s_samp[u][v] = NULL; }
}

static D3D11_TEXTURE_ADDRESS_MODE addr_mode(uint32_t a)
{
    switch (a) {
    case 1:  return D3D11_TEXTURE_ADDRESS_WRAP;
    case 2:  return D3D11_TEXTURE_ADDRESS_MIRROR;
    case 4:  return D3D11_TEXTURE_ADDRESS_BORDER;
    default: return D3D11_TEXTURE_ADDRESS_CLAMP;
    }
}

static ID3D11SamplerState *sampler(uint32_t au, uint32_t av)
{
    D3D11_SAMPLER_DESC sd;
    if (au > 5) au = 3;
    if (av > 5) av = 3;
    if (s_samp[au][av]) return s_samp[au][av];
    memset(&sd, 0, sizeof sd);
    switch (s_point ? FILT_POINT : s_set.filter) {
    case FILT_POINT:   sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT; break;
    case FILT_ANISO4:  sd.Filter = D3D11_FILTER_ANISOTROPIC; sd.MaxAnisotropy = 4; break;
    case FILT_ANISO16: sd.Filter = D3D11_FILTER_ANISOTROPIC; sd.MaxAnisotropy = 16; break;
    default:           sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; break;
    }
    sd.AddressU = addr_mode(au);
    sd.AddressV = addr_mode(av);
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    /* The game's border colour is not tracked. Its stage 3 dummy is a 4x4 white
     * texture addressed with BORDER at far-out coordinates; a black border
     * zeroes the lighting term, so use white. */
    sd.BorderColor[0] = sd.BorderColor[1] = sd.BorderColor[2] = sd.BorderColor[3] = 1.0f;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11Device_CreateSamplerState(s_dev, &sd, &s_samp[au][av]);
    return s_samp[au][av];
}

/* ---- binding ----------------------------------------------------------- */

static Target *bind_target(const Nv2aSurface *s, const Nv2aRenderState *r,
                           ID3D11DepthStencilView **dsv_out)
{
    Target *t = target_for(s);
    ID3D11DepthStencilView *dsv;
    ID3D11RenderTargetView *rtv;
    D3D11_VIEWPORT vp;

    if (!t) return NULL;
    dsv = depth_for(r ? r->zeta_va : 0, t);
    rtv = target_rtv(t);
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &rtv, dsv);
    memset(&vp, 0, sizeof vp);
    vp.Width = (float)t->rw; vp.Height = (float)t->rh;
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    if (dsv_out) *dsv_out = dsv;
    return t;
}

/* Rasterizer state for a draw into `t`: with the title's window clip as the
 * scissor when it set one. Message boxes scroll their text under a clip, and
 * without it the text and button prompts ran past the box's border. */
static UINT                    s_bbw, s_bbh;

/* How much wider than 4:3 the picture is shown, for the camera code in
 * recomp_manual.c: the game's 640x480 picture is stretched by this much. */
float vexx_view_widen(void)
{
    if (s_set.aspect == ASPECT_16_9) return 4.0f / 3.0f;
    if (s_set.aspect == ASPECT_STRETCH && s_bbw && s_bbh) {
        float k = (float)s_bbw * 3.0f / ((float)s_bbh * 4.0f);
        return k < 1.0f ? 1.0f : k > 2.0f ? 2.0f : k;
    }
    return 1.0f;
}

/* The game's flat pictures (HUD, text, menus: vertices already in screen space,
 * rhw 1, no depth test) are laid out for 4:3. On a wider picture they are
 * squeezed about the middle by as much as the presenter stretches them, so
 * letters keep their shape and line up with the HUD's 3D pieces, which the
 * wide camera places the same way. What reaches an edge of the screen stays
 * on it: bars, fades and full-screen passes still cover everything, and a
 * panel that hangs off the side still does. Returns the squeeze, 1 for none. */
/* A see-through sheet held in front of the camera to tint the whole picture
 * (the pause screen's blue): one quad, all at one distance, taller than the
 * screen and wide enough at 4:3. The wider view leaves its ends showing. */
static int cover_sheet(const Nv2aSurface *s, const Nv2aBatch *b, UINT n, float k)
{
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, r0 = 1e9f, r1 = -1e9f;
    float w = (float)s->width, h = (float)s->height;
    UINT i;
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

static float flat_squeeze(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *r = b->state;
    float k = vexx_view_widen();
    UINT i, n = b->indices ? b->vertex_count : b->count;
    if (k == 1.0f) return 1.0f;
    if (s->width < 640u * (s->aa_sx ? s->aa_sx : 1u)) return 1.0f;   /* not the screen */
    if (cover_sheet(s, b, n, k)) return k;
    if (r->depth_test_enable) return 1.0f;
    for (i = 0; i < n; i++)
        if (b->vertices[i].rhw != 1.0f) return 1.0f;
    return 1.0f / k;
}

static float flat_x(float x, float w, float k)
{
    if (k == 1.0f || x <= 1.0f || x >= w - 1.0f) return x;
    return w * 0.5f + (x - w * 0.5f) * k;
}

static void draw_rasterizer(const Nv2aRenderState *r, const Target *t, float squeeze)
{
    D3D11_RECT rc;
    uint32_t sc;

    if (!s_scissor || !s_rs_scissor || !r || !r->scissor_enable) {
        ID3D11DeviceContext_RSSetState(s_ctx, s_rs);
        return;
    }
    sc = t->scale ? t->scale : 1;
    rc.left   = (LONG)(flat_x((float)r->scissor_x0, (float)t->w, squeeze) * sc);
    rc.top    = (LONG)(r->scissor_y0 * sc);
    rc.right  = (LONG)(flat_x((float)r->scissor_x1, (float)t->w, squeeze) * sc);
    rc.bottom = (LONG)(r->scissor_y1 * sc);
    if (rc.right > (LONG)t->rw) rc.right = (LONG)t->rw;
    if (rc.bottom > (LONG)t->rh) rc.bottom = (LONG)t->rh;
    if (rc.left > rc.right) rc.left = rc.right;
    if (rc.top > rc.bottom) rc.top = rc.bottom;
    {   /* the first few distinct clips, for the log */
        static uint32_t seen[8][4];
        static int nseen;
        int k;
        for (k = 0; k < nseen; k++)
            if (seen[k][0] == r->scissor_x0 && seen[k][1] == r->scissor_y0
                && seen[k][2] == r->scissor_x1 && seen[k][3] == r->scissor_y1) break;
        if (k == nseen && nseen < 8) {
            seen[nseen][0] = r->scissor_x0; seen[nseen][1] = r->scissor_y0;
            seen[nseen][2] = r->scissor_x1; seen[nseen][3] = r->scissor_y1;
            nseen++;
            fprintf(stderr, "[GPU11] window clip %u,%u - %u,%u on a %ux%u surface\n",
                    r->scissor_x0, r->scissor_y0, r->scissor_x1, r->scissor_y1, t->w, t->h);
        }
    }
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs_scissor);
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &rc);
}

/* ---- port window: input, fullscreen, settings overlay, present -------- */

/* The toolkit's key table (src/input/keyboard.c), fed exactly as its own
 * window (src/video/fb_present.c) feeds it. */
extern void xbox_InputKeySet(int vk, int down);
extern void xbox_InputKeysClear(void);
extern int  xbox_InputWin32SideVk(int vk, uint32_t lparam);
extern int  xbox_InputWin32MouseVk(unsigned msg, uint32_t wparam, int *down);

static HWND                    s_hwnd;
static IDXGISwapChain         *s_chain;
static ID3D11RenderTargetView *s_bb_rtv;
static int                     s_resize_pending;
static int                     s_is_fullscreen;
static RECT                    s_win_rect;
static LARGE_INTEGER           s_next_frame;
static int                     s_pending_targets, s_pending_tex;

enum { M_RES, M_FILTER, M_AA, M_VSYNC, M_FPS, M_FULL, M_WSIZE, M_ASPECT,
       M_VOLUME, M_AUDIO, M_LANG, M_BACK, M_CONTROLS, M_PAD, M_LEVELS, M_REPORT, M_CLOSE, M_QUIT, M_COUNT };
static int s_menu_open, s_menu_sel, s_menu_dirty = 1;
static int s_report;            /* the bug report: 1 written, -1 could not be */
extern int vexx_bug_report(const char *graphics);          /* main.c */

/* The controls page: one row per Xbox control, then these. */
enum { C_DIAG = INPUT_CONTROL_COUNT, C_RESET, C_BACK, C_COUNT };
/* The controller page: one row per pad control, the four stick axes, these. */
enum { P_AXES = INPUT_PAD_CONTROL_COUNT, P_RUMBLE = P_AXES + 4, P_TEST, P_RESET, P_BACK, P_COUNT };
#define C_ROWS 15                       /* rows shown at once; the lists scroll */
enum { PAGE_SETTINGS, PAGE_KEYS, PAGE_PAD, PAGE_LEVELS };
static int s_page;
static int s_ctl_sel, s_ctl_top;        /* row and first row shown, any list page */
static int s_bind_wait = -1;            /* control waiting for a key, else -1 */
static int s_bind_add;                  /* ...to add to its keys rather than replace them */
static int s_quit_armed;                /* "Quit to desktop" pressed once */

static const char *const k_ctl_label[INPUT_CONTROL_COUNT] = {
    "D-pad up", "D-pad down", "D-pad left", "D-pad right",
    "Start", "Back", "Left stick click", "Right stick click",
    "A", "B", "X", "Y", "Black", "White", "Left trigger", "Right trigger",
    "Left stick up", "Left stick down", "Left stick left", "Left stick right",
    "Right stick up", "Right stick down", "Right stick left", "Right stick right",
};

/* ---- controller page ---- */

static int s_pad_wait = -1;             /* pad control waiting for a button, else -1 */
static int s_pad_phase;                 /* 0 let go first, 1 press, 2 let go after */
static ULONGLONG s_rumble_until;        /* the rumble test stops then */

static const char *const k_pad_axis[4] = { "left_x", "left_y", "right_x", "right_y" };
static const char *const k_pad_axis_label[4] = {
    "Left stick left/right", "Left stick up/down", "Right stick left/right", "Right stick up/down",
};

/* A real pad's button for a control: its shoulders are Black and White. */
static const char *pad_button_label(int c)
{
    return c == INPUT_BLACK ? "Left shoulder" : c == INPUT_WHITE ? "Right shoulder" : k_ctl_label[c];
}

/* s_pad_remap ("a=b, b=a") as an array: the button each control comes from. */
static void pad_map_get(int src[INPUT_PAD_CONTROL_COUNT])
{
    char buf[sizeof s_pad_remap], *tok, *save = NULL;
    int i;
    for (i = 0; i < INPUT_PAD_CONTROL_COUNT; i++) src[i] = i;
    snprintf(buf, sizeof buf, "%s", s_pad_remap);
    for (tok = strtok_s(buf, ",; ", &save); tok; tok = strtok_s(NULL, ",; ", &save)) {
        char *eq = strchr(tok, '=');
        int d, f;
        if (!eq) continue;
        *eq = 0;
        d = xbox_InputMap_ControlFromName(tok);
        f = xbox_InputMap_ControlFromName(eq + 1);
        if (d >= 0 && d < INPUT_PAD_CONTROL_COUNT && f >= 0 && f < INPUT_PAD_CONTROL_COUNT) src[d] = f;
    }
}

/* Use the layout now and keep it. */
static void pad_apply(void)
{
    _putenv_s("RECOMP_PAD_REMAP", s_pad_remap);
    _putenv_s("RECOMP_PAD_INVERT", s_pad_invert);
    xbox_InputPadReload();
    settings_save();
    s_menu_dirty = 1;
}

static void pad_map_set(const int src[INPUT_PAD_CONTROL_COUNT])
{
    size_t n = 0;
    int i;
    s_pad_remap[0] = 0;
    for (i = 0; i < INPUT_PAD_CONTROL_COUNT; i++)
        if (src[i] != i && n + 32 < sizeof s_pad_remap)
            n += (size_t)snprintf(s_pad_remap + n, sizeof s_pad_remap - n, "%s%s=%s", n ? "," : "",
                                  xbox_InputMap_ControlName(i), xbox_InputMap_ControlName(src[i]));
    pad_apply();
}

static void pad_invert_toggle(int axis)
{
    int on[4], i;
    for (i = 0; i < 4; i++) on[i] = strstr(s_pad_invert, k_pad_axis[i]) != NULL;
    on[axis] = !on[axis];
    s_pad_invert[0] = 0;
    for (i = 0; i < 4; i++)
        if (on[i]) {
            if (s_pad_invert[0]) strcat(s_pad_invert, ",");
            strcat(s_pad_invert, k_pad_axis[i]);
        }
    pad_apply();
}

static void pad_wait_end(void)
{
    s_pad_wait = -1;
    s_pad_phase = 2;                    /* the title gets the pad back once it is let go */
    s_menu_dirty = 1;
}

/* Every few ms while the window is pumped: the button being waited for, and
 * the end of the rumble test. */
static void pad_page_poll(void)
{
    if (s_rumble_until && GetTickCount64() >= s_rumble_until) {
        XBOX_VIBRATION v;
        memset(&v, 0, sizeof v);
        s_rumble_until = 0;
        xbox_InputSetState(0, &v);
        xbox_InputPadRumbleEnable(s_rumble);
    }
    if (s_pad_wait < 0 && s_pad_phase != 2) return;
    {
        int h = xbox_InputPadHeld();
        if (s_pad_phase == 2) {
            if (h < 0) { s_pad_phase = 0; xbox_InputPadCapture(0); }
        } else if (h == -2 || !s_menu_open || s_page != PAGE_PAD) {
            pad_wait_end();
        } else if (s_pad_phase == 0) {
            if (h == -1) s_pad_phase = 1;
        } else if (h >= 0) {
            int src[INPUT_PAD_CONTROL_COUNT];
            pad_map_get(src);
            src[s_pad_wait] = h;
            pad_map_set(src);
            pad_wait_end();
        }
    }
}

static void pad_line(int item, char *buf, size_t n)
{
    if (item < P_AXES) {
        int src[INPUT_PAD_CONTROL_COUNT];
        pad_map_get(src);
        snprintf(buf, n, "%-18s %s", k_ctl_label[item],
                 item == s_pad_wait ? "press a button..." : pad_button_label(src[item]));
    } else if (item < P_RUMBLE) {
        snprintf(buf, n, "%-23s < %s >", k_pad_axis_label[item - P_AXES],
                 strstr(s_pad_invert, k_pad_axis[item - P_AXES]) ? "Inverted" : "Normal");
    } else if (item == P_RUMBLE) {
        snprintf(buf, n, "%-23s < %s >", "Rumble", s_rumble ? "On" : "Off");
    } else if (item == P_TEST) {
        snprintf(buf, n, xbox_InputPadHeld() == -2 ? "Test rumble  (no controller found)" : "Test rumble");
    } else if (item == P_RESET) {
        snprintf(buf, n, "Reset the controller to the defaults");
    } else {
        snprintf(buf, n, "Back");
    }
}

/* ---- level select page ----
 *
 * The levels the disc's Game.txt lists. The switch itself is the game's own
 * (recomp_manual.c, on the game's thread): booting a level directly instead
 * would skip the setup its pause menu needs. */
#define MAX_LEVELS 128
typedef struct { char path[128], name[80]; int title, at; } LevelRow;
static LevelRow s_lv[MAX_LEVELS];
static int s_lv_count = -1;
extern int  vexx_level_request(const char *path);   /* 1 taken */
extern int  vexx_level_state(void);                 /* 0 ready, 1 no game running, 2 paused, 3 changing */

/* The title the game shows on entering each file, read off the screen: the same
 * in tours of all levels in different orders. The disc's folders (world1/level3)
 * are an older plan and do not match. A file that is not here shows whatever
 * the level before it did. */
static const struct { const char *title, *files; } k_level_title[] = {
    { "Timberdale",          " ac1 hallofheroes tower_1 tower_2 tower_3 " },
    { "Dragonreach",         " dragonsreach ribcity ruins sand_minaret " },
    { "The Neverglades",     " ac3 temple hiddencity fish_pond " },
    { "Tempest Peak Manor",  " castle_interior clock_interior down_the_drain piano_interior sundialworld " },
    { "The Below",           " lower_island h2o_sculpture panic_room podling_garden sumo_midboss "
                             "inside_leviathan inside_ghost_ship inside_volcano " },
    { "Daggercrag",          " daggercrag monestary mummyarena risingarena block_puzzle lighthouse " },
    { "Summit of the Sages", " world3_ext mechhead_interior waterhead_interior escher_1 escher_2 escher_3 "
                             "escher_4 escher_5 escher_6 pyramid_below sundial " },
    { "Frostblight Mill",    " world6 ice_slide igloo_inside labyrinth_maze windmill_inside catacombs " },
    { "Citadel of Shadows",  " citadelexterior level3 theheart compass " },
    { "Sundial Rift",        " w4_sundial sundial6 " },
    { "Shadowrealm",         " endgamefinal " },
    { "Other",               "" },
};
#define LEVEL_TITLES ((int)(sizeof k_level_title / sizeof *k_level_title))

static int level_title(const char *base, size_t n)
{
    char word[64];
    int i;
    snprintf(word, sizeof word, " %.*s ", (int)n, base);
    for (i = 0; i < LEVEL_TITLES - 1; i++)
        if (strstr(k_level_title[i].files, word)) break;
    return i;
}

static int level_order(const void *a, const void *b)
{
    int d = ((const LevelRow *)a)->title - ((const LevelRow *)b)->title;
    return d ? d : ((const LevelRow *)a)->at - ((const LevelRow *)b)->at;
}

static void levels_load(void)
{
    extern const char *vexx_game_dir(void);
    char file[MAX_PATH], line[256];
    FILE *f;
    if (s_lv_count >= 0) return;
    s_lv_count = 0;
    snprintf(file, sizeof file, "%s\\Game.txt", vexx_game_dir());
    f = fopen(file, "r");
    if (!f) return;
    while (s_lv_count < MAX_LEVELS && fgets(line, sizeof line, f)) {
        char *p, *e, *base, *w, *o;
        if (strncmp(line, "*Level", 6) || !(p = strchr(line, '"')) || !(e = strchr(++p, '"'))) continue;
        *e = 0;
        if (e - p < 5 || (size_t)(e - p) >= sizeof s_lv[0].path || _stricmp(e - 4, ".atr")) continue;
        _strlwr(p);
        /* The six worlds: not the menus and HUD pieces, the two-player games
         * (they need their match set up), cutscene stages or PS2 leftovers,
         * nor training_level_portal, a joining piece that is black alone. */
        if (!(w = strstr(p, "\\world")) || w[6] < '1' || w[6] > '6' || strstr(p, "ps2")
            || strstr(p, "_bak") || strstr(p, "gate_cinema") || strstr(p, "gate_beta")
            || strstr(p, "training_level_portal")) continue;
        base = strrchr(p, '\\') + 1;
        s_lv[s_lv_count].title = level_title(base, strlen(base) - 4);
        s_lv[s_lv_count].at = s_lv_count;
        snprintf(s_lv[s_lv_count].path, sizeof s_lv[0].path, "%s", p);
        snprintf(s_lv[s_lv_count].name, sizeof s_lv[0].name, "%-21s%.*s",
                 k_level_title[s_lv[s_lv_count].title].title, (int)strlen(base) - 4, base);
        o = s_lv[s_lv_count].name + 21;
        if (*o >= 'a' && *o <= 'z') *o -= 32;
        for (; *o; o++) if (*o == '_') *o = ' ';
        s_lv_count++;
    }
    fclose(f);
    qsort(s_lv, s_lv_count, sizeof s_lv[0], level_order);
}

static void level_line(int item, char *buf, size_t n)
{
    snprintf(buf, n, "%s", item < s_lv_count ? s_lv[item].name : "Back");
}

static int page_rows(void)
{
    return s_page == PAGE_KEYS ? C_COUNT : s_page == PAGE_PAD ? P_COUNT
         : s_page == PAGE_LEVELS ? s_lv_count + 1 : M_COUNT;
}

static void page_open(int page)
{
    if (page == PAGE_LEVELS) levels_load();
    s_page = page;
    s_ctl_sel = s_ctl_top = 0;
    s_bind_wait = -1;
    s_menu_dirty = 1;
}

/* Leaving: "Quit to desktop" or the window closed. The window goes away at once,
 * but the program only ends once the game has not touched a file for a second,
 * so that a save being written is finished (6 s at most). The game needs its
 * frames drawn meanwhile, so another thread does the waiting. */
#define QUIT_QUIET_MS 1000
#define QUIT_LIMIT_MS 6000
static volatile LONG s_quitting;

static DWORD WINAPI quit_thread(LPVOID unused)
{
    ULONGLONG t0 = GetTickCount64(), t;
    (void)unused;
    while (xbox_FileQuietMs() < QUIT_QUIET_MS && GetTickCount64() - t0 < QUIT_LIMIT_MS) Sleep(20);
    t = GetTickCount64() - t0;
    if (t > 100) fprintf(stderr, "[GPU11] waited %u ms for the game's files\n", (unsigned)t);
    fflush(stdout);
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}

static void app_quit(const char *why)
{
    HANDLE h;
    if (InterlockedExchange(&s_quitting, 1)) return;
    fprintf(stderr, "[GPU11] %s: exiting\n", why);
    xa2_set_volume(0.0f);
    if (s_hwnd) ShowWindow(s_hwnd, SW_HIDE);
    h = CreateThread(NULL, 0, quit_thread, NULL, 0, NULL);
    if (!h) quit_thread(NULL);
    else CloseHandle(h);
}

/* Hand control c's keys to the input layer now and keep them in the ini. */
static void key_apply(int c)
{
    const char *name = xbox_InputMap_ControlName(c);
    char var[48] = "RECOMP_KEY_";
    size_t n = strlen(var), i;
    if (!name) return;
    for (i = 0; name[i] && n + 1 < sizeof var; i++)
        var[n++] = (char)(name[i] >= 'a' && name[i] <= 'z' ? name[i] - 32 : name[i]);
    var[n] = 0;
    _putenv_s(var, s_keys[c]);
    settings_path();
    WritePrivateProfileStringA("keys", name, s_keys[c], s_ini);
    xbox_InputKeyboardReload();
}

/* The key (or mouse button) vk pressed for the control s_bind_wait. */
static void key_bind(int vk)
{
    int c = s_bind_wait;
    const char *kn = xbox_InputMap_KeyName(vk);
    s_bind_wait = -1;
    s_menu_dirty = 1;
    if (c < 0 || c >= INPUT_CONTROL_COUNT || !kn) return;
    if (s_bind_add && strcmp(s_keys[c], "none") && s_keys[c][0]) {
        InputBindings b;
        memset(&b, 0, sizeof b);
        xbox_InputMap_BindingsParse(&b, c, s_keys[c]);
        if (b.count[c] < INPUT_BINDINGS_PER_CONTROL) {
            int k, have = 0;
            for (k = 0; k < b.count[c]; k++) if (b.key[c][k] == vk) have = 1;
            if (!have) b.key[c][b.count[c]++] = (uint8_t)vk;
        }
        if (!xbox_InputMap_BindingsFormat(&b, c, s_keys[c], sizeof s_keys[c]))
            snprintf(s_keys[c], sizeof s_keys[c], "%s", kn);
    } else {
        snprintf(s_keys[c], sizeof s_keys[c], "%s", kn);
    }
    key_apply(c);
}

static void keys_reset_all(void)
{
    char def[INPUT_CONTROL_COUNT][64];
    int c;
    keys_defaults(def);
    for (c = 0; c < INPUT_CONTROL_COUNT; c++) {
        snprintf(s_keys[c], sizeof s_keys[c], "%s", def[c]);
        key_apply(c);
    }
}

static void key_diag_toggle(void)
{
    snprintf(s_key_diag, sizeof s_key_diag, "%s", strcmp(s_key_diag, "full") ? "full" : "round");
    _putenv_s("RECOMP_KEY_DIAGONAL", s_key_diag);
    settings_path();
    WritePrivateProfileStringA("keys", "diagonal", s_key_diag, s_ini);
    xbox_InputKeyboardReload();
}

/* Window width for one step of window_scale: 640 for 4:3, 853 for 16:9. */
static int window_unit_w(void) { return s_set.aspect == ASPECT_16_9 ? 853 : 640; }

static void client_for_scale(int ws, int *cw, int *ch)
{
    RECT wa;
    int uw = window_unit_w();
    *cw = uw * ws; *ch = 480 * ws;
    if (SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0)) {
        int maxw = (wa.right - wa.left) - 40, maxh = (wa.bottom - wa.top) - 80;
        while ((*cw > maxw || *ch > maxh) && ws > 1) { ws--; *cw = uw * ws; *ch = 480 * ws; }
    }
}

static void win_apply_size(void)
{
    RECT r;
    int cw, ch;
    if (!s_hwnd || s_is_fullscreen) return;
    client_for_scale(s_set.window_scale, &cw, &ch);
    r.left = 0; r.top = 0; r.right = cw; r.bottom = ch;
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    SetWindowPos(s_hwnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    s_resize_pending = 1;
}

static void win_set_fullscreen(int on)
{
    if (!s_hwnd || on == s_is_fullscreen) return;
    if (on) {
        MONITORINFO mi;
        GetWindowRect(s_hwnd, &s_win_rect);
        memset(&mi, 0, sizeof mi);
        mi.cbSize = sizeof mi;
        GetMonitorInfoA(MonitorFromWindow(s_hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongA(s_hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(s_hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        SetWindowLongA(s_hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPos(s_hwnd, NULL, s_win_rect.left, s_win_rect.top,
                     s_win_rect.right - s_win_rect.left, s_win_rect.bottom - s_win_rect.top,
                     SWP_FRAMECHANGED | SWP_NOZORDER | SWP_SHOWWINDOW);
    }
    s_is_fullscreen = on;
    s_resize_pending = 1;
}

static int display_hz(void);

/* The caps the menu steps through, in order: the usual ones, and half the
 * display's rate where that is above 60. 60 on a 144 Hz display shows frames for
 * two refreshes and three by turns; 72 is even. */
static int cap_list(int caps[5])
{
    int half = (display_hz() + 1) / 2, n = 0;
    caps[n++] = 0; caps[n++] = 30; caps[n++] = 60;
    if (half > 61 && half < 119) caps[n++] = half;
    caps[n++] = 120;
    return n;
}

static void menu_change(int item, int dir)
{
    int caps[5], i, n;
    switch (item) {
    case M_RES:
        s_set.res_scale = (s_set.res_scale - 1 + 4 + dir) % 4 + 1;
        s_pending_targets = 1;
        break;
    case M_FILTER:
        s_set.filter = (s_set.filter + FILT_COUNT + dir) % FILT_COUNT;
        s_pending_tex = 1;
        break;
    case M_AA:
        s_set.msaa = dir > 0 ? (s_set.msaa == 8 ? 1 : s_set.msaa * 2) : (s_set.msaa == 1 ? 8 : s_set.msaa / 2);
        s_pending_targets = 1;
        break;
    case M_VSYNC:
        s_set.vsync = !s_set.vsync;
        break;
    case M_FPS:
        n = cap_list(caps);
        for (i = 0; i < n && caps[i] != s_set.fps_cap; i++) {}
        if (i == n) i = 2;
        s_set.fps_cap = caps[(i + n + dir) % n];
        s_next_frame.QuadPart = 0;
        break;
    case M_FULL:
        s_set.fullscreen = !s_set.fullscreen;
        win_set_fullscreen(s_set.fullscreen);
        break;
    case M_WSIZE:
        s_set.window_scale = (s_set.window_scale - 1 + 4 + dir) % 4 + 1;
        win_apply_size();
        break;
    case M_ASPECT:
        s_set.aspect = (s_set.aspect + ASPECT_COUNT + dir) % ASPECT_COUNT;
        if (!s_set.fullscreen) win_apply_size();   /* 16:9 widens the window */
        break;
    case M_VOLUME:
        s_volume = clampi(s_volume + dir * 10, 0, 100);
        xa2_set_volume(s_volume / 100.0f);
        break;
    case M_AUDIO:
        s_surround = !s_surround;
        break;
    case M_LANG:
        s_language = (s_language + LANG_COUNT + dir) % LANG_COUNT;
        break;
    case M_BACK:
        s_background = (s_background + BG_COUNT + dir) % BG_COUNT;
        break;
    default:
        return;
    }
    settings_save();
    s_menu_dirty = 1;
}

static void menu_line(int item, char *buf, size_t n)
{
    static const char *const fnames[FILT_COUNT] = { "Point (sharp)", "Bilinear", "Anisotropic 4x", "Anisotropic 16x" };
    char cap[48];
    switch (item) {
    case M_RES:    snprintf(buf, n, "Resolution scale   < %dx  (%dx%d) >", s_set.res_scale,
                            640 * s_set.res_scale, 480 * s_set.res_scale); break;
    case M_AA:
        if (s_set.msaa > 1) snprintf(buf, n, "Anti-aliasing      < %dx >", s_set.msaa);
        else snprintf(buf, n, "Anti-aliasing      < Off >");
        break;
    case M_FILTER: snprintf(buf, n, "Texture filtering  < %s >", fnames[s_set.filter]); break;
    case M_VSYNC:  snprintf(buf, n, "VSync              < %s >", s_set.vsync ? "On" : "Off"); break;
    case M_FPS:
        if (s_set.fps_cap) snprintf(cap, sizeof cap, "%d fps%s", s_set.fps_cap,
                                    s_set.fps_cap > 60 && s_set.fps_cap == (display_hz() + 1) / 2 ? ", even on this display" : "");
        else snprintf(cap, sizeof cap, "Uncapped");
        snprintf(buf, n, "Frame rate cap     < %s >", cap); break;
    case M_FULL:   snprintf(buf, n, "Display mode       < %s >", s_set.fullscreen ? "Fullscreen" : "Windowed"); break;
    case M_WSIZE:  snprintf(buf, n, "Window size        < %dx  (%dx%d) >", s_set.window_scale,
                            window_unit_w() * s_set.window_scale, 480 * s_set.window_scale); break;
    case M_ASPECT: snprintf(buf, n, "Aspect ratio       < %s >", s_set.aspect == ASPECT_STRETCH ? "Stretch to window"
                                     : s_set.aspect == ASPECT_16_9 ? "16:9" : "4:3"); break;
    case M_VOLUME: snprintf(buf, n, "Sound volume       < %d%% >", s_volume); break;
    case M_AUDIO: {
        const char *now = getenv("RECOMP_AUDIO_SURROUND");
        int live = now && *now && *now != '0';
        snprintf(buf, n, "Sound output       < %s >%s", s_surround ? "Surround 5.1" : "Stereo",
                 live != s_surround ? "  (next start)" : "");
        break;
    }
    case M_LANG: {
        const char *now = getenv("VEXX_LANGUAGE");
        snprintf(buf, n, "Language           < %s >%s", k_lang_name[s_language],
                 _stricmp(now && *now ? now : k_lang[0], k_lang[s_language]) ? "  (next start)" : "");
        break;
    }
    case M_BACK:   snprintf(buf, n, "In the background  < %s >", k_bg_name[s_background]); break;
    case M_CONTROLS: snprintf(buf, n, "Keyboard controls..."); break;
    case M_PAD:    snprintf(buf, n, "Controller controls..."); break;
    case M_LEVELS: snprintf(buf, n, "Level select..."); break;
    case M_REPORT: snprintf(buf, n, !s_report ? "Make a bug report file"
                                  : s_report > 0 ? "Written: vexx_bug_report.txt"
                                                 : "Could not write the report"); break;
    case M_QUIT:   snprintf(buf, n, s_quit_armed ? "Quit to desktop?  Enter again to quit"
                                                 : "Quit to desktop"); break;
    default:       snprintf(buf, n, "Close"); break;
    }
}

static void ctl_line(int item, char *buf, size_t n)
{
    if (item < INPUT_CONTROL_COUNT) {
        if (item == s_bind_wait)
            snprintf(buf, n, "%-18s %s", k_ctl_label[item], s_bind_add ? "add: press a key..." : "press a key...");
        else
            snprintf(buf, n, "%-18s %s", k_ctl_label[item], s_keys[item]);
    } else if (item == C_DIAG) {
        snprintf(buf, n, "%-18s < %s >", "Stick diagonals", strcmp(s_key_diag, "full") ? "Round" : "Full");
    } else if (item == C_RESET) {
        snprintf(buf, n, "Reset all keys to the defaults");
    } else {
        snprintf(buf, n, "Back");
    }
}

/* Moving about a list page; 0 when vk is not one of those keys. */
static int list_key(WPARAM vk)
{
    int n = page_rows();
    switch (vk) {
    case VK_UP:    s_ctl_sel = (s_ctl_sel + n - 1) % n; break;
    case VK_DOWN:  s_ctl_sel = (s_ctl_sel + 1) % n; break;
    case VK_PRIOR: s_ctl_sel = s_ctl_sel >= C_ROWS ? s_ctl_sel - C_ROWS : 0; break;
    case VK_NEXT:  s_ctl_sel = s_ctl_sel + C_ROWS < n ? s_ctl_sel + C_ROWS : n - 1; break;
    case VK_ESCAPE:
    case VK_BACK:  page_open(PAGE_SETTINGS); break;
    default: return 0;
    }
    if (s_ctl_sel < s_ctl_top) s_ctl_top = s_ctl_sel;
    if (s_ctl_sel >= s_ctl_top + C_ROWS) s_ctl_top = s_ctl_sel - C_ROWS + 1;
    s_menu_dirty = 1;
    return 1;
}

static void ctl_key(WPARAM vk)
{
    switch (vk) {
    case VK_RETURN:
    case VK_SPACE:
    case VK_RIGHT:
        if (s_ctl_sel < INPUT_CONTROL_COUNT) {
            s_bind_wait = s_ctl_sel;
            s_bind_add = vk == VK_RIGHT;
            xbox_InputKeysClear();
        } else if (s_ctl_sel == C_DIAG) {
            key_diag_toggle();
        } else if (s_ctl_sel == C_RESET && vk != VK_RIGHT) {
            keys_reset_all();
        } else if (s_ctl_sel == C_BACK && vk != VK_RIGHT) {
            page_open(PAGE_SETTINGS);
        }
        break;
    case VK_LEFT:
        if (s_ctl_sel == C_DIAG) key_diag_toggle();
        break;
    case VK_DELETE:
        if (s_ctl_sel < INPUT_CONTROL_COUNT) {
            snprintf(s_keys[s_ctl_sel], sizeof s_keys[s_ctl_sel], "none");
            key_apply(s_ctl_sel);
        }
        break;
    default:
        break;
    }
    s_menu_dirty = 1;
}

static void pad_key(WPARAM vk)
{
    int enter = vk == VK_RETURN || vk == VK_SPACE, side = vk == VK_LEFT || vk == VK_RIGHT;
    int src[INPUT_PAD_CONTROL_COUNT];
    s_menu_dirty = 1;
    if (s_ctl_sel < P_AXES) {
        if (enter) {
            if (xbox_InputPadHeld() == -2) return;       /* no controller to press */
            s_pad_wait = s_ctl_sel;
            s_pad_phase = 0;
            xbox_InputPadCapture(1);
        } else if (side) {                               /* or pick it from here */
            pad_map_get(src);
            src[s_ctl_sel] = (src[s_ctl_sel] + INPUT_PAD_CONTROL_COUNT + (vk == VK_RIGHT ? 1 : -1))
                             % INPUT_PAD_CONTROL_COUNT;
            pad_map_set(src);
        } else if (vk == VK_DELETE) {
            pad_map_get(src);
            src[s_ctl_sel] = s_ctl_sel;
            pad_map_set(src);
        }
    } else if (s_ctl_sel < P_RUMBLE) {
        if (enter || side) pad_invert_toggle(s_ctl_sel - P_AXES);
    } else if (s_ctl_sel == P_RUMBLE) {
        if (enter || side) {
            s_rumble = !s_rumble;
            xbox_InputPadRumbleEnable(s_rumble);
            settings_save();
        }
    } else if (s_ctl_sel == P_TEST) {
        if (enter) {
            XBOX_VIBRATION v;
            v.wLeftMotorSpeed = v.wRightMotorSpeed = 0xC000;
            xbox_InputPadRumbleEnable(1);
            xbox_InputSetState(0, &v);
            s_rumble_until = GetTickCount64() + 600;
        }
    } else if (s_ctl_sel == P_RESET) {
        if (enter) {
            s_pad_remap[0] = s_pad_invert[0] = 0;
            pad_apply();
        }
    } else if (enter) {
        page_open(PAGE_SETTINGS);
    }
}

static void level_key(WPARAM vk)
{
    if (vk != VK_RETURN && vk != VK_SPACE) return;
    if (s_ctl_sel >= s_lv_count) { page_open(PAGE_SETTINGS); return; }
    if (vexx_level_request(s_lv[s_ctl_sel].path)) { s_page = PAGE_SETTINGS; s_menu_open = 0; }
    s_menu_dirty = 1;
}

static void report_make(void)
{
    char info[256] = "Graphics: unknown";
    IDXGIDevice *xd = NULL;
    IDXGIAdapter *ad = NULL;
    DXGI_ADAPTER_DESC desc;

    if (s_dev && SUCCEEDED(ID3D11Device_QueryInterface(s_dev, &IID_IDXGIDevice, (void **)&xd))
        && SUCCEEDED(IDXGIDevice_GetAdapter(xd, &ad)) && SUCCEEDED(IDXGIAdapter_GetDesc(ad, &desc)))
        snprintf(info, sizeof info, "Graphics: %ls (%u MB), picture %ux%u, display %d Hz",
                 desc.Description, (unsigned)(desc.DedicatedVideoMemory >> 20), s_bbw, s_bbh, display_hz());
    if (ad) IDXGIAdapter_Release(ad);
    if (xd) IDXGIDevice_Release(xd);
    s_report = vexx_bug_report(info) ? 1 : -1;
}

static void menu_key(WPARAM vk)
{
    if (s_page != PAGE_SETTINGS) {
        if (s_pad_wait >= 0) {                  /* a key instead of a button: never mind */
            pad_wait_end();
            return;
        }
        if (list_key(vk)) return;
        if (s_page == PAGE_KEYS) ctl_key(vk);
        else if (s_page == PAGE_PAD) pad_key(vk);
        else level_key(vk);
        return;
    }
    if (vk != VK_RETURN && vk != VK_SPACE && s_quit_armed) {
        s_quit_armed = 0;
        s_menu_dirty = 1;
    }
    switch (vk) {
    case VK_UP:     s_menu_sel = (s_menu_sel + M_COUNT - 1) % M_COUNT; s_menu_dirty = 1; break;
    case VK_DOWN:   s_menu_sel = (s_menu_sel + 1) % M_COUNT; s_menu_dirty = 1; break;
    case VK_LEFT:   menu_change(s_menu_sel, -1); break;
    case VK_RIGHT:  menu_change(s_menu_sel, +1); break;
    case VK_RETURN:
    case VK_SPACE:
        if (s_menu_sel == M_CLOSE) s_menu_open = 0;
        else if (s_menu_sel == M_QUIT) {
            if (s_quit_armed) app_quit("quit from the menu");
            s_quit_armed = 1;
            s_menu_dirty = 1;
        } else if (s_menu_sel == M_CONTROLS) page_open(PAGE_KEYS);
        else if (s_menu_sel == M_PAD) page_open(PAGE_PAD);
        else if (s_menu_sel == M_LEVELS) page_open(PAGE_LEVELS);
        else if (s_menu_sel == M_REPORT) {
            report_make();
            s_menu_dirty = 1;
        }
        else menu_change(s_menu_sel, +1);
        break;
    case VK_ESCAPE: s_menu_open = 0; break;
    default: break;
    }
}

static void key_to_game(WPARAM w, LPARAM l, int down)
{
    int side;
    xbox_InputKeySet((int)w, down);
    side = xbox_InputWin32SideVk((int)w, (uint32_t)l);
    if (side) xbox_InputKeySet(side, down);
    if (!down && w == VK_SHIFT) {        /* one key-up for both Shifts */
        xbox_InputKeySet(VK_LSHIFT, 0);
        xbox_InputKeySet(VK_RSHIFT, 0);
    }
}

static LRESULT CALLBACK win_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    int first = !(l & (1 << 30));
    switch (m) {
    case WM_CLOSE:
    case WM_DESTROY:
        app_quit("window closed");
        return 0;
    case WM_SIZE:
        s_resize_pending = 1;
        return 0;
    case WM_SETCURSOR:
        /* No arrow over the picture in fullscreen; nothing here takes a click. */
        if (s_is_fullscreen && LOWORD(l) == HTCLIENT) { SetCursor(NULL); return TRUE; }
        break;
    case WM_KILLFOCUS:
        xbox_InputKeysClear();
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        /* The controls page is waiting for a key: this one, whatever it is
         * (Esc or F10 cancels). */
        if (s_menu_open && s_bind_wait >= 0) {
            if (first) {
                if (w == VK_ESCAPE || w == VK_F10) { s_bind_wait = -1; s_menu_dirty = 1; }
                else key_bind((int)w);
            }
            return 0;
        }
        /* Comparison switches: F8 turns the register combiners off and on,
         * F9 the fourth texture stage. */
        if ((w == VK_F8 || w == VK_F9) && m == WM_KEYDOWN) {
            if (first) {
                if (w == VK_F8) { s_rc_off = !s_rc_off; textures_flush(); }   /* G8B8 decodes differently */
                else            s_rc_stage3 = !s_rc_stage3;
                fprintf(stderr, "[GPU11] combiners %s, stage 3 %s\n",
                        s_rc_off ? "OFF" : "on", s_rc_stage3 ? "ON" : "off");
            }
            return 0;
        }
        if (w == VK_F10) {                /* F10 is a system key: never let it reach DefWindowProc */
            if (first) {
                s_menu_open = !s_menu_open;
                s_menu_dirty = 1;
                xbox_InputKeysClear();
            }
            return 0;
        }
        if ((w == VK_F11 && first) || (m == WM_SYSKEYDOWN && w == VK_RETURN && (l & (1 << 29)))) {
            if (first) {
                s_set.fullscreen = !s_is_fullscreen;
                win_set_fullscreen(s_set.fullscreen);
                settings_save();
                s_menu_dirty = 1;
            }
            return 0;
        }
        if (s_menu_open) {
            menu_key(w);
            return 0;
        }
        key_to_game(w, l, 1);
        return m == WM_SYSKEYDOWN ? DefWindowProcA(h, m, w, l) : 0;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        if (w == VK_F10) return 0;
        if (!s_menu_open) key_to_game(w, l, 0);
        return m == WM_SYSKEYUP ? DefWindowProcA(h, m, w, l) : 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONUP:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP:
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: {
        int down = 0, vk = xbox_InputWin32MouseVk(m, (uint32_t)w, &down);
        if (vk && down && s_menu_open && s_bind_wait >= 0) key_bind(vk);
        if (vk && !s_menu_open) xbox_InputKeySet(vk, down);
        if (down) SetCapture(h);
        else if (!(w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2)))
            ReleaseCapture();
        return m == WM_XBUTTONDOWN || m == WM_XBUTTONUP ? TRUE : 0;
    }
    default:
        break;
    }
    return DefWindowProcA(h, m, w, l);
}

static void swap_resize(void)
{
    RECT cr;
    UINT w, h;
    ID3D11Texture2D *bb = NULL;

    GetClientRect(s_hwnd, &cr);
    w = (UINT)(cr.right - cr.left);
    h = (UINT)(cr.bottom - cr.top);
    if (!w || !h) return;                       /* minimised: stay pending */
    if (s_bb_rtv) { ID3D11RenderTargetView_Release(s_bb_rtv); s_bb_rtv = NULL; }
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    if (FAILED(IDXGISwapChain_ResizeBuffers(s_chain, 0, w, h, DXGI_FORMAT_UNKNOWN, 0)))
        return;
    if (SUCCEEDED(IDXGISwapChain_GetBuffer(s_chain, 0, &IID_ID3D11Texture2D, (void **)&bb))) {
        ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)bb, NULL, &s_bb_rtv);
        ID3D11Texture2D_Release(bb);
    }
    s_bbw = w; s_bbh = h;
    s_resize_pending = 0;
}

static int win_create(void)
{
    WNDCLASSA wc;
    RECT r;
    int cw, ch;
    IDXGIDevice *xd = NULL;
    IDXGIAdapter *ad = NULL;
    IDXGIFactory *fac = NULL;
    DXGI_SWAP_CHAIN_DESC sd;
    HRESULT hr;

    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = win_proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "VexxPortWindow";
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassA(&wc);

    client_for_scale(s_set.window_scale, &cw, &ch);
    r.left = 0; r.top = 0; r.right = cw; r.bottom = ch;
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    s_hwnd = CreateWindowExA(0, "VexxPortWindow", "Vexx   (F10 settings, F11 fullscreen)",
                             WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (!s_hwnd) {
        fprintf(stderr, "[GPU11] CreateWindow failed (%lu)\n", GetLastError());
        return 0;
    }
    ShowWindow(s_hwnd, SW_SHOW);

    hr = ID3D11Device_QueryInterface(s_dev, &IID_IDXGIDevice, (void **)&xd);
    if (SUCCEEDED(hr)) hr = IDXGIDevice_GetAdapter(xd, &ad);
    if (SUCCEEDED(hr)) hr = IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory, (void **)&fac);
    if (SUCCEEDED(hr)) {
        memset(&sd, 0, sizeof sd);
        sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.OutputWindow = s_hwnd;
        sd.Windowed = TRUE;
        /* Flip model first. The old bit-blt model (DISCARD) makes DWM copy
         * every frame into its own surface, which adds a frame of latency
         * and uneven frame times in a window, and keeps borderless
         * fullscreen from getting a direct flip. FLIP_DISCARD needs Windows
         * 10, FLIP_SEQUENTIAL Windows 8; Windows 7 falls back to DISCARD.
         * Each frame clears the whole back buffer, so the undefined contents
         * flip-model buffers come back with are never shown. */
        {
            static const DXGI_SWAP_EFFECT k_fx[] = {
                (DXGI_SWAP_EFFECT)4 /* FLIP_DISCARD */,
                (DXGI_SWAP_EFFECT)3 /* FLIP_SEQUENTIAL */,
                DXGI_SWAP_EFFECT_DISCARD };
            static const char *const k_fxn[] = { "flip-discard", "flip-sequential", "blt-discard" };
            int k;
            for (k = 0; k < 3; k++) {
                sd.SwapEffect = k_fx[k];
                hr = IDXGIFactory_CreateSwapChain(fac, (IUnknown *)s_dev, &sd, &s_chain);
                if (SUCCEEDED(hr)) {
                    fprintf(stderr, "[GPU11] swap chain: %s\n", k_fxn[k]);
                    break;
                }
            }
        }
        if (SUCCEEDED(hr))
            IDXGIFactory_MakeWindowAssociation(fac, s_hwnd, DXGI_MWA_NO_ALT_ENTER);
        /* At most one frame queued ahead of the display: the default of 3
         * is up to 50 ms of input lag at 60 Hz, and this renderer is never
         * GPU-bound enough to need the queue. */
        {
            IDXGIDevice1 *xd1 = NULL;
            if (SUCCEEDED(ID3D11Device_QueryInterface(s_dev, &IID_IDXGIDevice1, (void **)&xd1))) {
                IDXGIDevice1_SetMaximumFrameLatency(xd1, 1);
                IDXGIDevice1_Release(xd1);
            }
        }
    }
    if (fac) IDXGIFactory_Release(fac);
    if (ad) IDXGIAdapter_Release(ad);
    if (xd) IDXGIDevice_Release(xd);
    if (FAILED(hr) || !s_chain) {
        fprintf(stderr, "[GPU11] swap chain failed (0x%08lX)\n", (unsigned long)hr);
        DestroyWindow(s_hwnd);
        s_hwnd = NULL;
        return 0;
    }
    swap_resize();
    if (s_set.fullscreen) win_set_fullscreen(1);
    fprintf(stderr, "[GPU11] port window up: %dx scale, %s, vsync %s, cap %d (settings: %s)\n",
            s_set.res_scale, s_set.fullscreen ? "fullscreen" : "windowed",
            s_set.vsync ? "on" : "off", s_set.fps_cap, s_ini);
    fflush(stderr);
    return 1;
}

/* -- the menu from a controller ----------------------------------------
 *
 * Both sticks clicked together opens and closes it; then the D-pad or left
 * stick moves, A chooses, B goes back, the shoulder buttons page and X clears
 * a binding. While it is open the game gets nothing from the pad, and after it
 * closes nothing until the pad is let go. */
#define PAD_OPEN   (XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB)
#define PAD_STICK  16000

/* The pad's buttons, with the left stick as the D-pad; -1 if there is none.
 * Asking about an absent controller is slow, so then ask once a second. */
static int menu_pad_buttons(ULONGLONG now)
{
    static ULONGLONG retry;
    XINPUT_STATE st;
    int b;
    if (now < retry) return -1;
    if (XInputGetState(0, &st) != ERROR_SUCCESS) { retry = now + 1000; return -1; }
    b = st.Gamepad.wButtons;
    if (st.Gamepad.sThumbLY >  PAD_STICK) b |= XINPUT_GAMEPAD_DPAD_UP;
    if (st.Gamepad.sThumbLY < -PAD_STICK) b |= XINPUT_GAMEPAD_DPAD_DOWN;
    if (st.Gamepad.sThumbLX < -PAD_STICK) b |= XINPUT_GAMEPAD_DPAD_LEFT;
    if (st.Gamepad.sThumbLX >  PAD_STICK) b |= XINPUT_GAMEPAD_DPAD_RIGHT;
    return b;
}

static void menu_pad_poll(void)
{
    static const struct { int button; WPARAM key; int repeats; } map[] = {
        { XINPUT_GAMEPAD_DPAD_UP,        VK_UP,     1 }, { XINPUT_GAMEPAD_DPAD_DOWN,  VK_DOWN,   1 },
        { XINPUT_GAMEPAD_DPAD_LEFT,      VK_LEFT,   1 }, { XINPUT_GAMEPAD_DPAD_RIGHT, VK_RIGHT,  1 },
        { XINPUT_GAMEPAD_LEFT_SHOULDER,  VK_PRIOR,  1 }, { XINPUT_GAMEPAD_RIGHT_SHOULDER, VK_NEXT, 1 },
        { XINPUT_GAMEPAD_A,              VK_RETURN, 0 }, { XINPUT_GAMEPAD_B,          VK_ESCAPE, 0 },
        { XINPUT_GAMEPAD_X,              VK_DELETE, 0 },
    };
    static int was, holding;
    static ULONGLONG repeat_at;
    ULONGLONG now = GetTickCount64();
    int b = menu_pad_buttons(now), pressed, i;
    int away = GetForegroundWindow() != s_hwnd;

    if (b < 0) b = 0;
    pressed = b & ~was;
    if (away) {
        pressed = 0;                                   /* another program's buttons */
    } else if ((b & PAD_OPEN) == PAD_OPEN && (was & PAD_OPEN) != PAD_OPEN) {
        if (s_pad_wait < 0 && s_bind_wait < 0) {
            s_menu_open = !s_menu_open;
            s_menu_dirty = 1;
            holding = 1;
            xbox_InputKeysClear();
        }
    } else if (s_menu_open && s_pad_wait < 0 && s_pad_phase != 2) {
        for (i = 0; i < (int)(sizeof map / sizeof *map); i++) {
            int fire = (pressed & map[i].button) != 0;
            if (fire) repeat_at = now + 400;
            else if (map[i].repeats && (b & map[i].button) && now >= repeat_at) {
                fire = 1;
                repeat_at = now + 110;
            }
            if (!fire) continue;
            holding = 1;                               /* it must not reach the game */
            if (s_bind_wait >= 0) {                    /* waiting for a keyboard key */
                if (map[i].key == VK_ESCAPE) { s_bind_wait = -1; s_menu_dirty = 1; }
            } else {
                menu_key(map[i].key);
            }
            break;
        }
        if (s_menu_open && (pressed & XINPUT_GAMEPAD_START)) {
            s_menu_open = 0;
            holding = 1;
        }
    }
    was = b;
    if (!b) holding = 0;
    /* In another window the pad is that program's, as the keyboard already is. */
    xbox_InputPadCapture(away || s_menu_open || holding || s_pad_wait >= 0 || s_pad_phase == 2);
}

static void win_pump(void)
{
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    pad_page_poll();
    menu_pad_poll();
    if (s_menu_open && s_page == PAGE_LEVELS) {     /* its status line follows the game */
        static int was = -1;
        int st = vexx_level_state();
        if (st != was) { was = st; s_menu_dirty = 1; }
    }
}

/* Keep the window responsive between flips (a long load draws without
 * flipping). Only at the top of a callback, where no target is bound. */
static void win_pump_maybe(void)
{
    static ULONGLONG last;
    ULONGLONG now;
    if (!s_hwnd) return;
    now = GetTickCount64();
    if (now - last >= 8) { last = now; win_pump(); }
}

/* -- overlay: drawn with GDI into a DIB, uploaded, blended over the frame -- */

#define OV_W 640
#define OV_H 614       /* 18 rows of 28 from y = 50, two footer lines */
static HFONT s_ov_font;

typedef struct {
    int                       w, h;
    HDC                       dc;
    uint32_t                 *px;
    ID3D11Texture2D          *tex;
    ID3D11ShaderResourceView *srv;
} Panel;
static Panel s_ov = { OV_W, OV_H };           /* the menu */
static Panel s_tip = { 464, 40 };             /* one line at the bottom, on the first run */

static int panel_make(Panel *p)
{
    BITMAPINFO bi;
    HBITMAP bmp;
    D3D11_TEXTURE2D_DESC td;
    if (p->dc) return p->srv != NULL;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = p->w;
    bi.bmiHeader.biHeight = -p->h;                   /* top-down */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    p->dc = CreateCompatibleDC(NULL);
    bmp = CreateDIBSection(p->dc, &bi, DIB_RGB_COLORS, (void **)&p->px, NULL, 0);
    if (!p->dc || !bmp || !p->px) return 0;
    SelectObject(p->dc, bmp);
    if (!s_ov_font)
        s_ov_font = CreateFontA(20, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                FIXED_PITCH | FF_MODERN, "Consolas");
    SelectObject(p->dc, s_ov_font);
    SetBkMode(p->dc, TRANSPARENT);
    memset(&td, 0, sizeof td);
    td.Width = p->w; td.Height = p->h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    return SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &p->tex))
        && SUCCEEDED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)p->tex, NULL, &p->srv));
}

static void panel_clear(Panel *p)
{
    size_t k;
    for (k = 0; k < (size_t)p->w * p->h; k++) p->px[k] = 0x00141820u;
}

static void panel_upload(Panel *p)
{
    size_t k;
    GdiFlush();
    for (k = 0; k < (size_t)p->w * p->h; k++)        /* GDI leaves alpha 0: panel is ~90% opaque */
        p->px[k] = (p->px[k] & 0x00FFFFFFu) | 0xE6000000u;
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)p->tex, 0, NULL, p->px, p->w * 4, 0);
}

/* On the first run, for its first half minute: how to open the menu. */
#define TIP_MS 30000
static int tip_ready(void)
{
    static const char text[] = "F10, or both sticks clicked: settings, controls";
    static ULONGLONG until;
    static int drawn;
    if (!s_first_run) return 0;
    if (!until) until = GetTickCount64() + TIP_MS;
    if (s_menu_open || GetTickCount64() >= until) { s_first_run = 0; return 0; }
    if (!drawn) {
        drawn = 1;
        if (!panel_make(&s_tip)) { s_first_run = 0; return 0; }
        panel_clear(&s_tip);
        SetTextColor(s_tip.dc, RGB(255, 210, 60));
        TextOutA(s_tip.dc, 20, 10, text, (int)sizeof text - 1);
        panel_upload(&s_tip);
    }
    return 1;
}

static int overlay_render(void)
{
    char line[96];
    int i;
    size_t k;

    if (!panel_make(&s_ov)) return 0;
    panel_clear(&s_ov);
    for (k = 0; k < (size_t)OV_W * 2; k++)           /* accent line under the title */
        s_ov.px[(size_t)OV_W * 38 + k] = 0x00C08030u;

    SetTextColor(s_ov.dc, RGB(255, 255, 255));
    if (s_page != PAGE_SETTINGS) {
        const char *title = s_page == PAGE_KEYS ? "Vexx  -  Keyboard controls"
                          : s_page == PAGE_PAD ? "Vexx  -  Controller controls" : "Vexx  -  Level select";
        int rows = page_rows();
        TextOutA(s_ov.dc, 18, 10, title, (int)strlen(title));
        for (i = 0; i < C_ROWS && s_ctl_top + i < rows; i++) {
            int item = s_ctl_top + i, sel = item == s_ctl_sel;
            int wait = s_page == PAGE_KEYS ? item == s_bind_wait : s_page == PAGE_PAD && item == s_pad_wait;
            if (s_page == PAGE_KEYS) ctl_line(item, line + 2, sizeof line - 2);
            else if (s_page == PAGE_PAD) pad_line(item, line + 2, sizeof line - 2);
            else level_line(item, line + 2, sizeof line - 2);
            line[0] = sel ? '>' : ' ';
            line[1] = ' ';
            SetTextColor(s_ov.dc, wait ? RGB(120, 220, 255)
                                  : sel ? RGB(255, 210, 60) : RGB(220, 220, 220));
            TextOutA(s_ov.dc, 18, 50 + i * 28, line, (int)strlen(line));
        }
        SetTextColor(s_ov.dc, RGB(150, 160, 170));
        if (s_page == PAGE_LEVELS) {
            int st = vexx_level_state();
            snprintf(line, sizeof line, st == 1 ? "Load a saved game or start a new one first"
                                      : st == 2 ? "Leave the pause menu first"
                                      : st == 3 ? "Changing level..." : "Enter: go to this level");
            if (st == 1 || st == 2) SetTextColor(s_ov.dc, RGB(235, 150, 150));
        } else if (s_page == PAGE_PAD)
            snprintf(line, sizeof line, s_pad_wait >= 0 ? "Press a button on the controller   Esc: cancel"
                                                        : "Enter: press a button   Left/Right: pick   Del: default");
        else if (s_bind_wait >= 0)
            snprintf(line, sizeof line, "Press a key or mouse button   Esc: cancel");
        else
            snprintf(line, sizeof line, "Enter: set key   Right: add a key   Del: clear");
        TextOutA(s_ov.dc, 18, OV_H - 48, line, (int)strlen(line));
        SetTextColor(s_ov.dc, RGB(150, 160, 170));
        snprintf(line, sizeof line, s_page == PAGE_LEVELS ? "Esc: back   PgUp/PgDn: scroll"
                                                          : "Esc: back   Changes apply now, saved to the ini");
        TextOutA(s_ov.dc, 18, OV_H - 26, line, (int)strlen(line));
    } else {
        TextOutA(s_ov.dc, 18, 10, "Vexx  -  Settings", 17);
        for (i = 0; i < M_COUNT; i++) {
            int sel = i == s_menu_sel;
            menu_line(i, line + 2, sizeof line - 2);
            line[0] = sel ? '>' : ' ';
            line[1] = ' ';
            SetTextColor(s_ov.dc, sel ? RGB(255, 210, 60)
                                  : i == M_QUIT ? RGB(235, 150, 150) : RGB(220, 220, 220));
            TextOutA(s_ov.dc, 18, 50 + i * 28, line, (int)strlen(line));
        }
        SetTextColor(s_ov.dc, RGB(150, 160, 170));
        snprintf(line, sizeof line, "Up/Down select   Left/Right change   F10/Esc close");
        TextOutA(s_ov.dc, 18, OV_H - 48, line, (int)strlen(line));
        snprintf(line, sizeof line, "Saved to vexx_settings.ini   F11: fullscreen   Pad: L3+R3");
        TextOutA(s_ov.dc, 18, OV_H - 26, line, (int)strlen(line));
    }
    panel_upload(&s_ov);
    s_menu_dirty = 0;
    return 1;
}

/* The frame to show: the largest target drawn this frame (the back buffer;
 * shadow maps and other offscreen passes are smaller), else the newest. */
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

/* Refresh rate of the monitor the window is on, re-read every second so a
 * window dragged to another monitor is followed. 0 when unknown. */
static int display_hz(void)
{
    static int hz;
    static ULONGLONG checked;
    ULONGLONG now = GetTickCount64();
    if (!checked || now - checked >= 1000) {
        MONITORINFOEXA mi;
        DEVMODEA dm;
        checked = now;
        memset(&mi, 0, sizeof mi);
        mi.cbSize = sizeof mi;
        memset(&dm, 0, sizeof dm);
        dm.dmSize = sizeof dm;
        if (s_hwnd && GetMonitorInfoA(MonitorFromWindow(s_hwnd, MONITOR_DEFAULTTONEAREST),
                                      (MONITORINFO *)&mi)
            && EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)
            && dm.dmDisplayFrequency > 1)
            hz = (int)dm.dmDisplayFrequency;
        else
            hz = 0;
    }
    return hz;
}

/* Presents that wait for a display that is not refreshing.
 *
 * With the monitor asleep or the PC locked, Present(1) blocks for about 250 ms,
 * and the game crawled at 4 frames a second with its sound starved. After
 * three such waits in a row the timer paces the frames instead, and VSync is
 * tried again now and then: one long wait says the display is still off.
 * The first few presents of a try only fill the empty queue and return at once,
 * so it takes several quick ones to say that it is back. */
#define BLIND_WAIT_MS  100.0
#define BLIND_RETRY_MS 20000        /* a try costs about half a second */
static int s_blind;                    /* pacing without the display */

/* Refreshes each frame stays up, when that alone gives the wanted rate: 1 with
 * no cap or one at the display's rate, 2 for 30 on 60 Hz, 60 on 120 Hz or 72 on
 * 144 Hz, up to the 4 that Present takes. 0: the rate does not divide (60 on
 * 144 Hz), so the timer paces and frames stay up for unequal times. A display
 * said to be 143 or 59 Hz is a rounded-down 143.9 or 59.9. */
static int vsync_interval(void)
{
    int hz, k, off;
    if (!s_set.vsync || s_blind) return 0;
    if (s_set.fps_cap <= 0) return 1;
    hz = display_hz();
    if (!hz) return 0;
    if (s_set.fps_cap >= hz - 1) return 1;
    k = (hz + s_set.fps_cap / 2) / s_set.fps_cap;
    off = hz - k * s_set.fps_cap;
    return k <= 4 && off >= -k && off <= 1 ? k : 0;
}

static void present_chain(void)
{
    static ULONGLONG retry;
    static int slow, quick;
    LARGE_INTEGER a, b;
    int wait = s_set.vsync && (!s_blind || GetTickCount64() >= retry);
    int every = vsync_interval();

    QueryPerformanceCounter(&a);
    IDXGISwapChain_Present(s_chain, wait ? (every ? every : 1) : 0, 0);
    if (!s_set.vsync) { s_blind = slow = 0; return; }
    if (!wait) return;
    QueryPerformanceCounter(&b);
    if ((double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)s_qpf.QuadPart < BLIND_WAIT_MS) {
        if (s_blind && ++quick < 8) return;
        if (s_blind) fprintf(stderr, "[GPU11] the display is back: VSync again\n");
        s_blind = slow = quick = 0;
        return;
    }
    if (!s_blind && ++slow < 3) return;
    if (!s_blind) fprintf(stderr, "[GPU11] the display is not refreshing (asleep or locked): timer pacing\n");
    s_blind = 1;
    quick = 0;
    retry = GetTickCount64() + BLIND_RETRY_MS;
}

/* VEXX_PACE_LOG=1: once a second, where the time between frames went. */
static void pace_log(double present_ms, double cap_ms)
{
    static int on = -1, n, longs;
    static double from, sum_p, max_p, sum_c, last, max_f;
    double t;
    if (on < 0) { const char *e = getenv("VEXX_PACE_LOG"); on = e && *e && *e != '0'; }
    if (!on) return;
    t = now_ms();
    if (!from) from = last = t;
    if (t - last > max_f) max_f = t - last;
    last = t;
    n++; sum_p += present_ms; sum_c += cap_ms;
    if (present_ms > max_p) max_p = present_ms;
    if (present_ms > 25.0) longs++;
    if (t - from < 1000.0) return;
    fprintf(stderr, "[PACE] %.1f fps, longest frame %.0f ms | present %.1f ms a frame, longest %.0f, %d over 25 | "
                    "cap %.1f ms a frame | %d Hz, interval %d, blind %d, front %d, iconic %d\n",
            n * 1000.0 / (t - from), max_f, sum_p / n, max_p, longs, sum_c / n, display_hz(), vsync_interval(),
            s_blind, GetForegroundWindow() == s_hwnd, IsIconic(s_hwnd));
    from = t; n = longs = 0; sum_p = max_p = sum_c = max_f = 0;
}

/* Windows does not count a gamepad as someone being there, so the screen went
 * to sleep in the middle of play. Says so while ours is the active window. */
static void keep_display_awake(void)
{
    static ULONGLONG next;
    ULONGLONG now = GetTickCount64();
    if (now < next) return;
    next = now + 20000;
    if (s_hwnd && GetForegroundWindow() == s_hwnd)
        SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
}

static void frame_cap(void)
{
    static HANDLE timer;                /* high resolution: Windows 10 1803 and later */
    static int tried;
    LARGE_INTEGER now;
    LONGLONG period;
    int cap = s_set.fps_cap;
    if (s_blind && (cap <= 0 || cap > 60)) cap = 60;
    if (cap <= 0) return;
    /* With VSync on, Present already waits for the display. A software cap
     * at or above the refresh rate (the default: 60 on a 60 Hz screen) then
     * runs a second clock against it: the two drift, and every so often
     * the sleep pushes a frame past a vblank and it is shown twice, which
     * is visible as a regular stutter. Let VSync alone pace those frames,
     * and those of a cap that divides the refresh rate; any other cap (60 on
     * 144 Hz) is the timer's. */
    if (vsync_interval()) { s_next_frame.QuadPart = 0; return; }
    if (!tried) {
        tried = 1;
        timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002, TIMER_ALL_ACCESS);
    }
    period = s_qpf.QuadPart / cap;
    QueryPerformanceCounter(&now);
    if (!s_next_frame.QuadPart || now.QuadPart - s_next_frame.QuadPart > period * 4) {
        s_next_frame.QuadPart = now.QuadPart;       /* far too late already: start again, */
        return;                                     /* and do not wait on top of it */
    }
    s_next_frame.QuadPart += period;
    for (;;) {
        LONGLONG left;
        double ms;
        QueryPerformanceCounter(&now);
        left = s_next_frame.QuadPart - now.QuadPart;
        if (left <= 0) break;
        ms = (double)left * 1000.0 / (double)s_qpf.QuadPart;
        if (timer && ms > 0.8) {
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)((ms - 0.6) * 10000.0);
            SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
            WaitForSingleObject(timer, 100);
        } else if (!timer && ms > 2.0) {
            Sleep((DWORD)(ms - 1.5));
        } else {
            SwitchToThread();
        }
    }
}

static void present(void)
{
    static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    float x = 0, y = 0, w, h;
    Target *t;

    if (s_resize_pending) swap_resize();
    if (!s_bb_rtv) return;
    w = (float)s_bbw; h = (float)s_bbh;
    if (s_set.aspect != ASPECT_STRETCH) {        /* letterbox / pillarbox to 4:3 or 16:9 */
        float aw = s_set.aspect == ASPECT_16_9 ? 16.0f : 4.0f, ah = s_set.aspect == ASPECT_16_9 ? 9.0f : 3.0f;
        if (w * ah > h * aw) { float nw = h * aw / ah; x = (w - nw) * 0.5f; w = nw; }
        else { float nh = w * ah / aw; y = (h - nh) * 0.5f; h = nh; }
    }
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_bb_rtv, black);
    t = front_target();
    if (t)
        blit(target_read(t), s_bb_rtv, x, y, w, h, s_set.filter == FILT_POINT, NULL);
    if (tip_ready()) {
        float ui = s_bbh >= 1400 ? 2.0f : s_bbh >= 1000 ? 1.5f : 1.0f;
        if (s_tip.w * ui > (float)s_bbw - 32) ui = ((float)s_bbw - 32) / s_tip.w;
        blit(s_tip.srv, s_bb_rtv, ((float)s_bbw - s_tip.w * ui) * 0.5f, (float)s_bbh - s_tip.h * ui - 16.0f,
             s_tip.w * ui, s_tip.h * ui, 0, s_blend_alpha);
    }
    if (s_menu_open && (!s_menu_dirty || overlay_render()) && s_ov.srv) {
        float ui = s_bbh >= 1400 ? 2.0f : s_bbh >= 1000 ? 1.5f : 1.0f;
        float ow = OV_W * ui, oh = OV_H * ui;
        if (ow > (float)s_bbw - 32) { ui *= ((float)s_bbw - 32) / ow; ow = OV_W * ui; oh = OV_H * ui; }
        if (oh > (float)s_bbh - 32) { ui *= ((float)s_bbh - 32) / oh; ow = OV_W * ui; oh = OV_H * ui; }
        blit(s_ov.srv, s_bb_rtv, x + 16.0f, y + 16.0f, ow, oh, 0, s_blend_alpha);
    }
    {
        double a = now_ms(), b;
        present_chain();
        b = now_ms();
        frame_cap();
        pace_log(b - a, now_ms() - b);
    }
    keep_display_awake();
}

/* ---- another window in front ---- */

extern void mcpx_apu_hold(int on);            /* xboxrecomp src/apu */

static int bg_away(void)
{
    static ULONGLONG since;
    if (GetForegroundWindow() == s_hwnd || s_quitting) { since = 0; return 0; }
    if (!since) since = GetTickCount64();
    return GetTickCount64() - since >= 200;   /* not for the moment between two windows */
}

/* At each flip. Pausing holds the frame here, which holds the game; its clocks
 * and the sound stand still, so it goes on as if nothing had happened. */
static void background(void)
{
    static int quiet;
    XBOX_VIBRATION still;
    int away = bg_away(), want = away && s_background != BG_PLAY;

    if (s_quitting) return;             /* silent already, and stays so */
    if (want != quiet) {
        quiet = want;
        xa2_set_volume(want ? 0.0f : s_volume / 100.0f);
    }
    if (!away || s_background != BG_PAUSE) return;
    xbox_HostPauseSet(1);
    mcpx_apu_hold(1);
    memset(&still, 0, sizeof still);
    xbox_InputSetState(0, &still);
    xbox_InputPadRumbleEnable(0);
    fprintf(stderr, "[GPU11] another window is in front: paused\n");
    while (bg_away()) {
        MsgWaitForMultipleObjects(0, NULL, FALSE, 50, QS_ALLINPUT);
        win_pump();
        if (s_resize_pending) present();
    }
    xbox_InputPadRumbleEnable(s_rumble);
    mcpx_apu_hold(0);
    xbox_HostPauseSet(0);
    if (!s_quitting) xa2_set_volume(s_volume / 100.0f);
    quiet = 0;
    s_next_frame.QuadPart = 0;
    fprintf(stderr, "[GPU11] going on\n");
}

/* ---- the three callbacks ---------------------------------------------- */

static void be_clear(const Nv2aSurface *s, const Nv2aRenderState *r,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    ID3D11DepthStencilView *dsv = NULL;
    Target *t;

    if (!device_init()) return;
    win_pump_maybe();
    t = bind_target(s, r, &dsv);
    if (!t) return;
    if (flags & 0xF0) {
        float c[4];
        c[0] = ((argb >> 16) & 0xFF) / 255.0f;
        c[1] = ((argb >> 8) & 0xFF) / 255.0f;
        c[2] = (argb & 0xFF) / 255.0f;
        c[3] = ((argb >> 24) & 0xFF) / 255.0f;
        ID3D11DeviceContext_ClearRenderTargetView(s_ctx, target_rtv(t), c);
        t->dirty = 1;
        t->drawn_frame = s_frame;
    }
    if ((flags & 0x3) && dsv) {
        UINT cf = 0;
        if (flags & 0x1) cf |= D3D11_CLEAR_DEPTH;
        if (flags & 0x2) cf |= D3D11_CLEAR_STENCIL;
        ID3D11DeviceContext_ClearDepthStencilView(s_ctx, dsv, cf,
                                                  /* Z16 keeps its value in the low bits */
                                                  (float)(r && r->zeta_bits == 16 ? zstencil & 0xFFFF
                                                                                  : zstencil >> 8) / Z24_MAX,
                                                  (UINT8)(zstencil & 0xFF));
    }
    s_st.clears++;
}

static GpuVertex *s_cpu_verts;
static UINT       s_cpu_cap;
static UINT       s_vb_pos;          /* next free vertex in s_vb (ring) */

/* The z offset of one triangle (Nv2aRenderState.offset_*), in window z. */
static float depth_offset(const Nv2aRenderState *r, const Nv2aVertex *v)
{
    float ax, ay, az, bx, by, bz, area, slope = 0.0f, o;

    if (!r->offset_enable) return 0.0f;
    ax = v[1].x - v[0].x; ay = v[1].y - v[0].y; az = v[1].z - v[0].z;
    bx = v[2].x - v[0].x; by = v[2].y - v[0].y; bz = v[2].z - v[0].z;
    area = ax * by - bx * ay;
    if (fabsf(area) > 1e-6f) {
        float dzdx = fabsf((az * by - bz * ay) / area);
        float dzdy = fabsf((ax * bz - bx * az) / area);
        slope = dzdx > dzdy ? dzdx : dzdy;
    }
    o = r->offset_factor * slope + r->offset_units;
    return isfinite(o) ? o : 0.0f;
}

/* NV2A enums: GL_FRONT 0x404, GL_BACK 0x405, GL_FRONT_AND_BACK 0x408;
 * GL_CW 0x900, GL_CCW 0x901. Positions are y-down window pixels, so a
 * triangle that is CCW with y up has negative signed area here. */
static int culled3(const Nv2aRenderState *r, const Nv2aVertex *a, const Nv2aVertex *b,
                   const Nv2aVertex *c)
{
    float area;
    int ccw, front;
    if (!s_cull || !r->cull_enable) return 0;
    if (r->cull_face == 0x408) return 1;
    area = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
    ccw = area < 0.0f;
    front = (r->front_face == 0x900) ? !ccw : ccw;
    return r->cull_face == 0x404 ? front : !front;
}

static int culled(const Nv2aRenderState *r, const Nv2aVertex *v)
{
    return culled3(r, &v[0], &v[1], &v[2]);
}

/* An indexed batch as the plain triangle list the rest expects. */
static int batch_expand(const Nv2aBatch *b, Nv2aBatch *out)
{
    static Nv2aVertex *s_ex;
    static UINT cap;
    UINT i;
    if (b->count > cap) {
        free(s_ex);
        cap = b->count + 4096;
        s_ex = (Nv2aVertex *)malloc(sizeof *s_ex * cap);
        if (!s_ex) { cap = 0; return 0; }
    }
    for (i = 0; i < b->count; i++) s_ex[i] = b->vertices[b->indices[i]];
    *out = *b;
    out->vertices = s_ex;
    out->vertex_count = b->count;
    out->indices = NULL;
    return 1;
}

/* Shadow map sampler: a bilinear compare of r / q with the four depths. */
static ID3D11SamplerState *shadow_sampler(const Nv2aTexture *t, uint32_t func)
{
    static const D3D11_COMPARISON_FUNC k_cmp[8] = {     /* ref OP depth, both APIs */
        D3D11_COMPARISON_NEVER, D3D11_COMPARISON_GREATER, D3D11_COMPARISON_EQUAL,
        D3D11_COMPARISON_GREATER_EQUAL, D3D11_COMPARISON_LESS, D3D11_COMPARISON_NOT_EQUAL,
        D3D11_COMPARISON_LESS_EQUAL, D3D11_COMPARISON_ALWAYS };
    static struct { uint32_t func, au, av, border; ID3D11SamplerState *obj; } s_ss[16];
    static int n;
    D3D11_SAMPLER_DESC sd;
    uint32_t border = t->color == 0x2C || t->color == 0x30 ? t->border & 0xFFFF : t->border >> 8;
    uint32_t au = t->addr_u, av = t->addr_v;
    int i;

    if (!t->border_color) {             /* BORDER without a colour clamps */
        if (au == 4) au = 3;
        if (av == 4) av = 3;
        border = 0;
    }
    for (i = 0; i < n; i++)
        if (s_ss[i].func == func && s_ss[i].au == au && s_ss[i].av == av && s_ss[i].border == border)
            return s_ss[i].obj;
    if (n == 16) { ID3D11SamplerState_Release(s_ss[0].obj); s_ss[0] = s_ss[--n]; }
    memset(&sd, 0, sizeof sd);
    sd.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = addr_mode(au);
    sd.AddressV = addr_mode(av);
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = k_cmp[func & 7];
    sd.BorderColor[0] = (float)border / Z24_MAX;
    if (FAILED(ID3D11Device_CreateSamplerState(s_dev, &sd, &s_ss[n].obj))) return NULL;
    s_ss[n].func = func; s_ss[n].au = au; s_ss[n].av = av; s_ss[n].border = border;
    return s_ss[n++].obj;
}

/* ---- register combiners ------------------------------------------------
 *
 * Batches that carry combiner state (Nv2aBatch.rc) get a pixel shader written
 * out from the combiner words: a line-for-line translation of nv2a_rc_eval()
 * (xboxrecomp/src/kernel/nv2a_combiner.c, the reference) with everything the
 * words decide folded in. Constants, fog colour and texture scales stay in the
 * constant buffer, so one shader serves every draw with the same program.
 * VEXX_GPU_RC=0 goes back to "stage 0 texel * diffuse". */

typedef struct {
    float    pos[4];
    uint32_t d0, d1;
    float    fog;
    float    tc[4][4];
} RcVertex;

typedef struct {
    uint32_t alpha_test, alpha_func, pad0, pad1;
    float    alpha_ref, pad2[3];
    float    c0[8][4], c1[8][4];
    float    fc0[4], fc1[4], fogc[4];
    float    uvs[4][4];                 /* xy: coordinate -> normalised; zw: bump luminance */
    float    bmat[4][4];                /* bump-env matrix: 00, 01, 11, 10 */
} RcConsts;

#define RC_KEY_WORDS 40
#define RC_CACHE     1024               /* a tour of every level makes some 300 */
#define RC_HASH      4096               /* a power of two, well above RC_CACHE */

typedef struct {
    uint32_t           key[RC_KEY_WORDS];
    ID3D11PixelShader *ps;              /* NULL: failed to build, or not built yet */
    int                pending;         /* a worker is building it */
} RcShader;

typedef struct {
    ID3D11ShaderResourceView *srv;
    float sx, sy;
} StageTex;

static RcShader            s_rcs[RC_CACHE];
static int                 s_nrcs;
static uint16_t s_rc_slot[RC_HASH];      /* hash of a key -> index + 1; open addressing */
static ID3D11VertexShader *s_rc_vs;
static ID3D11InputLayout  *s_rc_layout;
static ID3D11Buffer       *s_rc_cb, *s_rc_vb;
static UINT                s_rc_vb_cap, s_rc_vb_pos;
static uint32_t           *s_rc_idx;    /* vertices of the triangles that are not culled */
static float              *s_rc_zo;     /* and their depth offsets, when there are any */
static UINT                s_rc_idx_cap;
static ID3D11Buffer       *s_rc_ib;
static UINT                s_rc_ib_cap, s_rc_ib_pos;
static int                 s_rc_state;  /* 0 untried, 1 ready, -1 off */

static const char k_rc_prelude[] =
"cbuffer C : register(b0) {\n"
"    uint alpha_test; uint alpha_func; uint pad0; uint pad1;\n"
"    float alpha_ref; float3 pad2;\n"
"    float4 c0[8]; float4 c1[8]; float4 fc0; float4 fc1; float4 fogcol; float4 uvs[4]; float4 bmat[4];\n"
"};\n"
"Texture2D tx0 : register(t0); Texture2D tx1 : register(t1);\n"
"Texture2D tx2 : register(t2); Texture2D tx3 : register(t3);\n"
"SamplerState sm0 : register(s0); SamplerState sm1 : register(s1);\n"
"SamplerState sm2 : register(s2); SamplerState sm3 : register(s3);\n"
"SamplerComparisonState sc0 : register(s4); SamplerComparisonState sc1 : register(s5);\n"
"SamplerComparisonState sc2 : register(s6); SamplerComparisonState sc3 : register(s7);\n"
"struct PSIn { float4 pos : SV_Position; float4 d0 : COLOR0; float4 d1 : COLOR1;\n"
"    float fog : TEXCOORD4; float4 tc0 : TEXCOORD0; float4 tc1 : TEXCOORD1;\n"
"    float4 tc2 : TEXCOORD2; float4 tc3 : TEXCOORD3; };\n"
/* input mappings (map_in) and output scale/bias (map_out) */
"float3 mi3(float3 x, int m) { float3 p = max(x, 0.0);\n"
"    if (m == 0) return p; if (m == 1) return 1.0 - saturate(x);\n"
"    if (m == 2) return 2.0 * p - 1.0; if (m == 3) return -2.0 * p + 1.0;\n"
"    if (m == 4) return p - 0.5; if (m == 5) return 0.5 - p;\n"
"    if (m == 6) return x; return -x; }\n"
"float mi1(float x, int m) { return mi3(x.xxx, m).x; }\n"
"float3 mo3(float3 x, int m) {\n"
"    if (m == 0x08) return x - 0.5; if (m == 0x10) return x * 2.0;\n"
"    if (m == 0x18) return (x - 0.5) * 2.0; if (m == 0x20) return x * 4.0;\n"
"    if (m == 0x30) return x * 0.5; return x; }\n"
"float mo1(float x, int m) { return mo3(x.xxx, m).x; }\n"
"PSIn vs_rc(PSIn i) { return i; }\n";

/* The same for any program, read from a second constant buffer instead of
 * folded in: what a new effect is drawn with while its own shader is built
 * (rc_shader). Slower on the graphics card, but it needs no compiler, and the
 * arithmetic is that of rc_source(): change the two together
 * (tests/rc_any_check.c compares them). */
typedef struct {
    uint32_t cw[8][4];                  /* colour ICW, alpha ICW, colour OCW, alpha OCW */
    uint32_t control, program, bound, clip;
    uint32_t bump, final0, final1, pad;
} RcAnyConsts;

static const char k_rc_any[] =
"cbuffer P : register(b1) {\n"
"    uint4 cw[8]; uint control; uint program; uint bound; uint clipm;\n"
"    uint bumpin; uint final0; uint final1; uint pad3; };\n"
"static float4 R[16];\n"
"static float2 du[4];\n"
"float3 irgb(uint b) { float4 r = R[b & 15]; return mi3((b & 16) ? r.aaa : r.rgb, (b >> 5) & 7); }\n"
"float  ia(uint b)   { float4 r = R[b & 15]; return mi1((b & 16) ? r.a : r.b, (b >> 5) & 7); }\n"
"#define STAGE(n, tx, sm, sc, tc) { \\\n"
"    uint mode = (program >> (n * 5)) & 31, from = (bumpin >> (n * 4)) & 15; \\\n"
"    bool has = ((bound >> n) & 1) != 0; float4 r = 0.0; float q = tc.w != 0.0 ? tc.w : 1.0; \\\n"
"    [branch] if (mode == 0) r = float4(0, 0, 0, 1); \\\n"
"    else if (mode <= 3) { \\\n"
"        [branch] if (!has) r = 1.0; \\\n"
"        else if ((bound >> (4 + n)) & 1) \\\n"
"            r = tx.SampleCmpLevelZero(sc, tc.xy / q * uvs[n].xy, saturate(tc.z / q / 16777215.0)); \\\n"
"        else r = tx.Sample(sm, (mode == 3 ? tc.xy : tc.xy / q) * uvs[n].xy); } \\\n"
"    else if (mode == 4) r = saturate(tc); \\\n"
"    else if (mode == 5) { \\\n"
"        bool4 ge = (uint4(clipm, clipm, clipm, clipm) >> uint4(n * 4, n * 4 + 1, n * 4 + 2, n * 4 + 3)) & 1; \\\n"
"        if (any(ge ? tc >= 0.0 : tc < 0.0)) discard; } \\\n"
"    else if (mode <= 7 && from < n) { \\\n"
"        float2 d = du[from], o = float2(bmat[n].x * d.x + bmat[n].w * d.y, bmat[n].y * d.x + bmat[n].z * d.y); \\\n"
"        [branch] if (has) r = tx.Sample(sm, (tc.xy + o) * uvs[n].xy); else r = 1.0; \\\n"
"        if (mode == 7) r.rgb *= saturate(R[8 + from].r * uvs[n].z + uvs[n].w); } \\\n"
"    if ((bound >> (8 + n)) & 1) { \\\n"
"        du[n] = (r.bg * 255.0 - 128.0) / 127.0; \\\n"
"        r.gb = frac(r.gb * (255.0 / 256.0) + 0.5) * (256.0 / 255.0); } \\\n"
"    R[8 + n] = r; }\n"
"float4 ps_any(PSIn i) : SV_Target {\n"
"    uint k, n = min(control & 255, 8), flags = control >> 8;\n"
"    for (k = 0; k < 16; k++) R[k] = 0.0;\n"
"    for (k = 0; k < 4; k++) du[k] = 0.0;\n"
"    R[3] = float4(fogcol.rgb, i.fog); R[4] = i.d0; R[5] = i.d1;\n"
"    STAGE(0, tx0, sm0, sc0, i.tc0)\n"
"    STAGE(1, tx1, sm1, sc1, i.tc1)\n"
"    STAGE(2, tx2, sm2, sc2, i.tc2)\n"
"    STAGE(3, tx3, sm3, sc3, i.tc3)\n"
"    R[12].a = (program & 31) ? R[8].a : 1.0;\n"
"    [loop] for (k = 0; k < n; k++) {\n"
"        uint icw = cw[k].x, aicw = cw[k].y, ocw = cw[k].z, aocw = cw[k].w, fl = ocw >> 12, afl = aocw >> 12, d;\n"
"        R[1] = c0[(flags & 0x010) ? k : 0]; R[2] = c1[(flags & 0x100) ? k : 0];\n"
"        bool mux = (flags & 1) ? R[12].a >= 0.5 : (((int)(R[12].a * 255.0)) & 1) != 0;\n"
"        float3 A = irgb(icw >> 24), B = irgb(icw >> 16), C = irgb(icw >> 8), D = irgb(icw);\n"
"        float aA = ia(aicw >> 24), aB = ia(aicw >> 16), aC = ia(aicw >> 8), aD = ia(aicw);\n"
"        float3 pab = (fl & 2) ? dot(A, B).xxx : A * B, pcd = (fl & 1) ? dot(C, D).xxx : C * D;\n"
"        float3 both = (fl & 4) ? (mux ? pcd : pab) : pab + pcd;\n"
"        float3 vab = clamp(mo3(pab, fl & 0x38), -1.0, 1.0), vcd = clamp(mo3(pcd, fl & 0x38), -1.0, 1.0);\n"
"        float3 vms = clamp(mo3(both, fl & 0x38), -1.0, 1.0);\n"
"        float sab = aA * aB, scd = aC * aD, ssum = (afl & 4) ? (mux ? scd : sab) : sab + scd;\n"
"        float wab = clamp(mo1(sab, afl & 0x38), -1.0, 1.0), wcd = clamp(mo1(scd, afl & 0x38), -1.0, 1.0);\n"
"        float wms = clamp(mo1(ssum, afl & 0x38), -1.0, 1.0);\n"
"        d = (ocw >> 4) & 15;  if (d) { R[d].rgb = vab; if (fl & 0x80) R[d].a = vab.b; }\n"
"        d = ocw & 15;         if (d) { R[d].rgb = vcd; if (fl & 0x40) R[d].a = vcd.b; }\n"
"        d = (ocw >> 8) & 15;  if (d) R[d].rgb = vms;\n"
"        d = (aocw >> 4) & 15; if (d) R[d].a = wab;\n"
"        d = aocw & 15;        if (d) R[d].a = wcd;\n"
"        d = (aocw >> 8) & 15; if (d) R[d].a = wms;\n"
"    }\n"
"    float4 o = R[12];\n"
"    if (final0 | final1) {\n"
"        R[1] = fc0; R[2] = fc1;\n"
"        float3 a = (final1 & 0x40) ? 1.0 - R[5].rgb : R[5].rgb, b = (final1 & 0x20) ? 1.0 - R[12].rgb : R[12].rgb;\n"
"        R[14] = float4((final1 & 0x80) ? saturate(a + b) : a + b, 0.0);\n"
"        R[15] = float4(irgb(final1 >> 24) * irgb(final1 >> 16), 0.0);\n"
"        float3 A = irgb(final0 >> 24), B = irgb(final0 >> 16), C = irgb(final0 >> 8), D = irgb(final0);\n"
"        o = float4(D + C * (1.0 - A) + B * A, ia(final1 >> 8));\n"
"    }\n"
"    o = saturate(o);\n"
"    if (alpha_test) {\n"
"        float a = o.a, r = alpha_ref; bool ok = true;\n"
"        if (alpha_func == 0x200) ok = false;\n"
"        else if (alpha_func == 0x201) ok = a < r;\n"
"        else if (alpha_func == 0x202) ok = abs(a - r) < (0.5 / 255.0);\n"
"        else if (alpha_func == 0x203) ok = a <= r;\n"
"        else if (alpha_func == 0x204) ok = a > r;\n"
"        else if (alpha_func == 0x205) ok = abs(a - r) >= (0.5 / 255.0);\n"
"        else if (alpha_func == 0x206) ok = a >= r;\n"
"        if (!ok) discard;\n"
"    }\n"
"    return o;\n"
"}\n";

static ID3D11PixelShader *s_rc_any;     /* NULL: build each shader when it is first drawn */
static ID3D11Buffer      *s_rc_any_cb;
static int                s_rc_any_always;  /* VEXX_GPU_ANY=2: never the shaders of their own */

static char   s_src[65536];
static size_t s_srclen;

static void em(const char *fmt, ...)
{
    va_list ap;
    int n;
    if (s_srclen >= sizeof s_src - 1) return;
    va_start(ap, fmt);
    n = vsnprintf(s_src + s_srclen, sizeof s_src - s_srclen, fmt, ap);
    va_end(ap);
    if (n > 0) s_srclen += (size_t)n;
    if (s_srclen > sizeof s_src - 1) s_srclen = sizeof s_src - 1;
}

/* One combiner input byte: register | alpha<<4 | mapping<<5. */
static void em_rgb(const char *name, uint32_t byte)
{
    em("float3 %s = mi3(R[%u].%s, %u);\n", name, byte & 0xF,
       (byte & 0x10) ? "aaa" : "rgb", (byte >> 5) & 7);
}

static void em_alpha(const char *name, uint32_t byte)   /* .a, else .b */
{
    em("float %s = mi1(R[%u].%s, %u);\n", name, byte & 0xF,
       (byte & 0x10) ? "a" : "b", (byte >> 5) & 7);
}

/* `bound`: bit st, the stage has a texture; bit 4 + st, it is a depth buffer
 * (shadow map); bit 8 + st, its blue and green are a bump map's signed (du, dv),
 * uploaded with the sign bit flipped so that filtering crosses zero smoothly. */
#define RC_SHADOW(st) (0x10u << (st))
#define RC_BUMP(st)   (0x100u << (st))

static void rc_source(const Nv2aCombiner *rc, uint32_t bound, uint32_t clip_mode,
                      const uint32_t *bump_input)
{
    uint32_t n = rc->control & 0xFF, flags = rc->control >> 8, s;
    int st, j;

    if (n > 8) n = 8;
    s_srclen = 0;
    em("%s", k_rc_prelude);
    em("float4 ps_rc(PSIn i) : SV_Target {\nfloat4 R[16];\n");
    for (j = 0; j < 16; j++) em("R[%d] = 0.0;\n", j);
    em("R[3] = float4(fogcol.rgb, i.fog); R[4] = i.d0; R[5] = i.d1;\n");
    em("float2 du[4]; du[0] = du[1] = du[2] = du[3] = 0.0;\n");

    for (st = 0; st < 4; st++) {
        uint32_t mode = (rc->stage_program >> (st * 5)) & 0x1F;
        if (mode == 0) {
            em("R[%d] = float4(0, 0, 0, 1);\n", 8 + st);
        } else if (mode >= 1 && mode <= 3) {       /* project 2D / 3D, cube */
            if (!(bound & (1u << st))) {
                em("R[%d] = 1.0;\n", 8 + st);
            } else if (bound & RC_SHADOW(st)) {    /* shadow map: compare r / q */
                em("{ float q = i.tc%d.w != 0.0 ? i.tc%d.w : 1.0;\n", st, st);
                em("R[%d] = tx%d.SampleCmpLevelZero(sc%d, i.tc%d.xy / q * uvs[%d].xy, "
                   "saturate(i.tc%d.z / q / 16777215.0)); }\n", 8 + st, st, st, st, st, st);
            } else if (mode == 3) {                /* cube maps: as 2D */
                em("R[%d] = tx%d.Sample(sm%d, i.tc%d.xy * uvs[%d].xy);\n", 8 + st, st, st, st, st);
            } else {
                em("{ float q = i.tc%d.w != 0.0 ? i.tc%d.w : 1.0;\n", st, st);
                em("R[%d] = tx%d.Sample(sm%d, i.tc%d.xy / q * uvs[%d].xy); }\n", 8 + st, st, st, st, st);
            }
        } else if (mode == 4) {                    /* passthrough */
            em("R[%d] = saturate(i.tc%d);\n", 8 + st, st);
        } else if (mode == 5) {                    /* clip plane */
            for (j = 0; j < 4; j++)
                em("if (i.tc%d[%d] %s 0.0) discard;\n", st, j,
                   ((clip_mode >> (st * 4 + j)) & 1) ? ">=" : "<");
            em("R[%d] = 0.0;\n", 8 + st);
        } else if ((mode == 6 || mode == 7) && st > 0 && bump_input[st] < (uint32_t)st) {
            uint32_t in = bump_input[st];          /* bump-env, 7 with luminance */
            if (bound & (1u << st))
                em("{ float2 o = float2(bmat[%d].x * du[%u].x + bmat[%d].w * du[%u].y,\n"
                   "                   bmat[%d].y * du[%u].x + bmat[%d].z * du[%u].y);\n"
                   "R[%d] = tx%d.Sample(sm%d, (i.tc%d.xy + o) * uvs[%d].xy); }\n",
                   st, in, st, in, st, in, st, in, 8 + st, st, st, st, st);
            else
                em("R[%d] = 1.0;\n", 8 + st);
            if (mode == 7)
                em("R[%d].rgb *= saturate(R[%u].r * uvs[%d].z + uvs[%d].w);\n", 8 + st, 8 + in, st, st);
        } else {                                   /* dot products: not modelled */
            em("R[%d] = 0.0;\n", 8 + st);
        }
        if (bound & RC_BUMP(st))                   /* undo the flipped sign bits */
            em("du[%d] = (R[%d].bg * 255.0 - 128.0) / 127.0;\n"
               "R[%d].gb = frac(R[%d].gb * (255.0 / 256.0) + 0.5) * (256.0 / 255.0);\n",
               st, 8 + st, 8 + st, 8 + st);
    }
    if (rc->stage_program & 0x1F) em("R[12].a = R[8].a;\n");
    else                          em("R[12].a = 1.0;\n");

    for (s = 0; s < n; s++) {
        uint32_t icw = rc->color_icw[s], ocw = rc->color_ocw[s];
        uint32_t aicw = rc->alpha_icw[s], aocw = rc->alpha_ocw[s];
        uint32_t fl = ocw >> 12, afl = aocw >> 12, d;

        em("{\n");
        em("R[1] = c0[%u]; R[2] = c1[%u];\n", (flags & 0x010) ? s : 0, (flags & 0x100) ? s : 0);
        if (flags & 1) em("bool mux = R[12].a >= 0.5;\n");
        else           em("bool mux = (((int)(R[12].a * 255.0)) & 1) != 0;\n");
        em_rgb("A", icw >> 24); em_rgb("B", icw >> 16); em_rgb("C", icw >> 8); em_rgb("D", icw);
        em_alpha("aA", aicw >> 24); em_alpha("aB", aicw >> 16);
        em_alpha("aC", aicw >> 8);  em_alpha("aD", aicw);
        em("float3 pab = %s;\n", (fl & 2) ? "dot(A, B).xxx" : "A * B");
        em("float3 pcd = %s;\n", (fl & 1) ? "dot(C, D).xxx" : "C * D");
        em("float3 both = %s;\n", (fl & 4) ? "mux ? pcd : pab" : "pab + pcd");
        em("float3 vab = clamp(mo3(pab, %u), -1.0, 1.0);\n", fl & 0x38);
        em("float3 vcd = clamp(mo3(pcd, %u), -1.0, 1.0);\n", fl & 0x38);
        em("float3 vms = clamp(mo3(both, %u), -1.0, 1.0);\n", fl & 0x38);
        em("float sab = aA * aB, scd = aC * aD;\n");
        em("float ssum = %s;\n", (afl & 4) ? "mux ? scd : sab" : "sab + scd");
        em("float wab = clamp(mo1(sab, %u), -1.0, 1.0);\n", afl & 0x38);
        em("float wcd = clamp(mo1(scd, %u), -1.0, 1.0);\n", afl & 0x38);
        em("float wms = clamp(mo1(ssum, %u), -1.0, 1.0);\n", afl & 0x38);
        if ((d = (ocw >> 4) & 0xF) != 0) {
            em("R[%u].rgb = vab;\n", d);
            if (fl & 0x80) em("R[%u].a = vab.b;\n", d);
        }
        if ((d = ocw & 0xF) != 0) {
            em("R[%u].rgb = vcd;\n", d);
            if (fl & 0x40) em("R[%u].a = vcd.b;\n", d);
        }
        if ((d = (ocw >> 8) & 0xF) != 0)  em("R[%u].rgb = vms;\n", d);
        if ((d = (aocw >> 4) & 0xF) != 0) em("R[%u].a = wab;\n", d);
        if ((d = aocw & 0xF) != 0)        em("R[%u].a = wcd;\n", d);
        if ((d = (aocw >> 8) & 0xF) != 0) em("R[%u].a = wms;\n", d);
        em("}\n");
    }

    em("float4 o;\n");
    if (rc->final0 || rc->final1) {
        uint32_t f0 = rc->final0, f1 = rc->final1, ff = f1 & 0xFF;
        em("R[1] = fc0; R[2] = fc1;\n");
        em("{ float3 a = %s; float3 b = %s;\n",
           (ff & 0x40) ? "1.0 - R[5].rgb" : "R[5].rgb",
           (ff & 0x20) ? "1.0 - R[12].rgb" : "R[12].rgb");
        em("R[14] = float4(%s, 0.0); }\n", (ff & 0x80) ? "saturate(a + b)" : "a + b");
        em_rgb("E", f1 >> 24); em_rgb("F", f1 >> 16);
        em("R[15] = float4(E * F, 0.0);\n");
        em_rgb("A", f0 >> 24); em_rgb("B", f0 >> 16); em_rgb("C", f0 >> 8); em_rgb("D", f0);
        em("o.rgb = D + C * (1.0 - A) + B * A;\n");
        em_alpha("G", f1 >> 8);
        em("o.a = G;\n");
    } else {
        em("o = R[12];\n");
    }
    em("o = saturate(o);\n"
       "if (alpha_test) {\n"
       "    float a = o.a, r = alpha_ref; bool ok = true;\n"
       "    if (alpha_func == 0x200) ok = false;\n"
       "    else if (alpha_func == 0x201) ok = a < r;\n"
       "    else if (alpha_func == 0x202) ok = abs(a - r) < (0.5 / 255.0);\n"
       "    else if (alpha_func == 0x203) ok = a <= r;\n"
       "    else if (alpha_func == 0x204) ok = a > r;\n"
       "    else if (alpha_func == 0x205) ok = abs(a - r) >= (0.5 / 255.0);\n"
       "    else if (alpha_func == 0x206) ok = a >= r;\n"
       "    if (!ok) discard;\n"
       "}\n"
       "return o;\n}\n");
}

/* ---- building shaders beside the drawing ----
 *
 * One effect takes the compiler 15 to 140 ms, and a new place shows dozens at
 * once: half a second and more without a picture. So worker threads build
 * them. The drawing thread hands over the text and collects what is done at
 * each flip; only it touches s_rcs. */
typedef struct RcJob {
    struct RcJob      *next;
    uint32_t           key[RC_KEY_WORDS];
    uint64_t           hash;
    ID3D11PixelShader *ps;
    double             ms;
    size_t             len;
    char               src[1];
} RcJob;

static SRWLOCK            s_job_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_job_wake = CONDITION_VARIABLE_INIT;
static RcJob             *s_job_first, **s_job_tail = &s_job_first, *s_job_done;
static int                s_job_workers;
static ID3D11PixelShader *volatile s_rc_any_new;    /* the any-program shader, from its worker */

static ID3D11PixelShader *rc_create(ID3DBlob *b)
{
    ID3D11PixelShader *ps = NULL;
    if (b) ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(b),
                                          ID3D10Blob_GetBufferSize(b), NULL, &ps);
    return ps;
}

/* The any-program shader itself takes over a second, once per PC (it is kept).
 * Until it is there each shader is built when first drawn. */
static void rc_any_build(void)
{
    double t0 = now_ms();
    size_t n = strlen(k_rc_prelude), m = strlen(k_rc_any);
    char *src = (char *)malloc(n + m);
    ID3DBlob *b;
    if (!src) return;
    memcpy(src, k_rc_prelude, n);
    memcpy(src + n, k_rc_any, m);
    b = compile_kept(src, n + m, "ps_any", s_ps_target);
    InterlockedExchangePointer((void *volatile *)&s_rc_any_new, rc_create(b));
    if (b) ID3D10Blob_Release(b);
    free(src);
    fprintf(stderr, "[GPU11] any-program shader %s in %.0f ms\n", s_rc_any_new ? "ready" : "NOT available",
            now_ms() - t0);
}

static DWORD WINAPI rc_worker(LPVOID first)
{
    if (first) rc_any_build();
    for (;;) {
        RcJob *j;
        ID3DBlob *b;
        double t0;
        AcquireSRWLockExclusive(&s_job_lock);
        while (!s_job_first) SleepConditionVariableSRW(&s_job_wake, &s_job_lock, INFINITE, 0);
        j = s_job_first;
        s_job_first = j->next;
        if (!s_job_first) s_job_tail = &s_job_first;
        ReleaseSRWLockExclusive(&s_job_lock);
        t0 = now_ms();
        b = compile_src(j->src, j->len, "ps_rc", s_ps_target);
        j->ps = rc_create(b);
        if (b) { shc_store(j->hash, b); ID3D10Blob_Release(b); }
        j->ms = now_ms() - t0;
        AcquireSRWLockExclusive(&s_job_lock);
        j->next = s_job_done;
        s_job_done = j;
        ReleaseSRWLockExclusive(&s_job_lock);
    }
}

static int rc_job_add(const uint32_t *key, uint64_t hash)
{
    RcJob *j = (RcJob *)malloc(sizeof *j + s_srclen);
    if (!j) return 0;
    memset(j, 0, sizeof *j);
    memcpy(j->key, key, sizeof j->key);
    j->hash = hash;
    j->len = s_srclen;
    memcpy(j->src, s_src, s_srclen);
    AcquireSRWLockExclusive(&s_job_lock);
    *s_job_tail = j;
    s_job_tail = &j->next;
    ReleaseSRWLockExclusive(&s_job_lock);
    WakeConditionVariable(&s_job_wake);
    return 1;
}

/* At a flip: the shaders finished since the last one. */
static void rc_jobs_collect(void)
{
    RcJob *j, *next;
    int i;
    if (!s_job_workers) return;
    if (!s_rc_any) s_rc_any = (ID3D11PixelShader *)InterlockedExchangePointer((void *volatile *)&s_rc_any_new, NULL);
    AcquireSRWLockExclusive(&s_job_lock);
    j = s_job_done;
    s_job_done = NULL;
    ReleaseSRWLockExclusive(&s_job_lock);
    for (; j; j = next) {
        next = j->next;
        for (i = 0; i < s_nrcs; i++)
            if (s_rcs[i].pending && !memcmp(s_rcs[i].key, j->key, sizeof j->key)) break;
        fprintf(stderr, "[GPU11] combiner program %d: %u stages, textures %05X, %.0f ms beside the drawing%s\n",
                i + 1, j->key[0] & 0xFF, j->key[1], j->ms, j->ps ? "" : " FAILED");
        if (i < s_nrcs) {
            s_rcs[i].ps = j->ps;
            s_rcs[i].pending = 0;
        } else if (j->ps) {
            ID3D11PixelShader_Release(j->ps);   /* the table was started over */
        }
        free(j);
    }
}

/* The any-program shader and the workers. VEXX_GPU_ANY=0 leaves both out,
 * 2 draws everything with it. */
static void rc_any_init(void)
{
    const char *e = getenv("VEXX_GPU_ANY");
    D3D11_BUFFER_DESC bd;
    SYSTEM_INFO si;
    int i, n;

    if (e && e[0] == '0') return;
    s_rc_any_always = e && e[0] == '2';
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = sizeof(RcAnyConsts);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_rc_any_cb))) return;
    GetSystemInfo(&si);
    n = si.dwNumberOfProcessors >= 8 ? 2 : 1;
    for (i = 0; i < n; i++) {
        HANDLE t = CreateThread(NULL, 0, rc_worker, (LPVOID)(uintptr_t)(i == 0), 0, NULL);
        if (!t) break;
        SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(t);
        s_job_workers++;
    }
}

static int rc_init(void)
{
    static const D3D11_INPUT_ELEMENT_DESC il[8] = {
        { "SV_Position", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR",       0, DXGI_FORMAT_B8G8R8A8_UNORM,     0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR",       1, DXGI_FORMAT_B8G8R8A8_UNORM,     0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD",    4, DXGI_FORMAT_R32_FLOAT,          0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD",    1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 44, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD",    2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 60, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD",    3, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 76, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    const char *e = getenv("VEXX_GPU_RC");
    D3D11_BUFFER_DESC bd;
    ID3DBlob *vsb;

    s_rc_state = -1;
    if (e && e[0] == '0') return 0;
    s_rc_stage3 = !((e = getenv("VEXX_GPU_RC_T3")) && e[0] == '0');
    vsb = compile_kept(k_rc_prelude, sizeof(k_rc_prelude) - 1, "vs_rc", s_vs_target);
    if (!vsb) return 0;
    ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(vsb),
                                    ID3D10Blob_GetBufferSize(vsb), NULL, &s_rc_vs);
    ID3D11Device_CreateInputLayout(s_dev, il, 8, ID3D10Blob_GetBufferPointer(vsb),
                                   ID3D10Blob_GetBufferSize(vsb), &s_rc_layout);
    ID3D10Blob_Release(vsb);
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = sizeof(RcConsts);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_rc_cb);
    if (!s_rc_vs || !s_rc_layout || !s_rc_cb) {
        fprintf(stderr, "[GPU11] combiner setup failed: stage 0 * diffuse only\n");
        return 0;
    }
    rc_any_init();
    s_rc_state = 1;
    return 1;
}

static void rc_any_setup(const Nv2aCombiner *rc, uint32_t n, uint32_t bound, uint32_t clip, uint32_t bump)
{
    RcAnyConsts c;
    uint32_t s;
    memset(&c, 0, sizeof c);
    for (s = 0; s < n; s++) {
        c.cw[s][0] = rc->color_icw[s]; c.cw[s][1] = rc->alpha_icw[s];
        c.cw[s][2] = rc->color_ocw[s]; c.cw[s][3] = rc->alpha_ocw[s];
    }
    c.control = rc->control; c.program = rc->stage_program;
    c.bound = bound; c.clip = clip; c.bump = bump;
    c.final0 = rc->final0; c.final1 = rc->final1;
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_rc_any_cb, 0, NULL, &c, 0, 0);
}

/* The shader for a batch; *any: it is the any-program one, set up for it. */
static ID3D11PixelShader *rc_shader(const Nv2aBatch *b, uint32_t bound, int *any)
{
    const Nv2aCombiner *rc = b->rc;
    uint32_t key[RC_KEY_WORDS], n = rc->control & 0xFF, s, clip = 0, mode, bump = 0;
    int k = 0, i, st;
    uint32_t h, h0;
    uint64_t kept;
    double t0;
    RcShader *e;
    ID3DBlob *psb;

    if (n > 8) n = 8;
    for (st = 0; st < 4; st++) {
        mode = (rc->stage_program >> (st * 5)) & 0x1F;
        if (mode == 5)
            clip = b->clip_plane_mode;
        if (mode == 6 || mode == 7)
            bump |= (b->bump_input[st] & 0xF) << (st * 4);
    }
    memset(key, 0, sizeof key);
    key[k++] = rc->control; key[k++] = rc->stage_program; key[k++] = bound;
    key[k++] = clip; key[k++] = bump; key[k++] = rc->final0; key[k++] = rc->final1;
    for (s = 0; s < n; s++) {
        key[k++] = rc->color_icw[s]; key[k++] = rc->alpha_icw[s];
        key[k++] = rc->color_ocw[s]; key[k++] = rc->alpha_ocw[s];
    }
    for (h = 2166136261u, i = 0; i < k; i++) h = (h ^ key[i]) * 16777619u;
    h ^= h >> 15;
    for (h0 = h;; h++) {
        i = s_rc_slot[h & (RC_HASH - 1)];
        if (!i) break;
        if (memcmp(s_rcs[i - 1].key, key, sizeof key)) continue;
        if (s_rcs[i - 1].ps && !s_rc_any_always) return s_rcs[i - 1].ps;
        if (!s_rcs[i - 1].pending && !(s_rcs[i - 1].ps && s_rc_any_always)) return NULL;
        rc_any_setup(rc, n, bound, clip, bump);
        *any = 1;
        return s_rc_any;
    }
    if (s_nrcs == RC_CACHE) {           /* full: start over, from the kept shaders */
        for (i = 0; i < s_nrcs; i++)
            if (s_rcs[i].ps) ID3D11PixelShader_Release(s_rcs[i].ps);
        memset(s_rc_slot, 0, sizeof s_rc_slot);
        s_nrcs = 0;
        h = h0;
    }
    e = &s_rcs[s_nrcs++];
    s_rc_slot[h & (RC_HASH - 1)] = (uint16_t)s_nrcs;
    memcpy(e->key, key, sizeof key);
    e->ps = NULL;
    e->pending = 0;
    rc_source(rc, bound, clip, b->bump_input);
    kept = shc_key(s_src, s_srclen, "ps_rc", s_ps_target);
    psb = shc_find(kept);
    if (!psb && s_rc_any && rc_job_add(key, kept)) {
        e->pending = 1;
        rc_any_setup(rc, n, bound, clip, bump);
        *any = 1;
        return s_rc_any;
    }
    t0 = now_ms();
    if (!psb) {
        psb = compile_src(s_src, s_srclen, "ps_rc", s_ps_target);
        if (psb) shc_store(kept, psb);
        fprintf(stderr, "[GPU11] combiner program %d: %u stages, textures %05X, %.0f ms%s\n",
                s_nrcs, n, rc->stage_program, now_ms() - t0, psb ? "" : " FAILED");
    }
    e->ps = rc_create(psb);
    if (psb) ID3D10Blob_Release(psb);
    return e->ps;
}

/* The view a stage samples and the factor that normalises its coordinates.
 * 0: nothing to sample (the combiners then see white). */
static int stage_texture(const Nv2aTexture *t, const Nv2aSurface *s, int bump, StageTex *o)
{
    Target *rt;
    float tw, th;

    tw = t->linear ? 1.0f : (float)t->width;    /* coordinate -> texels */
    th = t->linear ? 1.0f : (float)t->height;
    /* Depth formats (shadow maps): our depth buffer, compared in the shader.
     * Depth never goes back to guest memory, so when no buffer matches there
     * is nothing real to sample; white then reads as "lit". */
    if (t->color >= 0x2A && t->color <= 0x31) {
        Depth *d = depth_as_texture(t);
        if (!d) return 0;
        o->srv = d->srv;
        o->sx = tw / (float)d->gw;
        o->sy = th / (float)d->gh;
        return 2;
    }
    rt = target_as_texture(t);
    if (rt && rt->va == s->color_va)
        rt = NULL;                              /* the surface being drawn: copy */
    if (rt) {
        o->srv = target_read(rt);
        o->sx = tw / (float)rt->w;
        o->sy = th / (float)rt->h;
        s_st.rt_direct++;
        return 1;
    }
    o->srv = texture_for(t, bump);
    if (!o->srv) return 0;
    o->sx = tw / (float)t->width;
    o->sy = th / (float)t->height;
    return 1;
}

/* With stage 3 on (F9) some objects draw black. Say what each distinct
 * (texture, program) there is, once, up to 150: what the stage samples, the
 * first vertex's coordinates and colours, and what the texture holds. */
static void log_stage3(const Nv2aSurface *s, const Nv2aBatch *b)
{
    static uint64_t seen[150];
    static int n;
    const Nv2aTexture *t = b->stage_tex[3];
    const Nv2aCombiner *rc = b->rc;
    const Nv2aVertex *v = &b->vertices[0];
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint64_t key = ((uint64_t)t->offset << 32) ^ rc->stage_program ^ ((uint64_t)rc->color_icw[0] << 7)
                 ^ ((uint64_t)rc->control << 20);
    uint32_t first = 0, sum = 0;
    size_t bytes = (size_t)t->width * t->height * 4, k;
    Target *rt;
    int i;

    for (i = 0; i < n; i++)
        if (seen[i] == key) return;
    if (n == 150) return;
    seen[n++] = key;
    rt = target_as_texture(t);
    if (guest_range_ok(t->offset, 16))
        memcpy(&first, mem + (uintptr_t)t->offset, 4);
    if ((t->color == 0x06 || t->color == 0x07 || t->color == 0x12) && guest_range_ok(t->offset, bytes))
        for (k = 0; k < bytes; k += 4)
            sum += mem[(uintptr_t)t->offset + k + 1];          /* green */
    fprintf(stderr, "[S3] tex %08X %ux%u fmt %02X lin %u pitch %u addr %u/%u rt %d green %u first %08X"
                    " | prog %05X ctl %08X | tc3 %g %g %g %g | v0 %08X v1 %08X n %u surf %08X\n",
            t->offset, t->width, t->height, t->color, t->linear, t->pitch, t->addr_u, t->addr_v,
            rt != NULL, (t->color == 0x06 || t->color == 0x07 || t->color == 0x12) ? (unsigned)(sum / (bytes / 4 ? bytes / 4 : 1)) : 999u,
            first, rc->stage_program, rc->control, v->tc[3][0], v->tc[3][1], v->tc[3][2], v->tc[3][3],
            v->diffuse, v->specular, b->count, s->color_va);
}

/* Draw a batch through its combiners. 0: could not (draw it the old way). */
/* Map room for `n` more items of a dynamic buffer used as a ring: appended
 * without waiting, discarded when full (see be_draw). */
static int rc_buffer(ID3D11Buffer **buf, UINT *cap, UINT *pos, UINT n, UINT least, UINT size,
                     UINT bind, D3D11_MAPPED_SUBRESOURCE *m)
{
    if (n > *cap) {
        D3D11_BUFFER_DESC bd;
        if (*buf) ID3D11Buffer_Release(*buf);
        *buf = NULL;
        *pos = 0;
        *cap = n < least ? least : n + 16384;
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = *cap * size;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = bind;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, buf))) {
            *cap = 0;
            return 0;
        }
    }
    if (*pos + n > *cap) *pos = 0;
    return SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)*buf, 0,
                     *pos ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD, 0, m));
}

static int be_draw_rc(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *r = b->state;
    const Nv2aCombiner *rc = b->rc;
    ID3D11DepthStencilView *dsv = NULL;
    ID3D11ShaderResourceView *srvs[4] = { NULL, NULL, NULL, NULL };
    ID3D11PixelShader *ps;
    StageTex tex[4];
    RcConsts pc;
    Target *t;
    uint32_t bound = 0, bumps = 0;
    int got, any = 0;
    float inv_w, inv_h, bf[4], squeeze = flat_squeeze(s, b);
    UINT i, n = 0, nv, stride = sizeof(RcVertex), offset = 0;
    D3D11_MAPPED_SUBRESOURCE m;
    int st;

    if (s_rc_state == 0) rc_init();
    if (s_rc_state < 0) return 0;

    memset(tex, 0, sizeof tex);
    for (st = 1; st < 4; st++) {    /* the stages bump-env stages read */
        uint32_t mode7 = (rc->stage_program >> (st * 5)) & 0x1F;
        if ((mode7 == 6 || mode7 == 7) && b->bump_input[st] < (uint32_t)st)
            bumps |= 1u << b->bump_input[st];
    }
    for (st = 0; st < 4; st++)      /* before binding: may read a target back */
        if (b->stage_tex[st] && (st < 3 || s_rc_stage3)
            && (got = stage_texture(b->stage_tex[st], s, (int)((bumps >> st) & 1u), &tex[st])) != 0) {
            bound |= 1u << st;
            if (got == 2) bound |= RC_SHADOW(st);
            else if (bumps & (1u << st)) bound |= RC_BUMP(st);
        }
    if (s_rc_stage3 && (bound & 8u))
        log_stage3(s, b);
    ps = rc_shader(b, bound, &any);
    if (!ps) return 0;
    t = bind_target(s, r, &dsv);
    if (!t) return 1;

    if (b->count > s_rc_idx_cap) {
        free(s_rc_idx);
        free(s_rc_zo);
        s_rc_idx_cap = b->count + 4096;
        s_rc_idx = (uint32_t *)malloc(sizeof *s_rc_idx * s_rc_idx_cap);
        s_rc_zo = (float *)malloc(sizeof *s_rc_zo * s_rc_idx_cap);
        if (!s_rc_idx || !s_rc_zo) { s_rc_idx_cap = 0; return 1; }
    }
    if (b->indices) {
        const uint32_t *ix = b->indices;
        for (i = 0; i + 2 < b->count; i += 3) {
            if (culled3(r, &b->vertices[ix[i]], &b->vertices[ix[i + 1]], &b->vertices[ix[i + 2]]))
                continue;
            s_rc_idx[n] = ix[i]; s_rc_idx[n + 1] = ix[i + 1]; s_rc_idx[n + 2] = ix[i + 2];
            n += 3;
        }
        nv = b->vertex_count;
    } else {
        for (i = 0; i + 2 < b->count; i += 3) {
            if (culled(r, &b->vertices[i])) continue;
            s_rc_zo[n] = s_rc_zo[n + 1] = s_rc_zo[n + 2] = depth_offset(r, &b->vertices[i]);
            s_rc_idx[n] = i; s_rc_idx[n + 1] = i + 1; s_rc_idx[n + 2] = i + 2;
            n += 3;
        }
        nv = n;
    }
    if (!n) return 1;

    if (!rc_buffer(&s_rc_vb, &s_rc_vb_cap, &s_rc_vb_pos, nv, 131072, sizeof(RcVertex),
                   D3D11_BIND_VERTEX_BUFFER, &m)) return 1;
    {
        RcVertex *o = (RcVertex *)m.pData + s_rc_vb_pos;    /* written once, in order */
        inv_w = 2.0f / (float)t->w;
        inv_h = 2.0f / (float)t->h;
        for (i = 0; i < nv; i++, o++) {
            const Nv2aVertex *v = &b->vertices[b->indices ? i : s_rc_idx[i]];
            float w = (v->rhw > 1e-20f && isfinite(v->rhw)) ? 1.0f / v->rhw : 1.0f;
            float z = (v->z + (b->indices ? 0.0f : s_rc_zo[i])) / Z24_MAX;
            if (!isfinite(z) || z < 0.0f) z = 0.0f;
            if (z > 1.0f) z = 1.0f;
            o->pos[0] = (flat_x(v->x, (float)t->w, squeeze) * inv_w - 1.0f) * w;
            o->pos[1] = (1.0f - v->y * inv_h) * w;
            o->pos[2] = z * w;
            o->pos[3] = w;
            o->d0 = v->diffuse;
            o->d1 = v->specular;
            o->fog = v->fog;
            memcpy(o->tc, v->tc, sizeof o->tc);
        }
    }
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_rc_vb, 0);
    if (b->indices) {
        if (!rc_buffer(&s_rc_ib, &s_rc_ib_cap, &s_rc_ib_pos, n, 524288, sizeof(uint32_t),
                       D3D11_BIND_INDEX_BUFFER, &m)) return 1;
        memcpy((uint32_t *)m.pData + s_rc_ib_pos, s_rc_idx, sizeof(uint32_t) * n);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_rc_ib, 0);
    }

    memset(&pc, 0, sizeof pc);
    pc.alpha_test = !!r->alpha_test_enable;
    pc.alpha_func = r->alpha_func;
    pc.alpha_ref = (float)(r->alpha_ref & 0xFF) / 255.0f;
    for (i = 0; i < 8; i++) {
        nv2a_rc_unpack(rc->factor0[i], pc.c0[i]);
        nv2a_rc_unpack(rc->factor1[i], pc.c1[i]);
    }
    nv2a_rc_unpack(rc->final_c0, pc.fc0);
    nv2a_rc_unpack(rc->final_c1, pc.fc1);
    nv2a_rc_unpack(b->fog_color, pc.fogc);
    for (st = 0; st < 4; st++) {
        pc.uvs[st][0] = tex[st].sx;
        pc.uvs[st][1] = tex[st].sy;
        pc.uvs[st][2] = b->bump_lum[st][0];
        pc.uvs[st][3] = b->bump_lum[st][1];
        memcpy(pc.bmat[st], b->bump_mat[st], sizeof pc.bmat[st]);
    }
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_rc_cb, 0, NULL, &pc, 0, 0);

    ID3D11DeviceContext_IASetInputLayout(s_ctx, s_rc_layout);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetVertexBuffers(s_ctx, 0, 1, &s_rc_vb, &stride, &offset);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_rc_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_rc_cb);
    if (any) ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 1, 1, &s_rc_any_cb);
    draw_rasterizer(r, t, squeeze);
    for (st = 0; st < 4; st++) {
        ID3D11SamplerState *smp;
        if (!(bound & (1u << st))) continue;
        if (bound & RC_SHADOW(st)) {
            ID3D11SamplerState *cmp = shadow_sampler(b->stage_tex[st], b->shadow_func);
            ID3D11DeviceContext_PSSetShaderResources(s_ctx, st, 1, &tex[st].srv);
            ID3D11DeviceContext_PSSetSamplers(s_ctx, 4 + st, 1, &cmp);
            continue;
        }
        smp = sampler(b->stage_tex[st]->addr_u, b->stage_tex[st]->addr_v);
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, st, 1, &tex[st].srv);
        ID3D11DeviceContext_PSSetSamplers(s_ctx, st, 1, &smp);
    }
    bf[0] = ((r->blend_color >> 16) & 0xFF) / 255.0f;
    bf[1] = ((r->blend_color >> 8) & 0xFF) / 255.0f;
    bf[2] = (r->blend_color & 0xFF) / 255.0f;
    bf[3] = ((r->blend_color >> 24) & 0xFF) / 255.0f;
    ID3D11DeviceContext_OMSetBlendState(s_ctx, blend_state(r), bf, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, depth_state(r, dsv != NULL),
                                               r->stencil_ref & 0xFF);
    if (b->indices) {
        ID3D11DeviceContext_IASetIndexBuffer(s_ctx, s_rc_ib, DXGI_FORMAT_R32_UINT, 0);
        ID3D11DeviceContext_DrawIndexed(s_ctx, n, s_rc_ib_pos, (INT)s_rc_vb_pos);
        s_rc_ib_pos += n;
    } else {
        ID3D11DeviceContext_Draw(s_ctx, n, s_rc_vb_pos);
    }
    s_rc_vb_pos += nv;
    t->dirty = 1;
    t->drawn_frame = s_frame;
    s_st.draws++;
    s_st.tris += n / 3;
    /* unbind, so the textures can be render targets later */
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 4, srvs);
    return 1;
}

static void be_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *r = b->state;
    ID3D11DepthStencilView *dsv = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    Target *t;
    PsConsts pc;
    float inv_w, inv_h, inv_tw = 1.0f, inv_th = 1.0f;
    UINT i, n = 0, stride = sizeof(GpuVertex), offset = 0;
    float bf[4], squeeze;

    if (!b->count || !device_init()) return;
    win_pump_maybe();
    /* A depth offset is per triangle, so its vertices cannot be shared. */
    if (b->indices && (r->offset_enable || !b->rc || s_rc_off)) {
        Nv2aBatch x;
        if (batch_expand(b, &x)) be_draw(s, &x);
        return;
    }
    if (b->rc && !s_rc_off && be_draw_rc(s, b)) return;
    if (b->indices) {                         /* no shader for it: the plain path */
        Nv2aBatch x;
        if (!batch_expand(b, &x)) return;
        x.rc = NULL;
        be_draw(s, &x);
        return;
    }

    squeeze = flat_squeeze(s, b);
    /* Decode the texture before binding: it may read back a target. */
    if (b->texture) {
        Target *rt = target_as_texture(b->texture);
        if (rt && rt->va == s->color_va)
            rt = NULL;                        /* sampling the surface being drawn: copy instead */
        if (rt) {
            srv = target_read(rt);               /* texel UVs over the target's guest size */
            inv_tw = 1.0f / (float)rt->w;
            inv_th = 1.0f / (float)rt->h;
            s_st.rt_direct++;
        } else {
            srv = texture_for(b->texture, 0);
            if (srv) {
                inv_tw = 1.0f / (float)b->texture->width;
                inv_th = 1.0f / (float)b->texture->height;
            }
        }
    }

    t = bind_target(s, r, &dsv);
    if (!t) return;

    if (b->count > s_cpu_cap) {
        free(s_cpu_verts);
        s_cpu_cap = b->count + 1024;
        s_cpu_verts = (GpuVertex *)malloc(sizeof(GpuVertex) * s_cpu_cap);
        if (!s_cpu_verts) { s_cpu_cap = 0; return; }
    }
    inv_w = 2.0f / (float)t->w;
    inv_h = 2.0f / (float)t->h;
    for (i = 0; i + 2 < b->count; i += 3) {
        UINT k;
        float zo;
        if (culled(r, &b->vertices[i])) continue;
        zo = depth_offset(r, &b->vertices[i]);
        for (k = 0; k < 3; k++) {
            const Nv2aVertex *v = &b->vertices[i + k];
            GpuVertex *o = &s_cpu_verts[n++];
            float w = (v->rhw > 1e-20f && isfinite(v->rhw)) ? 1.0f / v->rhw : 1.0f;
            float z = (v->z + zo) / Z24_MAX;
            if (!isfinite(z) || z < 0.0f) z = 0.0f;
            if (z > 1.0f) z = 1.0f;
            o->pos[0] = (flat_x(v->x, (float)t->w, squeeze) * inv_w - 1.0f) * w;
            o->pos[1] = (1.0f - v->y * inv_h) * w;
            o->pos[2] = z * w;
            o->pos[3] = w;
            o->color = v->diffuse;
            o->uv[0] = v->u * inv_tw;
            o->uv[1] = v->v * inv_th;
        }
    }
    if (!n) return;

    if (n > s_vb_cap) {
        D3D11_BUFFER_DESC bd;
        if (s_vb) ID3D11Buffer_Release(s_vb);
        s_vb = NULL;
        s_vb_pos = 0;
        s_vb_cap = n < 262144 ? 262144 : n + 16384;
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = s_vb_cap * sizeof(GpuVertex);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_vb))) {
            s_vb_cap = 0;
            return;
        }
    }
    /* Append to the vertex buffer and only discard it when full. A
     * WRITE_DISCARD on every draw makes the driver hand out a fresh copy of
     * the whole buffer each time; with hundreds of small draws a frame that
     * is driver work and memory churn for nothing. NO_OVERWRITE promises
     * not to touch what earlier draws in flight still read. */
    {
        D3D11_MAPPED_SUBRESOURCE m;
        D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
        if (s_vb_pos + n > s_vb_cap) {
            s_vb_pos = 0;
            mode = D3D11_MAP_WRITE_DISCARD;
        }
        if (s_vb_pos == 0)
            mode = D3D11_MAP_WRITE_DISCARD;
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_vb, 0, mode, 0, &m)))
            return;
        memcpy((GpuVertex *)m.pData + s_vb_pos, s_cpu_verts, sizeof(GpuVertex) * n);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_vb, 0);
    }

    memset(&pc, 0, sizeof pc);
    pc.alpha_test = !!r->alpha_test_enable;
    pc.alpha_func = r->alpha_func;
    pc.alpha_ref = (float)(r->alpha_ref & 0xFF) / 255.0f;
    pc.textured = srv != NULL;
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_cb, 0, NULL, &pc, 0, 0);

    ID3D11DeviceContext_IASetInputLayout(s_ctx, s_layout);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetVertexBuffers(s_ctx, 0, 1, &s_vb, &stride, &offset);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_cb);
    draw_rasterizer(r, t, squeeze);
    if (srv) {
        ID3D11SamplerState *smp = sampler(b->texture->addr_u, b->texture->addr_v);
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &srv);
        ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 1, &smp);
    }
    bf[0] = ((r->blend_color >> 16) & 0xFF) / 255.0f;
    bf[1] = ((r->blend_color >> 8) & 0xFF) / 255.0f;
    bf[2] = (r->blend_color & 0xFF) / 255.0f;
    bf[3] = ((r->blend_color >> 24) & 0xFF) / 255.0f;
    ID3D11DeviceContext_OMSetBlendState(s_ctx, blend_state(r), bf, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, depth_state(r, dsv != NULL),
                                               r->stencil_ref & 0xFF);
    ID3D11DeviceContext_Draw(s_ctx, n, s_vb_pos);
    s_vb_pos += n;
    t->dirty = 1;
    t->drawn_frame = s_frame;
    s_st.draws++;
    s_st.tris += n / 3;

    if (srv) {   /* unbind, so the texture can be a render target later */
        ID3D11ShaderResourceView *none = NULL;
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &none);
    }
}

/* Flips so far, for main.c's stall reporter. */
volatile LONG vexx_flip_count;

static void be_flip(void)
{
    ULONGLONG now;
    int i;

    InterlockedIncrement(&vexx_flip_count);
    if (!s_ready) return;
    rc_jobs_collect();
    if (s_port_window && !s_hwnd && !win_create()) {
        /* No window of our own: say how to get the toolkit's back. */
        fprintf(stderr, "[GPU11] port window failed; run with VEXX_WINDOW=toolkit "
                        "and RECOMP_FB_WINDOW=1 for the toolkit window\n");
        s_port_window = 0;
    }
    if (s_port_window) {
        /* Present straight from the GPU. Guest memory is only written when
         * the title samples one of our targets (texture_for) or a target is
         * evicted, never per frame. */
        win_pump();
        present();
        background();
        if (s_pending_targets) { targets_flush(); s_pending_targets = 0; }
        if (s_pending_tex) { samplers_flush(); textures_flush(); s_pending_tex = 0; }
    } else {
        /* The toolkit window shows guest memory: put every frame there. */
        for (i = 0; i < MAX_TARGETS; i++)
            if (s_tg[i].tex && s_tg[i].dirty)
                readback(&s_tg[i]);
    }
    s_st.flips++;
    s_frame++;

    now = GetTickCount64();
    if (!s_st.last_report) s_st.last_report = now;
    if (now - s_st.last_report >= 10000) {
        double secs = (now - s_st.last_report) / 1000.0;
        fprintf(stderr, "[GPU11] %.1f flips/s | draws %llu tris %llu clears %llu | "
                        "tex decodes %llu (%.1f ms) uploads %llu | readbacks %llu (%.1f ms) | rt-direct %llu\n",
                s_st.flips / secs, (unsigned long long)s_st.draws,
                (unsigned long long)s_st.tris, (unsigned long long)s_st.clears,
                (unsigned long long)s_st.decodes, s_st.decode_ms,
                (unsigned long long)s_st.uploads,
                (unsigned long long)s_st.readbacks, s_st.readback_ms,
                (unsigned long long)s_st.rt_direct);
        memset(&s_st, 0, sizeof s_st);
        s_st.last_report = now;
    }
}

static const Nv2aBackend k_backend = { be_clear, be_draw, be_flip, 1 };

/* Called from main.c before the game starts. */
void vexx_gpu_backend_install(void)
{
    const char *e = getenv("VEXX_GPU");
    if (e && !strcmp(e, "cpu")) {
        fprintf(stderr, "[GPU11] VEXX_GPU=cpu: using the CPU rasteriser\n");
        return;
    }
    /* frame_cap sleeps in ~1 ms steps; without this Sleep rounds to the
     * 15.6 ms system tick and a 60 fps cap lands on 32 fps frames. The
     * toolkit raises it too when RECOMP_VBLANK=paced, but the cap should
     * not depend on that. */
    timeBeginPeriod(1);
    settings_load();
    if (s_first_run)
        settings_save();                 /* first run: write the defaults where people can find them */
    settings_apply_env();
    xa2_set_volume(s_volume / 100.0f);  /* kept until the audio device opens */
    e = getenv("VEXX_WINDOW");
    s_port_window = !(e && !strcmp(e, "toolkit"));
    nv2a_backend_register(&k_backend);
    fprintf(stderr, "[GPU11] Direct3D 11 back end registered (VEXX_GPU=cpu to disable); %s window\n",
            s_port_window ? "port" : "toolkit");
}

#else  /* !_WIN32 */
void vexx_gpu_backend_install(void) {}
#endif
