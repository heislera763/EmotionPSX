#define NEWLIB_PORT_AWARE
#include <debug.h>
#include <fileXio_rpc.h>
#include <libpad.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include "launch-config.h"
#include "disc-picker.h"
#include "launch-args.h"
#include "runner-hooks.h"
#include "iso_fs.h"
#include "iso_image.h"

enum { MENU_ROWS = 14, MENU_WIDTH = 66 };

struct entry {
    char name[sizeof ((iox_dirent_t *)0)->name];
    bool folder;
};

struct listing {
    struct entry *entries;
    size_t count;
};

static int entry_order(const void *left, const void *right)
{
    const struct entry *a = left, *b = right;
    if (a->folder != b->folder) return a->folder ? -1 : 1;
    int folded = strcasecmp(a->name, b->name);
    return folded ? folded : strcmp(a->name, b->name);
}

static int has_cue_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot != NULL && strcasecmp(dot, ".cue") == 0;
}

static int list_folder(const char *path, struct listing *listing)
{
    int fd = fileXioDopen(path);
    if (fd < 0) return -1;

    struct listing result = {0};
    size_t capacity = 0;
    iox_dirent_t item;
    int rc;
    while ((rc = fileXioDread(fd, &item)) > 0) {
        item.name[sizeof item.name - 1] = '\0';
        if (!item.name[0] || !strcmp(item.name, ".") || !strcmp(item.name, "..") ||
            strpbrk(item.name, "/\\:"))
            continue;
        bool folder = FIO_S_ISDIR(item.stat.mode);
        if (!folder && (!FIO_S_ISREG(item.stat.mode) ||
                        (!ISO_HasDiscExtension(item.name) && !launch_args_is_m3u(item.name))))
            continue;
        if (result.count == capacity) {
            if (capacity > SIZE_MAX / sizeof *result.entries / 2) {
                rc = -1;
                break;
            }
            capacity = capacity ? capacity * 2 : 32;
            struct entry *entries = realloc(result.entries, capacity * sizeof *entries);
            if (!entries) {
                rc = -1;
                break;
            }
            result.entries = entries;
        }
        struct entry *entry = &result.entries[result.count++];
        strcpy(entry->name, item.name);
        entry->folder = folder;
    }
    fileXioDclose(fd);
    if (rc < 0) {
        free(result.entries);
        return -1;
    }
    if (result.count > 1)
        qsort(result.entries, result.count, sizeof *result.entries, entry_order);
    free(listing->entries);
    *listing = result;
    return 0;
}

static const char *display_name(char text[MENU_WIDTH + 1], const char *name)
{
    size_t i = 0;
    for (; name[i] && i < MENU_WIDTH; ++i) {
        unsigned char c = name[i];
        text[i] = c >= ' ' && c <= '~' ? c : '?';
    }
    if (i == MENU_WIDTH && name[i]) memcpy(text + i - 3, "...", 3);
    text[i] = '\0';
    return text;
}

static void render_menu(const char *path, const struct listing *listing, size_t selected,
                        const char *swap, const char *message)
{
    char name[MENU_WIDTH + 1];
    scr_clear();
#ifndef EMOTION_VERSION
#define EMOTION_VERSION "dev"
#endif
    scr_printf("EmotionPSX %s\n%s\n\n", EMOTION_VERSION, display_name(name, path));
    if (!listing->count) scr_printf("No disc images or folders here.\n");
    size_t first = selected / MENU_ROWS * MENU_ROWS;
    for (size_t i = first; i < listing->count && i - first < MENU_ROWS; ++i) {
        const struct entry *entry = &listing->entries[i];
        scr_printf("%c %s%s\n", i == selected ? '>' : ' ', entry->folder ? "/" : "",
                   display_name(name, entry->name));
    }
    scr_printf("\nCross  Play/Open   Circle  Back     L1/R1  Page\n"
               "Square Browse/Swap                  Start  Exit to OPL\n");
    if (swap[0]) scr_printf("Swap disc: %s\n", display_name(name, strrchr(swap, '/') + 1));
    if (message) scr_printf("%s\n", message);
}

static int loadable_disc(const char *path)
{
    if (ISO_Open(path) < 0) return 0;
    int result = ISOFS_Init();
    ISO_Close();
    return result == 0;
}

static int loadable_target(const char *path, const char *default_device)
{
    if (launch_args_is_m3u(path)) {
        struct launch_playlist pl;
        if (launch_args_load_m3u(path, default_device, &pl) != 0 || pl.count <= 0)
            return 0;
        return loadable_disc(pl.paths[0]);
    }
    return loadable_disc(path);
}

/*
 * Check if a game folder has a single unambiguous launch target:
 * - exactly 1 .m3u playlist (multi-disc or curated set), OR
 * - 0 .m3u, 0 subfolders, and exactly 1 .cue (standard single-disc folder).
 */
static int find_direct_folder_target(const char *dir, const struct listing *sub,
                                     char out[DISC_PATH_SIZE])
{
    size_t m3u_count = 0, cue_count = 0, dir_count = 0;
    const char *m3u_name = NULL, *cue_name = NULL;
    for (size_t i = 0; i < sub->count; ++i) {
        if (sub->entries[i].folder) {
            ++dir_count;
        } else if (launch_args_is_m3u(sub->entries[i].name)) {
            ++m3u_count;
            m3u_name = sub->entries[i].name;
        } else if (has_cue_ext(sub->entries[i].name)) {
            ++cue_count;
            cue_name = sub->entries[i].name;
        }
    }
    const char *chosen = NULL;
    if (m3u_count == 1)
        chosen = m3u_name;
    else if (m3u_count == 0 && dir_count == 0 && cue_count == 1)
        chosen = cue_name;
    if (!chosen)
        return 0;

    int needed = snprintf(out, DISC_PATH_SIZE, "%s/%s", dir, chosen);
    return needed > 0 && (size_t)needed < DISC_PATH_SIZE;
}

int pick_discs(const char *root, const char *preferred_subdir,
               char first[DISC_PATH_SIZE], char swap[DISC_PATH_SIZE])
{
    struct listing listing = {0};
    char path[DISC_PATH_SIZE], target[DISC_PATH_SIZE];
    strcpy(path, root);
    swap[0] = '\0';

    char default_dev[32];
    const char *colon = strchr(root, ':');
    if (colon && (size_t)(colon - root) + 1 < sizeof default_dev) {
        size_t n = (size_t)(colon - root) + 1;
        memcpy(default_dev, root, n);
        default_dev[n] = '\0';
    } else {
        strcpy(default_dev, "mass0:");
    }

    /* The internal ATA block device can appear after the exFAT driver starts. */
    for (unsigned attempt = 0; list_folder(path, &listing) < 0; ++attempt) {
        if (attempt == 49) return PICK_ERROR;
        usleep(100000);
    }
    const size_t root_length = strlen(root);

    /* Prefer opening directly in /PS1 when present on an OPL exFAT drive. */
    if (preferred_subdir && preferred_subdir[0]) {
        int needed = snprintf(target, sizeof target, "%s%s%s", root,
                              (root_length > 0 && root[root_length - 1] == '/') ? "" : "/",
                              preferred_subdir);
        if (needed > 0 && (size_t)needed < sizeof target && list_folder(target, &listing) == 0)
            strcpy(path, target);
    }

    size_t selected = 0;
    unsigned previous = 0xffff;
    bool pad_ready = false;
    scr_setCursor(0);
    render_menu(path, &listing, selected, swap, "Connect a controller to port 1.");

    for (;;) {
        usleep(16000);
        int state = padGetState(0, 0);
        runner_on_pad_state(0, 0, state);
        struct padButtonStatus pad;
        unsigned char rd = (state == PAD_STATE_DISCONN || state == PAD_STATE_EXECCMD || state == PAD_STATE_ERROR) ? 0 : padRead(0, 0, &pad);
        if (rd) runner_on_pad_read(0, 0, rd, pad.btns);
        if (rd < 4) {
            if (pad_ready)
                render_menu(path, &listing, selected, swap, "Connect a controller to port 1.");
            pad_ready = false;
            previous = 0xffff;
            continue;
        }
        if (!pad_ready) render_menu(path, &listing, selected, swap, NULL);
        pad_ready = true;
        unsigned held = 0xffff ^ pad.btns;
        unsigned pressed = held & ~previous;
        previous = held;
        if (!pressed) continue;

        if (pressed & PAD_START) {
            free(listing.entries);
            scr_clear();
            return PICK_EXIT_OPL;
        }

        const char *message = NULL;
        if ((pressed & PAD_CIRCLE) && strlen(path) > root_length) {
            size_t parent = strrchr(path, '/') - path;
            if (parent < root_length) parent = root_length;
            memcpy(target, path, parent);
            target[parent] = '\0';
            if (list_folder(target, &listing) == 0) {
                strcpy(path, target);
                selected = 0;
            } else {
                message = "Could not open the parent folder.";
            }
        } else if (listing.count) {
            if ((pressed & PAD_UP) && selected) --selected;
            if ((pressed & PAD_DOWN) && selected + 1 < listing.count) ++selected;
            if (pressed & PAD_L1) selected = selected >= MENU_ROWS ? selected - MENU_ROWS : 0;
            if (pressed & PAD_R1) selected = selected + MENU_ROWS < listing.count
                                          ? selected + MENU_ROWS : listing.count - 1;
            const struct entry *entry = &listing.entries[selected];
            if (pressed & (PAD_CROSS | PAD_SQUARE)) {
                int needed = snprintf(target, sizeof target, "%s%s%s", path,
                                      strlen(path) == root_length ? "" : "/", entry->name);
                if (needed < 0 || (size_t)needed >= sizeof target) {
                    message = "This disc or folder path is too long.";
                } else if (entry->folder) {
                    struct listing sub = {0};
                    if (list_folder(target, &sub) == 0) {
                        char direct[DISC_PATH_SIZE];
                        if ((pressed & PAD_CROSS) &&
                            find_direct_folder_target(target, &sub, direct) &&
                            loadable_target(direct, default_dev)) {
                            free(sub.entries);
                            strcpy(first, direct);
                            break;
                        }
                        free(listing.entries);
                        listing = sub;
                        strcpy(path, target);
                        selected = 0;
                    } else {
                        message = "Could not open this folder.";
                    }
                } else if ((pressed & PAD_SQUARE) && !strcmp(target, swap)) {
                    swap[0] = '\0';
                } else if (!loadable_target(target, default_dev)) {
                    message = "Could not read a data track in this image.";
                } else if (pressed & PAD_CROSS) {
                    if (!strcmp(target, swap)) swap[0] = '\0';
                    strcpy(first, target);
                    break;
                } else if (!launch_args_is_m3u(target)) {
                    strcpy(swap, target);
                }
            }
        }
        render_menu(path, &listing, selected, swap, message);
    }
    free(listing.entries);
    scr_clear();
    return PICK_OK;
}
