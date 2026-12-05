/*
 * EmotionPSX – ISO Image Backend
 * Opens cooked ISO, raw BIN, and multi-track BIN/CUE discs.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "iso_image.h"
#include "ee-profile.h"
#include "runner-hooks.h"

#ifdef EE_GAME_RUNNER
#include "launch-config.h"
#endif
#if defined(EE_GAME_RUNNER) && !GAME_HOST
#include <kernel.h>
#endif

enum { MAX_TRACKS = 99, MAX_INDEX = 99, MAX_CUE_LBA = 100 * 60 * 75 - 150 };
enum track_format { MODE1_COOKED, MODE1_RAW, MODE2_RAW, AUDIO };

struct disc_track {
    off_t file_offset;
    uint32_t first, stored, data_end, end;
    uint32_t index[MAX_INDEX + 1]; /* Stored as LBA + 1. Zero means absent. */
    enum track_format format;
    unsigned file, last_index;
    uint32_t pregap, postgap;
};

struct cue_image {
    struct disc_track tracks[MAX_TRACKS];
    char paths[MAX_TRACKS][512];
    unsigned track_count, file_count;
    uint8_t big_endian[MAX_TRACKS];
};

static struct {
    int fd;
    unsigned current_file, current_track;
    off_t next_read_offset;
    uint32_t sectors;
    struct cue_image *cue;
    struct disc_track plain;
} disc = { .fd = -1 };

enum { READ_AHEAD_SECTORS = 16 };
struct read_window_buffer {
    uint32_t first, count;
    uint8_t data[READ_AHEAD_SECTORS * RAW_SECTOR_SIZE] __attribute__((aligned(64)));
};
static struct read_window_buffer first_buffer;
static struct read_window_buffer *cached = &first_buffer;
static uint32_t previous_lba;

static unsigned sector_size(const struct disc_track *track)
{
    return track->format == MODE1_COOKED ? ISO_SECTOR_SIZE : RAW_SECTOR_SIZE;
}

static int read_at(int fd, off_t *next_offset, off_t offset, uint8_t *buf, unsigned bytes)
{
    /* Seeking on the PS2 crosses the IOP filesystem boundary. A complete
     * sequential window already leaves this descriptor at the next byte. */
    if (*next_offset != offset && lseek(fd, offset, SEEK_SET) < 0) {
        *next_offset = -1;
        return -1;
    }
    unsigned done = 0;
    while (done < bytes) {
        ssize_t got = read(fd, buf + done, bytes - done);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) {
            *next_offset = -1;
            return -1;
        }
        done += (unsigned)got;
    }
    *next_offset = offset + done;
    return 0;
}

#if defined(EE_GAME_RUNNER) && !GAME_HOST
static struct read_window_buffer second_buffer;
static struct read_window_buffer *next_window = &second_buffer;
static unsigned char reader_stack[16384] __attribute__((aligned(64)));
static int work_sema = -1, done_sema = -1, unavailable, pending;
unsigned iso_prefetch_issued, iso_prefetch_used, iso_prefetch_failed;
static off_t job_offset;
static unsigned job_bytes;

/* Only the worker uses the disc descriptor while a request is pending.
 * The foreground may copy the current bank and must join before a miss,
 * a descriptor change, or closing the disc. */
static void reader_thread(void *arg)
{
    (void)arg;
    for (;;) {
        WaitSema(work_sema);
        if (read_at(disc.fd, &disc.next_read_offset, job_offset, next_window->data, job_bytes))
            next_window->count = 0;
        SignalSema(done_sema);
    }
}

static int start_reader(void)
{
    if (work_sema >= 0) return 1;
    if (unavailable) return 0;
    ee_thread_status_t caller;
    if (ReferThreadStatus(GetThreadId(), &caller) >= 0) {
        ee_sema_t sema = {.init_count = 0, .max_count = 1};
        work_sema = CreateSema(&sema);
        done_sema = CreateSema(&sema);
        if (work_sema >= 0 && done_sema >= 0) {
            /* Run through request submission, then let the guest execute
             * while the worker sleeps on the filesystem RPC. */
            ee_thread_t thread = {.func = reader_thread, .stack = reader_stack,
                .stack_size = sizeof reader_stack, .gp_reg = &_gp,
                .initial_priority = caller.current_priority > 1 ? caller.current_priority - 1 : 1};
            int tid = CreateThread(&thread);
            if (tid >= 0) {
                if (StartThread(tid, NULL) >= 0) return 1;
                DeleteThread(tid);
            }
        }
    }
    if (work_sema >= 0) DeleteSema(work_sema);
    if (done_sema >= 0) DeleteSema(done_sema);
    work_sema = done_sema = -1;
    unavailable = 1;
    return 0;
}

static void finish_prefetch(void)
{
    if (pending) {
        WaitSema(done_sema);
        if (!next_window->count) ++iso_prefetch_failed;
        pending = 0;
    }
}
#endif

int ISO_HasDiscExtension(const char *path)
{
    size_t length = strlen(path);
    if (length < 4) return 0;
    const char *ext = path + length - 4;
    return !strcasecmp(ext, ".iso") || !strcasecmp(ext, ".bin") || !strcasecmp(ext, ".cue");
}

int ISO_Open(const char *path)
{
    const size_t length = strlen(path);
    if (length >= 4 && !strcasecmp(path + length - 4, ".cue"))
        return ISO_OpenCue(path);

    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || st.st_size < ISO_SECTOR_SIZE) {
        close(fd);
        return -1;
    }
    off_t next_offset = 0;
    enum track_format format = MODE1_COOKED;
    if (st.st_size % RAW_SECTOR_SIZE == 0) {
        static const uint8_t sync[12] = {
            0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0
        };
        uint8_t header[64] __attribute__((aligned(64)));
        if (read_at(fd, &next_offset, 0, header, sizeof header)) {
            close(fd);
            return -1;
        }
        if (!memcmp(header, sync, sizeof sync))
            format = header[15] == 2 ? MODE2_RAW : MODE1_RAW;
    }

    const uint64_t sectors = st.st_size / (format == MODE1_COOKED ? ISO_SECTOR_SIZE : RAW_SECTOR_SIZE);
    if (!sectors || sectors > UINT32_MAX) {
        close(fd);
        return -1;
    }

    ISO_Close();
    disc.fd = fd;
    disc.next_read_offset = next_offset;
    disc.plain.format = format;
    disc.plain.index[1] = 1;
    disc.plain.last_index = 1;
    disc.sectors = sectors;
    disc.plain.data_end = disc.plain.end = disc.sectors;
    printf("[ISO] Mounted %s (%" PRIu32 " sectors)\n", path, disc.sectors);
    return 0;
}

static const struct disc_track *track_at(uint32_t lba)
{
    if (lba >= disc.sectors) return NULL;
    if (!disc.cue) return &disc.plain;
    const struct disc_track *tracks = disc.cue->tracks;
    const struct disc_track *current = tracks + disc.current_track;
    if (lba >= current->first && lba < current->end) return current;
    unsigned lo = 0, hi = disc.cue->track_count;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (lba >= tracks[mid].end) lo = mid + 1;
        else hi = mid;
    }
    disc.current_track = lo;
    return tracks + lo;
}

static int cue_file(const struct disc_track *track)
{
    if (!disc.cue || (disc.fd >= 0 && track->file == disc.current_file))
        return disc.fd;
    if (disc.fd >= 0) close(disc.fd);
    disc.fd = open(disc.cue->paths[track->file], O_RDONLY);
    disc.current_file = track->file;
    disc.next_read_offset = 0;
    return disc.fd;
}

#if defined(EE_GAME_RUNNER) && !GAME_HOST
static void queue_next_window(const struct disc_track *track, unsigned size)
{
    uint32_t start = cached->first + cached->count;
    if (pending || start >= track->data_end ||
        (next_window->count && next_window->first == start) || !start_reader()) return;
    /* A cached hit may follow a one-sector read from another CUE file.
     * Open the file owning this window before handing its offset to the worker. */
    if (cue_file(track) < 0) return;
    unsigned count = track->data_end - start;
    if (count > READ_AHEAD_SECTORS) count = READ_AHEAD_SECTORS;
    next_window->first = start;
    next_window->count = count;
    job_offset = track->file_offset + (off_t)(start - track->stored) * size;
    job_bytes = count * size;
    pending = SignalSema(work_sema) >= 0;
    if (pending) ++iso_prefetch_issued;
    else next_window->count = 0;
}
#endif

static int read_window(const struct disc_track *track, uint32_t lba, uint8_t *buf,
                       unsigned data_offset, unsigned bytes)
{
    if (!track) return -1;
    if (lba < track->stored || lba >= track->data_end) {
        memset(buf, 0, bytes);
        return 0;
    }
    const unsigned size = sector_size(track);
    const off_t offset = track->file_offset + (off_t)(lba - track->stored) * size;
    const uint32_t previous = previous_lba;
    previous_lba = lba;
#if defined(EE_GAME_RUNNER) && !GAME_HOST
    if (lba - cached->first >= cached->count) {
        finish_prefetch();
        if (lba - next_window->first < next_window->count) {
            struct read_window_buffer *old = cached;
            cached = next_window;
            next_window = old;
            ++iso_prefetch_used;
        }
    }
#endif
    if (lba - cached->first < cached->count) {
#if defined(EE_GAME_RUNNER) && !GAME_HOST
        if (lba == cached->first + 1 && previous == cached->first)
            queue_next_window(track, size);
#endif
        memcpy(buf, cached->data + (lba - cached->first) * size + data_offset, bytes);
        return 0;
    }
    const int fd = cue_file(track);
    if (fd < 0) return -1;
    if (lba && previous == lba - 1) {
        unsigned sectors = track->data_end - lba;
        if (sectors > READ_AHEAD_SECTORS) sectors = READ_AHEAD_SECTORS;
        cached->count = 0;
        if (!read_at(fd, &disc.next_read_offset, offset, cached->data, sectors * size)) {
            cached->first = lba;
            cached->count = sectors;
            memcpy(buf, cached->data + data_offset, bytes);
            return 0;
        }
    }
    return read_at(fd, &disc.next_read_offset, offset + data_offset, buf, bytes);
}

int ISO_ReadSector(uint32_t lba, uint8_t *buf)
{
    int prev = runner_on_iso_sector_begin();
    enum cost scope = profile_switch(COST_HDD);
    int status = -1;
    const struct disc_track *track = track_at(lba);
    if (track && track->format != AUDIO) {
        unsigned offset = track->format == MODE2_RAW ? RAW_DATA_OFFSET :
                          track->format == MODE1_RAW ? RAW_MODE1_OFFSET : 0;
        status = read_window(track, lba, buf, offset, ISO_SECTOR_SIZE);
    }
    profile_switch(scope);
    runner_on_iso_sector_end(prev, lba, buf, status);
    return status;
}

int ISO_ReadRawData(uint32_t lba, uint8_t *buf)
{
    runner_on_iso_raw_begin();
    enum cost scope = profile_switch(COST_HDD);
    int status = -1;
    const struct disc_track *track = track_at(lba);
    if (track && track->format != MODE1_COOKED && track->format != AUDIO)
        status = read_window(track, lba, buf, 12, RAW_SECTOR_SIZE - 12);
    profile_switch(scope);
    runner_on_iso_raw_end(lba, buf, status);
    return status;
}

int ISO_ReadAudio(uint32_t lba, int16_t samples[CDDA_SECTOR_FRAMES * 2])
{
    const struct disc_track *track = track_at(lba);
    if (!track || track->format != AUDIO) return -1;
    uint8_t *bytes = (uint8_t *)samples;
    if (read_window(track, lba, bytes, 0, RAW_SECTOR_SIZE)) return -1;
    unsigned low = disc.cue->big_endian[track->file];
    for (unsigned i = 0; i < CDDA_SECTOR_FRAMES * 2; ++i) {
        uint16_t sample = bytes[i * 2 + low] | (bytes[i * 2 + (low ^ 1)] << 8);
        samples[i] = (int16_t)sample;
    }
    return 0;
}

unsigned ISO_GetTrackCount(void)
{
    return disc.cue ? disc.cue->track_count : disc.sectors != 0;
}

int ISO_GetTrackStart(unsigned track, uint32_t *lba)
{
    if (!track || track > ISO_GetTrackCount()) return -1;
    *lba = disc.cue ? disc.cue->tracks[track - 1].index[1] - 1 : 0;
    return 0;
}

int ISO_GetPosition(uint32_t lba, struct ISOPosition *position)
{
    const struct disc_track *track = track_at(lba);
    if (!track) return -1;
    unsigned index = 0;
    for (unsigned i = 1; i <= track->last_index && track->index[i] <= lba + 1; ++i)
        if (track->index[i]) index = i;
    *position = (struct ISOPosition){
        .track_start = track->index[1] - 1,
        .track = disc.cue ? (unsigned)(track - disc.cue->tracks) + 1 : 1,
        .index = index,
        .audio = track->format == AUDIO,
    };
    return 0;
}

/* CUE tokenization is line-based. Quoted filenames can contain whitespace. */
static char *cue_token(char **cursor)
{
    char *head = *cursor;
    while (isspace((unsigned char)*head)) ++head;
    if (!*head || *head == ';') return NULL;
    char *tail;
    if (*head == '"') {
        ++head;
        tail = strchr(head, '"');
        if (!tail || (tail[1] && !isspace((unsigned char)tail[1]))) return NULL;
    } else {
        tail = head;
        while (*tail && !isspace((unsigned char)*tail)) ++tail;
    }
    *cursor = *tail ? tail + 1 : tail;
    *tail = '\0';
    return head;
}

static int cue_frames(const char *token, uint32_t *frames)
{
    unsigned mm, ss, ff;
    char junk;
    if (!token || sscanf(token, "%2u:%2u:%2u%c", &mm, &ss, &ff, &junk) != 3 ||
        mm > 99 || ss > 59 || ff > 74)
        return -1;
    *frames = (mm * 60 + ss) * 75 + ff;
    return 0;
}

static int cue_number(const char *token, unsigned *number)
{
    char junk;
    return token && sscanf(token, "%2u%c", number, &junk) == 1 && *number <= 99 ? 0 : -1;
}

static int cue_resolve(const char *cue_path, char *name, char dest[512])
{
    for (char *c = name; *c; ++c)
        if (*c == '\\') *c = '/';
    if (!*name || *name == '/' || strchr(name, ':')) return -1;
    const char *slash = strrchr(cue_path, '/');
    const char *device = strchr(cue_path, ':');
    size_t prefix = slash ? (size_t)(slash - cue_path + 1) :
                    device ? (size_t)(device - cue_path + 1) : 0;
    if (prefix + strlen(name) >= 512) return -1;
    memcpy(dest, cue_path, prefix);
    strcpy(dest + prefix, name);
    return 0;
}

static int cue_parse(FILE *fp, const char *cue_path, struct cue_image *cue, unsigned *line)
{
    char buffer[1024];
    struct disc_track *track = NULL;
    while (fgets(buffer, sizeof buffer, fp)) {
        ++*line;
        if (!strchr(buffer, '\n') && !feof(fp)) return -1;
        char *cursor = buffer;
        if (*line == 1 && !strncmp(cursor, "\xef\xbb\xbf", 3)) cursor += 3;
        const char *key = cue_token(&cursor);
        if (!key) continue;
        if (!strcasecmp(key, "FILE")) {
            char *name = cue_token(&cursor);
            const char *type = cue_token(&cursor);
            if (!name || !type || cue->file_count == MAX_TRACKS ||
                (cue->file_count && !track) ||
                (strcasecmp(type, "BINARY") && strcasecmp(type, "MOTOROLA")) ||
                cue_resolve(cue_path, name, cue->paths[cue->file_count])) return -1;
            cue->big_endian[cue->file_count++] = !strcasecmp(type, "MOTOROLA");
            track = NULL;
        } else if (!strcasecmp(key, "TRACK")) {
            unsigned number;
            if (cue_number(cue_token(&cursor), &number)) return -1;
            const char *mode = cue_token(&cursor);
            if (!cue->file_count || !mode || number != cue->track_count + 1) return -1;
            track = &cue->tracks[cue->track_count++];
            track->file = cue->file_count - 1;
            if (!strcasecmp(mode, "AUDIO")) track->format = AUDIO;
            else if (!strcasecmp(mode, "MODE1/2048")) track->format = MODE1_COOKED;
            else if (!strcasecmp(mode, "MODE1/2352")) track->format = MODE1_RAW;
            else if (!strcasecmp(mode, "MODE2/2352")) track->format = MODE2_RAW;
            else return -1;
        } else if (!strcasecmp(key, "INDEX")) {
            unsigned index;
            uint32_t frames;
            if (!track || cue_number(cue_token(&cursor), &index) ||
                cue_frames(cue_token(&cursor), &frames) || track->index[index] ||
                index < track->last_index ||
                (track->index[track->last_index] > frames + 1)) return -1;
            track->index[index] = frames + 1;
            track->last_index = index;
        } else if (!strcasecmp(key, "PREGAP") || !strcasecmp(key, "POSTGAP")) {
            uint32_t frames;
            if (!track || cue_frames(cue_token(&cursor), &frames)) return -1;
            if (!strcasecmp(key, "PREGAP")) track->pregap = frames;
            else track->postgap = frames;
        }
    }
    return ferror(fp) || !track ? -1 : 0;
}

static uint32_t track_file_start(const struct disc_track *track)
{
    return (track->index[0] ? track->index[0] : track->index[1]) - 1;
}

static int cue_layout(struct cue_image *cue, uint32_t *total)
{
    off_t bytes = 0, file_offset = 0;
    uint32_t end = 0;
    for (unsigned i = 0; i < cue->track_count; ++i) {
        struct disc_track *track = &cue->tracks[i];
        if (!track->index[1]) return -1;
        const unsigned size = sector_size(track);
        const uint32_t start = track_file_start(track);
        if (!i || track[-1].file != track->file) {
            /* Open one image at a time, even for a disc with 99 separate BINs. */
            int fd = open(cue->paths[track->file], O_RDONLY);
            if (fd < 0) return -1;
            struct stat st;
            int rc = fstat(fd, &st);
            close(fd);
            if (rc || st.st_size <= 0) return -1;
            bytes = st.st_size;
            file_offset = (off_t)start * size;
        }
        if (file_offset >= bytes) return -1;
        uint64_t available = (uint64_t)(bytes - file_offset) / size;
        if (i + 1 < cue->track_count && track[1].file == track->file) {
            if (!track[1].index[1]) return -1;
            uint32_t next = track_file_start(track + 1);
            if (next <= start || next - start > available) return -1;
            available = next - start;
        } else if ((bytes - file_offset) % size) {
            return -1;
        }
        if (track->index[track->last_index] - 1 - start >= available) return -1;
        const uint32_t skip = i == 0 ? track->index[1] - 1 - start : 0;
        const uint32_t stored = end + (i ? track->pregap : 0);
        const uint64_t next_end = (uint64_t)stored + available - skip + track->postgap;
        if (next_end > MAX_CUE_LBA) return -1;
        track->file_offset = file_offset + (off_t)skip * size;
        track->first = end;
        track->stored = stored;
        track->data_end = stored + available - skip;
        track->end = end = (uint32_t)next_end;
        for (unsigned j = 1; j <= track->last_index; ++j)
            if (track->index[j]) track->index[j] = stored + (track->index[j] - start - skip);
        file_offset += (off_t)available * size;
    }
    *total = end;
    return 0;
}

int ISO_OpenCue(const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    struct cue_image *cue = calloc(1, sizeof *cue);
    unsigned line = 0;
    int status = cue ? cue_parse(fp, path, cue, &line) : -1;
    if (fclose(fp)) status = -1;
    uint32_t sectors;
    if (status || cue_layout(cue, &sectors)) {
        printf("[ISO] Invalid or unsupported CUE %s (through line %u)\n", path, line);
        free(cue);
        return -1;
    }
    ISO_Close();
    disc.cue = cue;
    disc.sectors = sectors;
    printf("[ISO] Mounted %s (%u tracks, %" PRIu32 " sectors)\n", path, cue->track_count, sectors);
    return 0;
}

int ISO_IsLoaded(void)
{
    return disc.sectors != 0;
}

uint32_t ISO_GetSectorCount(void)
{
    return disc.sectors;
}

void ISO_Close(void)
{
#if defined(EE_GAME_RUNNER) && !GAME_HOST
    finish_prefetch();
    next_window->count = 0;
#endif
    if (disc.fd >= 0) close(disc.fd);
    free(disc.cue);
    memset(&disc, 0, sizeof disc);
    disc.fd = -1;
    cached->count = 0;
    previous_lba = UINT32_MAX;
}
