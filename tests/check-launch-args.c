#include "launch-args.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_opl_apps_argv1(void)
{
    char *argv[] = {"EMOTIONPSX.ELF", "mass:/PS1/Metal Gear Solid (USA)/Metal Gear Solid (USA).m3u"};
    struct launch_args args;
    launch_args_parse(&args, 2, argv, "mass0:");

    assert(strcmp(args.disc_path, "mass0:/PS1/Metal Gear Solid (USA)/Metal Gear Solid (USA).m3u") == 0);
    assert(args.disc_index == 1);
    assert(args.card1_path[0] == '\0');
    assert(args.card2_path[0] == '\0');
    assert(args.auto_vmc == 1);
    assert(args.output_480p == -1);
    assert(args.fps_hud == -1);
    assert(args.pad_profile == -1);
    assert(args.smooth_filter == -1);
    assert(args.dither_off == -1);
    assert(args.widescreen == -1);
    assert(args.hires == -1);
    assert(strcmp(args.return_elf, "mc0:/BOOT/IGR.ELF") == 0);
}

static void test_explicit_flags(void)
{
    char *argv[] = {
        "EMOTIONPSX.ELF",
        "--disc", "/PS1/Final Fantasy VII (USA)/Final Fantasy VII (USA).m3u",
        "--disc-index=2",
        "--card1=mass:/VMC/SCUS_941.63_0.mcr",
        "--card2", "mass0:/VMC/SHARED_1.mcr",
        "--output", "480i",
        "--fps-hud",
        "--pad", "analog",
        "--filter=smooth",
        "--dither=off",
        "--aspect=16:9",
        "--res=2x",
        "--return-elf", "mc:/BOOT/OPNPS2LD.ELF",
    };
    struct launch_args args;
    launch_args_parse(&args, (int)(sizeof argv / sizeof *argv), argv, "mass0:");

    assert(strcmp(args.disc_path, "mass0:/PS1/Final Fantasy VII (USA)/Final Fantasy VII (USA).m3u") == 0);
    assert(args.disc_index == 2);
    assert(strcmp(args.card1_path, "mass0:/VMC/SCUS_941.63_0.mcr") == 0);
    assert(strcmp(args.card2_path, "mass0:/VMC/SHARED_1.mcr") == 0);
    assert(args.output_480p == 0);
    assert(args.fps_hud == 1);
    assert(args.pad_profile == 1);
    assert(args.smooth_filter == 1);
    assert(args.dither_off == 1);
    assert(args.widescreen == 1);
    assert(args.hires == 1);
    assert(strcmp(args.return_elf, "mc0:/BOOT/OPNPS2LD.ELF") == 0);
}

static void test_disable_auto_vmc(void)
{
    char *argv[] = {"EMOTIONPSX.ELF", "--disc=mass:/PS1/RR.cue", "--no-auto-vmc", "--480p", "--no-fps-hud", "--pad=digital", "--filter", "sharp", "--dither", "native", "--aspect", "4:3", "--resolution=1x"};
    struct launch_args args;
    launch_args_parse(&args, (int)(sizeof argv / sizeof *argv), argv, "mass0:");

    assert(strcmp(args.disc_path, "mass0:/PS1/RR.cue") == 0);
    assert(args.auto_vmc == 0);
    assert(args.output_480p == 1);
    assert(args.fps_hud == 0);
    assert(args.pad_profile == 2);
    assert(args.smooth_filter == 0);
    assert(args.dither_off == 0);
    assert(args.widescreen == 0);
    assert(args.hires == 0);
}

static void test_canonical_serial_and_auto_vmc(void)
{
    char serial[LAUNCH_SERIAL_MAX];
    char vmc[LAUNCH_PATH_MAX];

    launch_args_extract_serial("cdrom:\\SLUS_005.94;1", "mass0:/PS1/MGS.cue", serial);
    assert(strcmp(serial, "SLUS_005.94") == 0);
    assert(launch_args_format_auto_vmc("mass0:", serial, vmc) == 0);
    assert(strcmp(vmc, "mass0:/VMC/SLUS_005.94_0.mcr") == 0);

    launch_args_extract_serial("cdrom:\\SCUS-943.00;1", "mass0:/PS1/Ridge Racer.cue", serial);
    assert(strcmp(serial, "SCUS_943.00") == 0);

    launch_args_extract_serial("cdrom:\\SLUS-00594;1", "mass0:/PS1/Game.cue", serial);
    assert(strcmp(serial, "SLUS_005.94") == 0);
    launch_args_extract_serial("cdrom:\\slps_01234;1", "mass0:/PS1/Game.cue", serial);
    assert(strcmp(serial, "SLPS_012.34") == 0);

    launch_args_extract_serial("cdrom:\\PSX.EXE;1", "mass0:/PS1/Castlevania - SotN (USA).cue", serial);
    assert(strcmp(serial, "CASTLEVANIA_SOTN_USA") == 0);
}

static void test_m3u_playlist(void)
{
    assert(launch_args_is_m3u("mass0:/PS1/MGS/MGS.m3u") == 1);
    assert(launch_args_is_m3u("mass0:/PS1/MGS/MGS.M3U") == 1);
    assert(launch_args_is_m3u("mass0:/PS1/MGS/MGS.cue") == 0);

    const char *m3u_text =
        "\xEF\xBB\xBF"
        "# Metal Gear Solid (USA)\r\n"
        "\r\n"
        "Metal Gear Solid (USA) (Disc 1) (v1.0).cue\r\n"
        "  ./Metal Gear Solid (USA) (Disc 2) (v1.0).cue  \n"
        "mass:/PS1/Metal Gear Solid (USA)/Extra.cue\n";

    struct launch_playlist pl;
    assert(launch_args_parse_m3u_text(
               "mass0:/PS1/Metal Gear Solid (USA)/Metal Gear Solid (USA).m3u",
               m3u_text, "mass0:", &pl) == 0);
    assert(pl.count == 3);
    assert(strcmp(pl.paths[0], "mass0:/PS1/Metal Gear Solid (USA)/Metal Gear Solid (USA) (Disc 1) (v1.0).cue") == 0);
    assert(strcmp(pl.paths[1], "mass0:/PS1/Metal Gear Solid (USA)/Metal Gear Solid (USA) (Disc 2) (v1.0).cue") == 0);
    assert(strcmp(pl.paths[2], "mass0:/PS1/Metal Gear Solid (USA)/Extra.cue") == 0);

    assert(launch_args_parse_m3u_text("mass0:/PS1/empty.m3u", "# nothing\n\n", "mass0:", &pl) < 0);
}

int main(void)
{
    test_opl_apps_argv1();
    test_explicit_flags();
    test_disable_auto_vmc();
    test_canonical_serial_and_auto_vmc();
    test_m3u_playlist();
    puts("Launch argument parser, M3U playlists, and canonical auto-VMC serial checks passed.");
    return 0;
}
