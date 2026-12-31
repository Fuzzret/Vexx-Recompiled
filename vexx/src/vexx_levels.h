/*
 * Level select: the levels the disc's Game.txt lists, grouped by the title the
 * game shows for them. Included once by the renderer that draws the settings
 * menu. The switch itself is the game's own (recomp_manual.c, on the game's
 * thread): booting a level directly instead would skip the setup its pause
 * menu needs.
 */
#ifndef VEXX_LEVELS_H
#define VEXX_LEVELS_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const char *vexx_game_dir(void);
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
    char file[1024], line[256];
    FILE *f;
    if (s_lv_count >= 0) return;
    s_lv_count = 0;
    snprintf(file, sizeof file, "%s/Game.txt", vexx_game_dir());
    f = fopen(file, "r");
    if (!f) return;
    while (s_lv_count < MAX_LEVELS && fgets(line, sizeof line, f)) {
        char *p, *e, *base, *w, *o;
        if (strncmp(line, "*Level", 6) || !(p = strchr(line, '"')) || !(e = strchr(++p, '"'))) continue;
        *e = 0;
        if (e - p < 5 || (size_t)(e - p) >= sizeof s_lv[0].path) continue;
        for (w = p; *w; w++) if (*w >= 'A' && *w <= 'Z') *w += 32;
        if (strcmp(e - 4, ".atr")) continue;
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

#endif /* VEXX_LEVELS_H */
