/*
 * EmotionPSX — Runtime CLI / OPL APPS Launch Argument Parser, M3U Playlist & Auto-VMC Helper
 *
 * Portable pure C (unit-tested on host via tests/check-launch-args.c and
 * linked into the PS2 EE runner).
 */
#include "launch-args.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (!cap) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int eq_ci(const char *a, const char *b)
{
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static int starts_with_ci(const char *s, const char *prefix)
{
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix))
            return 0;
        ++s;
        ++prefix;
    }
    return 1;
}

static const char *match_flag_val(const char *arg, const char *flag,
                                  int *idx, int argc, char *const argv[])
{
    size_t flen = strlen(flag);
    if (strcmp(arg, flag) == 0) {
        if (*idx + 1 < argc)
            return argv[++(*idx)];
        return NULL;
    }
    if (strncmp(arg, flag, flen) == 0 && arg[flen] == '=')
        return arg + flen + 1;
    return NULL;
}

void launch_args_init(struct launch_args *args)
{
    memset(args, 0, sizeof *args);
    copy_str(args->return_elf, sizeof args->return_elf, "mc0:/BOOT/IGR.ELF");
    args->disc_index = 1;
    args->output_480p = -1;
    args->fps_hud = -1;
    args->pad_profile = -1;
    args->smooth_filter = -1;
    args->dither_off = -1;
    args->widescreen = -1;
    args->hires = -1;
    args->auto_vmc = 1;
}

void launch_args_normalize_path(const char *raw, const char *default_device,
                                char *out, size_t out_size)
{
    if (!out || !out_size) return;
    out[0] = '\0';
    if (!raw) return;

    while (*raw == ' ' || *raw == '\t')
        ++raw;
    if (!*raw) return;

    char tmp[LAUNCH_PATH_MAX];
    size_t len = strlen(raw);
    while (len > 0 && (raw[len - 1] == ' ' || raw[len - 1] == '\t' ||
                       raw[len - 1] == '\r' || raw[len - 1] == '\n'))
        --len;
    if (len >= 2 && ((raw[0] == '"' && raw[len - 1] == '"') ||
                     (raw[0] == '\'' && raw[len - 1] == '\''))) {
        ++raw;
        len -= 2;
    }
    if (len >= sizeof tmp) len = sizeof tmp - 1;
    for (size_t i = 0; i < len; ++i)
        tmp[i] = (raw[i] == '\\') ? '/' : raw[i];
    tmp[len] = '\0';

    /* Rewrite PS2/OPL shorthand device prefixes: mass:/ -> mass0:/, mc:/ -> mc0:/, pfs:/ -> pfs0:/ */
    if (starts_with_ci(tmp, "mass:/")) {
        snprintf(out, out_size, "mass0:/%s", tmp + 6);
        return;
    }
    if (starts_with_ci(tmp, "mass:") && tmp[5] != '\0' && !isdigit((unsigned char)tmp[5])) {
        snprintf(out, out_size, "mass0:/%s", tmp + 5);
        return;
    }
    if (starts_with_ci(tmp, "mc:/")) {
        snprintf(out, out_size, "mc0:/%s", tmp + 4);
        return;
    }
    if (starts_with_ci(tmp, "pfs:/")) {
        snprintf(out, out_size, "pfs0:/%s", tmp + 5);
        return;
    }

    /* Already has a device prefix (e.g., mass0:/, mc0:/, pfs0:/, host:) */
    if (strchr(tmp, ':') != NULL) {
        copy_str(out, out_size, tmp);
        return;
    }

    /* Bare relative/absolute path without device prefix -> prepend default_device */
    if (default_device && default_device[0]) {
        const char *rel = (tmp[0] == '/') ? (tmp + 1) : tmp;
        size_t dlen = strlen(default_device);
        int has_slash = (dlen > 0 && default_device[dlen - 1] == '/');
        snprintf(out, out_size, "%s%s%s", default_device, has_slash ? "" : "/", rel);
    } else {
        copy_str(out, out_size, tmp);
    }
}

void launch_args_parse(struct launch_args *args, int argc, char *const argv[],
                       const char *default_device)
{
    launch_args_init(args);
    if (!argv || argc <= 1) return;

    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (!a || !a[0]) continue;

        const char *val = NULL;
        if ((val = match_flag_val(a, "--disc", &i, argc, argv)) != NULL) {
            launch_args_normalize_path(val, default_device, args->disc_path, sizeof args->disc_path);
        } else if ((val = match_flag_val(a, "--disc-index", &i, argc, argv)) != NULL) {
            int idx = atoi(val);
            if (idx >= 1 && idx <= LAUNCH_MAX_DISCS)
                args->disc_index = idx;
        } else if ((val = match_flag_val(a, "--card1", &i, argc, argv)) != NULL) {
            if (eq_ci(val, "none")) {
                args->card1_path[0] = '\0';
                args->auto_vmc = 0;
            } else {
                launch_args_normalize_path(val, default_device, args->card1_path, sizeof args->card1_path);
            }
        } else if ((val = match_flag_val(a, "--card2", &i, argc, argv)) != NULL) {
            if (eq_ci(val, "none"))
                args->card2_path[0] = '\0';
            else
                launch_args_normalize_path(val, default_device, args->card2_path, sizeof args->card2_path);
        } else if ((val = match_flag_val(a, "--return-elf", &i, argc, argv)) != NULL) {
            launch_args_normalize_path(val, "mc0:", args->return_elf, sizeof args->return_elf);
        } else if (strcmp(a, "--no-auto-vmc") == 0) {
            args->auto_vmc = 0;
        } else if (strcmp(a, "--auto-vmc") == 0) {
            args->auto_vmc = 1;
        } else if ((val = match_flag_val(a, "--output", &i, argc, argv)) != NULL) {
            if (eq_ci(val, "480p"))
                args->output_480p = 1;
            else if (eq_ci(val, "480i"))
                args->output_480p = 0;
        } else if (strcmp(a, "--480p") == 0) {
            args->output_480p = 1;
        } else if (strcmp(a, "--480i") == 0) {
            args->output_480p = 0;
        } else if (strcmp(a, "--fps-hud") == 0) {
            args->fps_hud = 1;
        } else if (strcmp(a, "--no-fps-hud") == 0) {
            args->fps_hud = 0;
        } else if ((val = match_flag_val(a, "--pad", &i, argc, argv)) != NULL) {
            if (eq_ci(val, "dualshock"))
                args->pad_profile = 0;
            else if (eq_ci(val, "analog"))
                args->pad_profile = 1;
            else if (eq_ci(val, "digital"))
                args->pad_profile = 2;
        } else if ((val = match_flag_val(a, "--filter", &i, argc, argv)) != NULL) {
            if (eq_ci(val, "smooth") || eq_ci(val, "bilinear"))
                args->smooth_filter = 1;
            else if (eq_ci(val, "sharp") || eq_ci(val, "nearest"))
                args->smooth_filter = 0;
        } else if ((val = match_flag_val(a, "--dither", &i, argc, argv)) != NULL) {
            if (eq_ci(val, "off") || eq_ci(val, "0"))
                args->dither_off = 1;
            else if (eq_ci(val, "native") || eq_ci(val, "on") || eq_ci(val, "1"))
                args->dither_off = 0;
        } else if ((val = match_flag_val(a, "--aspect", &i, argc, argv)) != NULL) {
            if (eq_ci(val, "16:9") || eq_ci(val, "wide"))
                args->widescreen = 1;
            else if (eq_ci(val, "4:3") || eq_ci(val, "native"))
                args->widescreen = 0;
        } else if ((val = match_flag_val(a, "--res", &i, argc, argv)) != NULL ||
                   (val = match_flag_val(a, "--resolution", &i, argc, argv)) != NULL) {
            if (eq_ci(val, "2x") || eq_ci(val, "hires"))
                args->hires = 1;
            else if (eq_ci(val, "1x") || eq_ci(val, "native"))
                args->hires = 0;
        } else if (a[0] != '-' && !args->disc_path[0]) {
            /* Bare positional path (e.g. OPL APPS title.cfg argv1=...) */
            launch_args_normalize_path(a, default_device, args->disc_path, sizeof args->disc_path);
        }
    }
}

/*
 * Normalize Sony PS1 product codes (SLUS_005.94, SCUS-943.00, SLUS-00594, SLUS_00594)
 * into canonical OPL/Redump format: XXXX_NNN.NN (4 uppercase letters, '_', 3 digits, '.', 2 digits).
 */
static int canonicalize_sony_serial(const char *s, char out[LAUNCH_SERIAL_MAX])
{
    size_t len = strlen(s);
    if (len < 10 || len > 11)
        return 0;
    for (int i = 0; i < 4; ++i)
        if (!isalpha((unsigned char)s[i]))
            return 0;
    if (s[4] != '_' && s[4] != '-')
        return 0;

    char d[5];
    if (len == 11) {
        if (s[8] != '.')
            return 0;
        d[0] = s[5]; d[1] = s[6]; d[2] = s[7];
        d[3] = s[9]; d[4] = s[10];
    } else {
        d[0] = s[5]; d[1] = s[6]; d[2] = s[7];
        d[3] = s[8]; d[4] = s[9];
    }
    for (int i = 0; i < 5; ++i)
        if (!isdigit((unsigned char)d[i]))
            return 0;

    out[0]  = (char)toupper((unsigned char)s[0]);
    out[1]  = (char)toupper((unsigned char)s[1]);
    out[2]  = (char)toupper((unsigned char)s[2]);
    out[3]  = (char)toupper((unsigned char)s[3]);
    out[4]  = '_';
    out[5]  = d[0];
    out[6]  = d[1];
    out[7]  = d[2];
    out[8]  = '.';
    out[9]  = d[3];
    out[10] = d[4];
    out[11] = '\0';
    return 1;
}

void launch_args_extract_serial(const char *boot_path, const char *disc_path,
                                char out[LAUNCH_SERIAL_MAX])
{
    out[0] = '\0';

    if (boot_path && boot_path[0]) {
        const char *base = boot_path;
        for (const char *p = boot_path; *p; ++p)
            if (*p == '/' || *p == '\\' || *p == ':')
                base = p + 1;

        char cand[LAUNCH_SERIAL_MAX];
        size_t n = 0;
        for (const char *p = base; *p && *p != ';' && n + 1 < sizeof cand; ++p) {
            unsigned char c = (unsigned char)*p;
            if (isalnum(c) || c == '_' || c == '.' || c == '-')
                cand[n++] = (char)toupper(c);
        }
        cand[n] = '\0';
        if (canonicalize_sony_serial(cand, out))
            return;

        /* Accept non-generic EXE names (normalize '-' -> '_') */
        if (n >= 4 && !eq_ci(cand, "PSX.EXE") && !eq_ci(cand, "MAIN.EXE")) {
            for (size_t i = 0; i < n; ++i)
                if (cand[i] == '-') cand[i] = '_';
            copy_str(out, LAUNCH_SERIAL_MAX, cand);
            return;
        }
    }

    /* Fallback: sanitized disc filename stem */
    if (disc_path && disc_path[0]) {
        const char *base = disc_path;
        for (const char *p = disc_path; *p; ++p)
            if (*p == '/' || *p == '\\' || *p == ':')
                base = p + 1;
        const char *dot = strrchr(base, '.');
        size_t stem_len = dot ? (size_t)(dot - base) : strlen(base);
        size_t n = 0;
        for (size_t i = 0; i < stem_len && n < 20; ++i) {
            unsigned char c = (unsigned char)base[i];
            if (isalnum(c))
                out[n++] = (char)toupper(c);
            else if ((c == ' ' || c == '-' || c == '_') && n > 0 && out[n - 1] != '_')
                out[n++] = '_';
        }
        while (n > 0 && out[n - 1] == '_')
            --n;
        out[n] = '\0';
        if (n > 0)
            return;
    }

    copy_str(out, LAUNCH_SERIAL_MAX, "EMOTIONPSX");
}

int launch_args_format_auto_vmc(const char *device, const char *serial,
                                char out[LAUNCH_PATH_MAX])
{
    if (!device || !device[0] || !serial || !serial[0] || !out)
        return -1;
    int needed = snprintf(out, LAUNCH_PATH_MAX, "%s/VMC/%s_0.mcr", device, serial);
    return (needed > 0 && needed < LAUNCH_PATH_MAX) ? 0 : -1;
}

int launch_args_is_m3u(const char *path)
{
    if (!path) return 0;
    const char *dot = strrchr(path, '.');
    return dot != NULL && eq_ci(dot, ".m3u");
}

int launch_args_parse_m3u_text(const char *m3u_path, const char *text,
                               const char *default_device,
                               struct launch_playlist *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (!m3u_path || !text) return -1;

    /* Extract parent directory of the .m3u file (including trailing '/' or ':') */
    char base_dir[LAUNCH_PATH_MAX];
    copy_str(base_dir, sizeof base_dir, m3u_path);
    for (char *p = base_dir; *p; ++p)
        if (*p == '\\') *p = '/';
    char *slash = strrchr(base_dir, '/');
    if (slash) {
        slash[1] = '\0';
    } else {
        char *colon = strrchr(base_dir, ':');
        if (colon) colon[1] = '\0';
        else base_dir[0] = '\0';
    }

    /* Skip UTF-8 BOM if present */
    const unsigned char *u = (const unsigned char *)text;
    if (u[0] == 0xEF && u[1] == 0xBB && u[2] == 0xBF)
        text += 3;

    const char *p = text;
    while (*p && out->count < LAUNCH_MAX_DISCS) {
        const char *line = p;
        while (*p && *p != '\n' && *p != '\r')
            ++p;
        size_t len = (size_t)(p - line);
        while (*p == '\r' || *p == '\n')
            ++p;

        while (len > 0 && (*line == ' ' || *line == '\t')) {
            ++line;
            --len;
        }
        while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t'))
            --len;
        if (len == 0 || line[0] == '#')
            continue;

        char entry[LAUNCH_PATH_MAX];
        if (len >= sizeof entry) len = sizeof entry - 1;
        for (size_t i = 0; i < len; ++i)
            entry[i] = (line[i] == '\\') ? '/' : line[i];
        entry[len] = '\0';

        /* Strip optional enclosing quotes */
        if (len >= 2 && ((entry[0] == '"' && entry[len - 1] == '"') ||
                         (entry[0] == '\'' && entry[len - 1] == '\''))) {
            memmove(entry, entry + 1, len - 2);
            entry[len - 2] = '\0';
        }
        if (!entry[0])
            continue;

        char resolved[LAUNCH_PATH_MAX];
        if (strchr(entry, ':') != NULL) {
            launch_args_normalize_path(entry, default_device, resolved, sizeof resolved);
        } else if (entry[0] == '/') {
            launch_args_normalize_path(entry, default_device, resolved, sizeof resolved);
        } else if (base_dir[0]) {
            const char *rel = entry;
            while (rel[0] == '.' && rel[1] == '/')
                rel += 2;
            size_t blen = strlen(base_dir);
            size_t rlen = strlen(rel);
            if (blen + rlen >= sizeof resolved)
                continue;
            memcpy(resolved, base_dir, blen);
            memcpy(resolved + blen, rel, rlen + 1);
        } else {
            launch_args_normalize_path(entry, default_device, resolved, sizeof resolved);
        }

        if (resolved[0]) {
            copy_str(out->paths[out->count], sizeof out->paths[0], resolved);
            out->count++;
        }
    }

    return out->count > 0 ? 0 : -1;
}

int launch_args_load_m3u(const char *m3u_path, const char *default_device,
                         struct launch_playlist *out)
{
    if (!m3u_path || !out) return -1;
    memset(out, 0, sizeof *out);

    FILE *fp = fopen(m3u_path, "rb");
    if (!fp) return -1;

    char buf[4096];
    size_t n = fread(buf, 1, sizeof buf - 1, fp);
    fclose(fp);
    buf[n] = '\0';

    return launch_args_parse_m3u_text(m3u_path, buf, default_device, out);
}
