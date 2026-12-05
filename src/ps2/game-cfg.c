/*
 * EmotionPSX — Per-Game Persistent Configuration Parser & Writer
 */
#include "game-cfg.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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

void game_cfg_init(struct game_cfg *cfg)
{
    if (!cfg) return;
    cfg->output_480p   = -1;
    cfg->smooth_filter = -1;
    cfg->dither_off    = -1;
    cfg->widescreen    = -1;
    cfg->hires         = -1;
    cfg->pad_profile   = -1;
    cfg->fps_hud       = -1;
}

int game_cfg_format_path(const char *device, const char *serial,
                         char out[LAUNCH_PATH_MAX])
{
    if (!device || !device[0] || !serial || !serial[0] || !out)
        return -1;
    int needed;
    if (eq_ci(device, "host:")) {
        needed = snprintf(out, LAUNCH_PATH_MAX, "host:%s.cfg", serial);
    } else {
        size_t dlen = strlen(device);
        int has_slash = (dlen > 0 && device[dlen - 1] == '/');
        needed = snprintf(out, LAUNCH_PATH_MAX, "%s%sCFG/EMOTIONPSX/%s.cfg",
                          device, has_slash ? "" : "/", serial);
    }
    return (needed > 0 && needed < LAUNCH_PATH_MAX) ? 0 : -1;
}

static void trim_slice(const char **start, const char **end)
{
    while (*start < *end && (**start == ' ' || **start == '\t'))
        ++(*start);
    while (*end > *start && ((*end)[-1] == ' ' || (*end)[-1] == '\t' ||
                             (*end)[-1] == '\r' || (*end)[-1] == '\n'))
        --(*end);
}

int game_cfg_parse_text(struct game_cfg *cfg, const char *text)
{
    if (!cfg || !text)
        return -1;

    /* Skip UTF-8 BOM if present. */
    const unsigned char *u = (const unsigned char *)text;
    if (u[0] == 0xEF && u[1] == 0xBB && u[2] == 0xBF)
        text += 3;

    int parsed = 0;
    const char *p = text;
    while (*p) {
        const char *line = p;
        while (*p && *p != '\n' && *p != '\r')
            ++p;
        const char *line_end = p;
        while (*p == '\n' || *p == '\r')
            ++p;

        trim_slice(&line, &line_end);
        if (line >= line_end || *line == '#' || *line == ';')
            continue;

        const char *eq = memchr(line, '=', (size_t)(line_end - line));
        if (!eq)
            continue;

        const char *ks = line, *ke = eq;
        const char *vs = eq + 1, *ve = line_end;
        /* Strip trailing inline comments after value. */
        const char *hash = memchr(vs, '#', (size_t)(ve - vs));
        if (hash)
            ve = hash;
        trim_slice(&ks, &ke);
        trim_slice(&vs, &ve);
        if (ks >= ke || vs >= ve)
            continue;

        char key[32], val[32];
        size_t klen = (size_t)(ke - ks);
        size_t vlen = (size_t)(ve - vs);
        if (klen >= sizeof key || vlen >= sizeof val)
            continue;
        memcpy(key, ks, klen);
        key[klen] = '\0';
        memcpy(val, vs, vlen);
        val[vlen] = '\0';

        if (eq_ci(key, "video") || eq_ci(key, "output")) {
            if (eq_ci(val, "480p") || eq_ci(val, "1")) { cfg->output_480p = 1; ++parsed; }
            else if (eq_ci(val, "480i") || eq_ci(val, "0")) { cfg->output_480p = 0; ++parsed; }
        } else if (eq_ci(key, "filter")) {
            if (eq_ci(val, "smooth") || eq_ci(val, "bilinear") || eq_ci(val, "1")) { cfg->smooth_filter = 1; ++parsed; }
            else if (eq_ci(val, "sharp") || eq_ci(val, "nearest") || eq_ci(val, "0")) { cfg->smooth_filter = 0; ++parsed; }
        } else if (eq_ci(key, "dither")) {
            if (eq_ci(val, "off") || eq_ci(val, "0") || eq_ci(val, "disable")) { cfg->dither_off = 1; ++parsed; }
            else if (eq_ci(val, "native") || eq_ci(val, "on") || eq_ci(val, "1")) { cfg->dither_off = 0; ++parsed; }
        } else if (eq_ci(key, "aspect") || eq_ci(key, "widescreen")) {
            if (eq_ci(val, "16:9") || eq_ci(val, "wide") || eq_ci(val, "on") || eq_ci(val, "1")) { cfg->widescreen = 1; ++parsed; }
            else if (eq_ci(val, "4:3") || eq_ci(val, "native") || eq_ci(val, "off") || eq_ci(val, "0")) { cfg->widescreen = 0; ++parsed; }
        } else if (eq_ci(key, "resolution") || eq_ci(key, "res")) {
            if (eq_ci(val, "2x") || eq_ci(val, "hires") || eq_ci(val, "1")) { cfg->hires = 1; ++parsed; }
            else if (eq_ci(val, "1x") || eq_ci(val, "native") || eq_ci(val, "0")) { cfg->hires = 0; ++parsed; }
        } else if (eq_ci(key, "pad") || eq_ci(key, "controller")) {
            if (eq_ci(val, "dualshock") || eq_ci(val, "0")) { cfg->pad_profile = 0; ++parsed; }
            else if (eq_ci(val, "analog") || eq_ci(val, "1")) { cfg->pad_profile = 1; ++parsed; }
            else if (eq_ci(val, "digital") || eq_ci(val, "2")) { cfg->pad_profile = 2; ++parsed; }
        } else if (eq_ci(key, "fps_hud") || eq_ci(key, "hud")) {
            if (eq_ci(val, "on") || eq_ci(val, "1") || eq_ci(val, "true")) { cfg->fps_hud = 1; ++parsed; }
            else if (eq_ci(val, "off") || eq_ci(val, "0") || eq_ci(val, "false")) { cfg->fps_hud = 0; ++parsed; }
        }
    }
    return parsed;
}

int game_cfg_format_text(const struct game_cfg *cfg, char *out, size_t out_size)
{
    if (!cfg || !out || out_size < 16u)
        return -1;
    static const char *const pad_names[] = {"dualshock", "analog", "digital"};
    unsigned pmode = (cfg->pad_profile >= 0 && cfg->pad_profile <= 2)
                         ? (unsigned)cfg->pad_profile
                         : 0u;
    int n = snprintf(out, out_size,
                     "# EmotionPSX per-game settings\n"
                     "video=%s\n"
                     "resolution=%s\n"
                     "aspect=%s\n"
                     "filter=%s\n"
                     "dither=%s\n"
                     "pad=%s\n"
                     "fps_hud=%s\n",
                     (cfg->output_480p > 0) ? "480p" : "480i",
                     (cfg->hires > 0) ? "2x" : "1x",
                     (cfg->widescreen > 0) ? "16:9" : "4:3",
                     (cfg->smooth_filter > 0) ? "smooth" : "sharp",
                     (cfg->dither_off > 0) ? "off" : "native",
                     pad_names[pmode],
                     (cfg->fps_hud > 0) ? "on" : "off");
    return (n > 0 && (size_t)n < out_size) ? n : -1;
}

int game_cfg_load_file(struct game_cfg *cfg, const char *path)
{
    if (!cfg || !path || !path[0])
        return -1;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    char buf[1024];
    ssize_t rd = read(fd, buf, sizeof buf - 1u);
    close(fd);
    if (rd <= 0)
        return -1;
    buf[rd] = '\0';
    return (game_cfg_parse_text(cfg, buf) >= 0) ? 0 : -1;
}

int game_cfg_save_file(const struct game_cfg *cfg, const char *path)
{
    if (!cfg || !path || !path[0])
        return -1;
    char buf[512];
    int len = game_cfg_format_text(cfg, buf, sizeof buf);
    if (len <= 0)
        return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return -1;
    ssize_t wr = write(fd, buf, (size_t)len);
    int rc = close(fd);
    return (wr == (ssize_t)len && rc == 0) ? 0 : -1;
}
