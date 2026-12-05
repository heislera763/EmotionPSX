#include "game-cfg.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void test_paths(void)
{
    char out[LAUNCH_PATH_MAX];
    assert(game_cfg_format_path("mass0:", "SLUS_005.94", out) == 0);
    assert(strcmp(out, "mass0:/CFG/EMOTIONPSX/SLUS_005.94.cfg") == 0);

    assert(game_cfg_format_path("pfs0:/", "SCUS_943.00", out) == 0);
    assert(strcmp(out, "pfs0:/CFG/EMOTIONPSX/SCUS_943.00.cfg") == 0);

    assert(game_cfg_format_path("host:", "SLUS_007.07", out) == 0);
    assert(strcmp(out, "host:SLUS_007.07.cfg") == 0);

    assert(game_cfg_format_path("", "SLUS_005.94", out) < 0);
    assert(game_cfg_format_path("mass0:", "", out) < 0);
}

static void test_parse_and_roundtrip(void)
{
    struct game_cfg cfg;
    game_cfg_init(&cfg);
    assert(cfg.output_480p == -1 && cfg.smooth_filter == -1 &&
           cfg.dither_off == -1 && cfg.widescreen == -1 &&
           cfg.hires == -1 && cfg.pad_profile == -1 && cfg.fps_hud == -1);

    const char *sample =
        "\xEF\xBB\xBF"
        "# EmotionPSX per-game settings\r\n"
        "; comment line\n"
        "video = 480p # inline comment\n"
        "resolution = 2x\n"
        "aspect = 16:9\n"
        "filter = smooth\n"
        "dither = off\n"
        "pad = digital\n"
        "fps_hud = on\n"
        "unknown_future_key = ignored_value\n";

    assert(game_cfg_parse_text(&cfg, sample) == 7);
    assert(cfg.output_480p == 1);
    assert(cfg.hires == 1);
    assert(cfg.widescreen == 1);
    assert(cfg.smooth_filter == 1);
    assert(cfg.dither_off == 1);
    assert(cfg.pad_profile == 2);
    assert(cfg.fps_hud == 1);

    char formatted[512];
    int len = game_cfg_format_text(&cfg, formatted, sizeof formatted);
    assert(len > 0);

    struct game_cfg rt;
    game_cfg_init(&rt);
    assert(game_cfg_parse_text(&rt, formatted) == 7);
    assert(memcmp(&cfg, &rt, sizeof cfg) == 0);
}

static void test_file_roundtrip(void)
{
    char tmpl[] = "/tmp/emotionpsx-cfg-XXXXXX";
    int fd = mkstemp(tmpl);
    assert(fd >= 0);
    close(fd);

    struct game_cfg w;
    game_cfg_init(&w);
    w.output_480p   = 0;
    w.hires         = 0;
    w.widescreen    = 1;
    w.smooth_filter = 0;
    w.dither_off    = 1;
    w.pad_profile   = 1;
    w.fps_hud       = 0;

    assert(game_cfg_save_file(&w, tmpl) == 0);

    struct game_cfg r;
    game_cfg_init(&r);
    assert(game_cfg_load_file(&r, tmpl) == 0);
    assert(memcmp(&w, &r, sizeof w) == 0);

    unlink(tmpl);
    assert(game_cfg_load_file(&r, tmpl) < 0);
}

int main(void)
{
    test_paths();
    test_parse_and_roundtrip();
    test_file_roundtrip();
    puts("Per-game config path, parse, format, and file round-trip checks passed.");
    return 0;
}
