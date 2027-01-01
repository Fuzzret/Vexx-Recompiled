/*
 * The settings menu of the OpenGL ES back end (Linux, R36S): click both
 * sticks together, or press F10. The Windows menu is in nv2a_d3d11_backend.c.
 *
 * Part of nv2a_gles_backend.c, included once: it changes that file's settings
 * and draws with its blit program. Everything here runs on the thread that
 * polls the GPU, which is also the one that pumps SDL's events.
 *
 * While the menu is open the game keeps running but gets no input, and it
 * gets none back until every button is let go.
 */
#ifndef VEXX_NV2A_GLES_MENU_H
#define VEXX_NV2A_GLES_MENU_H

extern void xbox_InputPadCapture(int on);    /* xboxrecomp src/input */
extern void xa2_set_volume(float volume);    /* xboxrecomp src/apu */

#include "vexx_levels.h"


enum { M_RESUME, M_QUALITY, M_SCALE, M_ASPECT, M_FILTER, M_VSYNC, M_CAP,
       M_FULLSCREEN, M_VOLUME, M_BACKGROUND, M_LANGUAGE, M_SWAP_AB, M_SWAP_XY,
       M_SWAP_SH, M_UPLOAD, M_LEVELS, M_QUIT, M_COUNT };

#define MENU_W    248
#define MENU_ROW  10          /* all of it must fit 240 lines, doubled */
#define MENU_H    (34 + M_COUNT * MENU_ROW + 30)
#define LV_ROWS   M_COUNT     /* the level list fills the same space */

static struct {
    int      open, sel, dirty;
    int      release;            /* closed: waiting for the buttons to be let go */
    int      quit_armed;
    int      levels;             /* the level list is showing */
    int      level, top;         /* chosen row (s_lv_count: back), first shown */
    int      level_state;        /* vexx_level_state() as last drawn */
    int      new_targets;        /* the render scale changed */
    uint32_t held;               /* controller buttons down, by SDL number */
    int      stick_x, stick_y;   /* -1, 0, 1: the left stick as a d-pad */
    GLuint   tex;
    uint32_t px[MENU_W * MENU_H];
} s_menu;

/* 5x7 glyphs, a column per byte, bit 0 at the top; ' ' to '_'. */
static const uint8_t k_font[64][5] = {
    {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5F,0x00,0x00}, {0x00,0x07,0x00,0x07,0x00}, {0x14,0x7F,0x14,0x7F,0x14},
    {0x24,0x2A,0x7F,0x2A,0x12}, {0x23,0x13,0x08,0x64,0x62}, {0x36,0x49,0x55,0x22,0x50}, {0x00,0x05,0x03,0x00,0x00},
    {0x00,0x1C,0x22,0x41,0x00}, {0x00,0x41,0x22,0x1C,0x00}, {0x08,0x2A,0x1C,0x2A,0x08}, {0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00}, {0x08,0x08,0x08,0x08,0x08}, {0x00,0x60,0x60,0x00,0x00}, {0x20,0x10,0x08,0x04,0x02},
    {0x3E,0x51,0x49,0x45,0x3E}, {0x00,0x42,0x7F,0x40,0x00}, {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4B,0x31},
    {0x18,0x14,0x12,0x7F,0x10}, {0x27,0x45,0x45,0x45,0x39}, {0x3C,0x4A,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1E}, {0x00,0x36,0x36,0x00,0x00}, {0x00,0x56,0x36,0x00,0x00},
    {0x00,0x08,0x14,0x22,0x41}, {0x14,0x14,0x14,0x14,0x14}, {0x41,0x22,0x14,0x08,0x00}, {0x02,0x01,0x51,0x09,0x06},
    {0x32,0x49,0x79,0x41,0x3E}, {0x7E,0x11,0x11,0x11,0x7E}, {0x7F,0x49,0x49,0x49,0x36}, {0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C}, {0x7F,0x49,0x49,0x49,0x41}, {0x7F,0x09,0x09,0x01,0x01}, {0x3E,0x41,0x41,0x51,0x32},
    {0x7F,0x08,0x08,0x08,0x7F}, {0x00,0x41,0x7F,0x41,0x00}, {0x20,0x40,0x41,0x3F,0x01}, {0x7F,0x08,0x14,0x22,0x41},
    {0x7F,0x40,0x40,0x40,0x40}, {0x7F,0x02,0x04,0x02,0x7F}, {0x7F,0x04,0x08,0x10,0x7F}, {0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06}, {0x3E,0x41,0x51,0x21,0x5E}, {0x7F,0x09,0x19,0x29,0x46}, {0x46,0x49,0x49,0x49,0x31},
    {0x01,0x01,0x7F,0x01,0x01}, {0x3F,0x40,0x40,0x40,0x3F}, {0x1F,0x20,0x40,0x20,0x1F}, {0x7F,0x20,0x18,0x20,0x7F},
    {0x63,0x14,0x08,0x14,0x63}, {0x03,0x04,0x78,0x04,0x03}, {0x61,0x51,0x49,0x45,0x43}, {0x00,0x00,0x7F,0x41,0x41},
    {0x02,0x04,0x08,0x10,0x20}, {0x41,0x41,0x7F,0x00,0x00}, {0x04,0x02,0x01,0x02,0x04}, {0x40,0x40,0x40,0x40,0x40},
};

/* Colours as 0xAABBGGRR: the bytes R, G, B, A. */
#define MENU_BACK  0xE8201008u
#define MENU_BAR   0xFF6A4028u
#define MENU_TEXT  0xFFE8E8E8u
#define MENU_DIM   0xFF909090u
#define MENU_HEAD  0xFF4EC2F2u

static void menu_text(int x, int y, const char *s, uint32_t colour)
{
    for (; *s && x + 5 <= MENU_W; s++, x += 6) {
        int c = *s >= 'a' && *s <= 'z' ? *s - 32 : *s, i, j;
        if (c < ' ' || c > '_') c = '?';
        for (i = 0; i < 5; i++)
            for (j = 0; j < 7; j++)
                if (k_font[c - ' '][i] >> j & 1)
                    s_menu.px[(y + j) * MENU_W + x + i] = colour;
    }
}

/* A handheld without a desktop has nothing but the whole screen. */
static int menu_has_windows(void)
{
    const char *driver = SDL_GetCurrentVideoDriver();
    return driver && (!strcmp(driver, "x11") || !strcmp(driver, "wayland"));
}

static void menu_label(int item, char *name, char *value, size_t n)
{
    value[0] = '\0';
    switch (item) {
    case M_RESUME:   snprintf(name, n, "Back to the game"); break;
    case M_QUALITY:  snprintf(name, n, "Picture quality");
                     snprintf(value, n, "%s", quality_name(s_set.quality)); break;
    case M_SCALE:    snprintf(name, n, "Resolution");
                     snprintf(value, n, "%ux%u", scale_halves() * 320, scale_halves() * 240); break;
    case M_ASPECT:   snprintf(name, n, "Aspect ratio");
                     snprintf(value, n, "%s", aspect_name(s_set.aspect)); break;
    case M_FILTER:   snprintf(name, n, "Texture filter");
                     snprintf(value, n, "%s", s_set.filter == FILT_POINT ? "point" : "bilinear"); break;
    case M_VSYNC:    snprintf(name, n, "VSync");
                     snprintf(value, n, "%s", s_set.vsync ? "on" : "off"); break;
    case M_CAP:      snprintf(name, n, "Frame rate cap");
                     if (s_set.fps_cap) snprintf(value, n, "%d", s_set.fps_cap);
                     else snprintf(value, n, "%d max", FPS_CEILING);
                     break;
    case M_FULLSCREEN: snprintf(name, n, "Fullscreen");
                     snprintf(value, n, "%s", !menu_has_windows() ? "always"
                              : s_is_fullscreen ? "on" : "off");
                     break;
    case M_VOLUME:   snprintf(name, n, "Sound volume");
                     snprintf(value, n, "%d%%", s_volume); break;
    case M_BACKGROUND: snprintf(name, n, "Sound in the background");
                     snprintf(value, n, "%s", strcmp(s_background, "play") ? "off" : "on"); break;
    case M_LANGUAGE: snprintf(name, n, "Language (next start)");
                     snprintf(value, n, "%s", s_language); break;
    case M_SWAP_AB:  snprintf(name, n, "Swap A and B");
                     snprintf(value, n, "%s", s_swap_ab ? "on" : "off"); break;
    case M_SWAP_XY:  snprintf(name, n, "Swap X and Y");
                     snprintf(value, n, "%s", s_swap_xy ? "on" : "off"); break;
    case M_SWAP_SH:  snprintf(name, n, "Swap L1/L2 and R1/R2");
                     snprintf(value, n, "%s", s_swap_sh ? "on" : "off"); break;
    case M_UPLOAD:   snprintf(name, n, "Vertex upload");
                     snprintf(value, n, "%s", s_safe_upload ? "safe" : "fast"); break;
    case M_LEVELS:   snprintf(name, n, "Level select..."); break;
    default:         snprintf(name, n, "%s", s_menu.quit_armed ? "Press again to quit" : "Quit the game"); break;
    }
}

static void menu_bar(int row)
{
    int x, y;
    for (y = row - 2; y < row + MENU_ROW - 2; y++)
        for (x = 4; x < MENU_W - 4; x++) s_menu.px[y * MENU_W + x] = MENU_BAR;
}

static void menu_render_levels(void)
{
    static const char *const status[] = { "", "Load or start a game first", "Unpause the game first",
                                          "The game is changing level" };
    int i, st = s_menu.level_state;
    menu_text(10, 10, "LEVEL SELECT", MENU_HEAD);
    for (i = 0; i < LV_ROWS && s_menu.top + i <= s_lv_count; i++) {
        int item = s_menu.top + i, row = 26 + i * MENU_ROW;
        if (item == s_menu.level) menu_bar(row);
        menu_text(10, row, item < s_lv_count ? s_lv[item].name : "Back", MENU_TEXT);
    }
    menu_text(10, MENU_H - 27, st > 0 && st < 4 ? status[st] : "A: go there   Left/right: a page", MENU_DIM);
    menu_text(10, MENU_H - 15, "B or Esc: back", MENU_DIM);
}

static void menu_render(void)
{
    int i;
    for (i = 0; i < MENU_W * MENU_H; i++) s_menu.px[i] = MENU_BACK;
    if (s_menu.levels) { menu_render_levels(); return; }
    menu_text(10, 10, "SETTINGS", MENU_HEAD);
    for (i = 0; i < M_COUNT; i++) {
        char name[48], value[48];
        int row = 26 + i * MENU_ROW;
        if (i == s_menu.sel) menu_bar(row);
        menu_label(i, name, value, sizeof name);
        menu_text(10, row, name, MENU_TEXT);
        menu_text(MENU_W - 10 - 6 * (int)strlen(value), row, value, MENU_TEXT);
    }
    menu_text(10, MENU_H - 27, "Up/down choose, left/right change", MENU_DIM);
    menu_text(10, MENU_H - 15, "B or Esc: back to the game", MENU_DIM);
}

static void menu_open(int open)
{
    s_menu.open = open;
    s_menu.dirty = 1;
    s_menu.quit_armed = 0;
    s_menu.levels = 0;
    s_menu.sel = M_RESUME;
    xbox_InputKeysClear();
    if (open) {
        xbox_InputPadCapture(1);
        s_menu.release = 0;
    } else {
        s_menu.release = 1;
    }
}

static int menu_step(int v, int dir, int count) { return (v + count + dir) % count; }

/* Keep the chosen level in view. */
static void levels_show(int item)
{
    s_menu.level = item;
    if (item < s_menu.top) s_menu.top = item;
    if (item >= s_menu.top + LV_ROWS) s_menu.top = item - LV_ROWS + 1;
    s_menu.dirty = 1;
}

static void levels_change(int dir)
{
    if (dir) {                   /* a page, without going round */
        levels_show(clampi(s_menu.level + dir * LV_ROWS, 0, s_lv_count));
    } else if (s_menu.level >= s_lv_count) {
        s_menu.levels = 0;
        s_menu.dirty = 1;
    } else if (vexx_level_request(s_lv[s_menu.level].path)) {
        menu_open(0);
    }
}

/* B or Escape. */
static void menu_back(void)
{
    if (!s_menu.levels) { menu_open(0); return; }
    s_menu.levels = 0;
    s_menu.dirty = 1;
}

/* Left/right (dir -1, 1) or A (dir 0) on the chosen row. */
static void menu_change(int dir)
{
    static const char *const langs[] = { "english", "french", "german", "spanish", "italian" };
    static const int caps[] = { 0, 30, 60, 120 };
    uint32_t scale = scale_halves();
    int d = dir ? dir : 1, i;

    if (s_menu.levels) { levels_change(dir); return; }
    switch (s_menu.sel) {
    case M_RESUME: if (!dir) menu_open(0); return;
    case M_LEVELS:
        if (dir) return;
        levels_load();
        s_menu.levels = 1;
        s_menu.quit_armed = 0;
        s_menu.top = 0;
        levels_show(s_menu.level < s_lv_count ? s_menu.level : 0);
        return;
    case M_QUIT:
        if (dir) return;
        if (s_menu.quit_armed) vexx_quit_clean("quit from the menu");
        s_menu.quit_armed = 1;
        s_menu.dirty = 1;
        return;
    case M_QUALITY:  s_set.quality = menu_step(s_set.quality, d, 3); break;
    case M_SCALE:    s_set.res_scale = menu_step(s_set.res_scale - 1, d, 4) + 1;
                     if (s_set.quality != QUAL_BALANCED) s_set.quality = QUAL_BALANCED;
                     break;
    case M_ASPECT:   s_set.aspect = menu_step(s_set.aspect, d, 3); break;
    case M_FILTER:
        s_set.filter = s_set.filter == FILT_POINT ? FILT_BILINEAR : FILT_POINT;
        glDeleteSamplers((GLsizei)(sizeof s_samp / sizeof s_samp[0][0][0]), &s_samp[0][0][0]);
        memset(s_samp, 0, sizeof s_samp);
        memset(s_bound_samp, 0, sizeof s_bound_samp);
        break;
    case M_VSYNC:
        s_set.vsync = !s_set.vsync;
        SDL_GL_SetSwapInterval(s_set.vsync);
        break;
    case M_CAP:
        for (i = 0; i < 4 && caps[i] != s_set.fps_cap; i++) {}
        s_set.fps_cap = caps[menu_step(i < 4 ? i : 0, d, 4)];
        break;
    case M_FULLSCREEN:
        if (!menu_has_windows()) return;
        s_set.fullscreen = !s_is_fullscreen;
        set_fullscreen(s_set.fullscreen);
        break;
    case M_VOLUME:
        s_volume = dir ? clampi(s_volume + dir * 10, 0, 100) : s_volume;
        xa2_set_volume(s_volume / 100.0f);
        break;
    case M_BACKGROUND:
        snprintf(s_background, sizeof s_background, "%s", strcmp(s_background, "play") ? "play" : "mute");
        break;
    case M_LANGUAGE:
        for (i = 0; i < 5 && strcmp(langs[i], s_language); i++) {}
        snprintf(s_language, sizeof s_language, "%s", langs[menu_step(i < 5 ? i : 0, d, 5)]);
        break;
    case M_SWAP_AB: s_swap_ab = !s_swap_ab; pad_apply(1); break;
    case M_SWAP_XY: s_swap_xy = !s_swap_xy; pad_apply(1); break;
    case M_SWAP_SH: s_swap_sh = !s_swap_sh; pad_apply(1); break;
    case M_UPLOAD:  s_safe_upload = !s_safe_upload; break;
    }
    if (scale_halves() != scale) s_menu.new_targets = 1;
    s_menu.quit_armed = 0;
    s_menu.dirty = 1;
    settings_save();
}

static void menu_move(int dir)
{
    if (s_menu.levels) { levels_show(menu_step(s_menu.level, dir, s_lv_count + 1)); return; }
    s_menu.sel = menu_step(s_menu.sel, dir, M_COUNT);
    s_menu.quit_armed = 0;
    s_menu.dirty = 1;
}

/* 1 if the event was the menu's, and is not for the game. */
static int menu_event(const SDL_Event *ev)
{
    switch (ev->type) {
    case SDL_CONTROLLERBUTTONDOWN: {
        const uint32_t sticks = (1u << SDL_CONTROLLER_BUTTON_LEFTSTICK) | (1u << SDL_CONTROLLER_BUTTON_RIGHTSTICK);
        uint32_t bit = 1u << (ev->cbutton.button & 31);
        s_menu.held |= bit;
        if ((bit & sticks) && (s_menu.held & sticks) == sticks) {
            menu_open(!s_menu.open);
            return 0;
        }
        if (!s_menu.open) return 0;
        switch (ev->cbutton.button) {
        case SDL_CONTROLLER_BUTTON_DPAD_UP:    menu_move(-1); break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  menu_move(1); break;
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  menu_change(-1); break;
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: menu_change(1); break;
        case SDL_CONTROLLER_BUTTON_A:
            if (s_swap_ab) menu_back(); else menu_change(0);
            break;
        case SDL_CONTROLLER_BUTTON_B:
            if (s_swap_ab) menu_change(0); else menu_back();
            break;
        }
        return 0;                  /* the quit combo sees buttons too */
    }
    case SDL_CONTROLLERBUTTONUP:
        s_menu.held &= ~(1u << (ev->cbutton.button & 31));
        return 0;
    case SDL_CONTROLLERDEVICEREMOVED:
        s_menu.held = 0;
        return 0;
    case SDL_CONTROLLERAXISMOTION: {
        int *was, now;
        if (ev->caxis.axis == SDL_CONTROLLER_AXIS_LEFTX) was = &s_menu.stick_x;
        else if (ev->caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) was = &s_menu.stick_y;
        else return 0;
        now = ev->caxis.value > 20000 ? 1 : ev->caxis.value < -20000 ? -1
            : abs(ev->caxis.value) < 10000 ? 0 : *was;
        if (now != *was) {
            *was = now;
            if (now && s_menu.open) {
                if (was == &s_menu.stick_y) menu_move(now);
                else menu_change(now);
            }
        }
        return 0;
    }
    case SDL_KEYDOWN:
        if (ev->key.keysym.sym == SDLK_F10) {
            if (!ev->key.repeat) menu_open(!s_menu.open);
            return 1;
        }
        if (!s_menu.open) return 0;
        if (ev->key.keysym.sym == SDLK_F11          /* fullscreen, as ever */
            || (ev->key.keysym.sym == SDLK_RETURN && (ev->key.keysym.mod & KMOD_ALT)))
            return 0;
        switch (ev->key.keysym.sym) {
        case SDLK_UP:        menu_move(-1); break;
        case SDLK_DOWN:      menu_move(1); break;
        case SDLK_LEFT:      menu_change(-1); break;
        case SDLK_RIGHT:     menu_change(1); break;
        case SDLK_RETURN:
        case SDLK_SPACE:     if (!ev->key.repeat) menu_change(0); break;
        case SDLK_ESCAPE:
        case SDLK_BACKSPACE: menu_back(); break;
        }
        return 1;
    case SDL_KEYUP:
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP:
        return s_menu.open;
    default:
        return 0;
    }
}

/* After the events: give the game its controller back. */
static void menu_poll(void)
{
    /* The level list's status line follows the game. */
    if (s_menu.open && s_menu.levels && vexx_level_state() != s_menu.level_state) {
        s_menu.level_state = vexx_level_state();
        s_menu.dirty = 1;
    }
    if (s_menu.release && !s_menu.held) {
        s_menu.release = 0;
        xbox_InputPadCapture(0);
    }
}

/* Over the finished picture, before it is shown. Leaves blending on and the
 * viewport changed, as the caller's state cache is dropped anyway. */
static void menu_draw(int dw, int dh)
{
    int k;
    if (!s_menu.open) return;
    k = dw / MENU_W < dh / MENU_H ? dw / MENU_W : dh / MENU_H;
    if (k < 1) k = 1;
    if (!s_menu.tex) {
        glGenTextures(1, &s_menu.tex);
        bind_tex_edit(s_menu.tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, MENU_W, MENU_H);
        s_menu.dirty = 1;
    }
    bind_tex(0, s_menu.tex);
    if (s_menu.dirty) {
        menu_render();
        bind_tex_edit(s_menu.tex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, MENU_W, MENU_H, GL_RGBA, GL_UNSIGNED_BYTE, s_menu.px);
        s_menu.dirty = 0;
    }
    glViewport((dw - MENU_W * k) / 2, (dh - MENU_H * k) / 2, MENU_W * k, MENU_H * k);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(s_blit_prog);
    glUniform1i(u_blit_flip, 1);
    bind_samp(0, s_samp_pt);
    glBindVertexArray(s_blit_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glDisable(GL_BLEND);
}

/* Between frames: targets of the old size are written back and dropped. */
static void menu_apply(void)
{
    int i;
    if (!s_menu.new_targets) return;
    s_menu.new_targets = 0;
    for (i = 0; i < MAX_TARGETS; i++)
        if (s_tg[i].tex) {
            if (s_tg[i].dirty) readback(&s_tg[i]);
            target_release(&s_tg[i]);
        }
    for (i = 0; i < MAX_DEPTHS; i++)
        if (s_dp[i].rb) depth_release(&s_dp[i]);
}

#endif /* VEXX_NV2A_GLES_MENU_H */
