/* Pack a device-free window captured by ee-replay.lua for the PS2. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    PAGE_SIZE = 4096,
    RAM_SIZE = 2u << 20,
    RAM_PAGES = RAM_SIZE / PAGE_SIZE,
    SPAD_SIZE = 1024,
    CPU_WORDS = 131,
    CPU_SIZE = CPU_WORDS * 4,
    TRACE_HEADER_SIZE = 24,
    TRACE_ENTRY_SIZE = 40,
    SCRATCH_BASE = 0x1F800000u,
};

static uint32_t read_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_u64_le(const uint8_t *p)
{
    return (uint64_t)read_u32_le(p) | ((uint64_t)read_u32_le(p + 4) << 32);
}

static void write_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

static uint8_t *read_exact(const char *dir, const char *name, size_t size)
{
    char path[4096];
    int n = snprintf(path, sizeof path, "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= sizeof path) {
        fprintf(stderr, "Path too long: %s/%s\n", dir, name);
        exit(1);
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "Cannot open %s\n", path);
        exit(1);
    }
    uint8_t *buf = malloc(size ? size : 1);
    if (!buf) {
        fprintf(stderr, "Out of memory\n");
        exit(1);
    }
    size_t got = fread(buf, 1, size, fp);
    int extra = fgetc(fp);
    fclose(fp);
    if (got != size || extra != EOF) {
        fprintf(stderr, "%s: expected %zu bytes, got %zu%s\n",
                name, size, got, extra != EOF ? "+" : "");
        free(buf);
        exit(1);
    }
    return buf;
}

static uint8_t *read_all(const char *dir, const char *name, size_t *out_size)
{
    char path[4096];
    int n = snprintf(path, sizeof path, "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= sizeof path) {
        fprintf(stderr, "Path too long: %s/%s\n", dir, name);
        exit(1);
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "Cannot open %s\n", path);
        exit(1);
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fprintf(stderr, "Cannot seek %s\n", path);
        exit(1);
    }
    long sz = ftell(fp);
    if (sz < 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fprintf(stderr, "Cannot size %s\n", path);
        exit(1);
    }
    uint8_t *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fprintf(stderr, "Out of memory\n");
        exit(1);
    }
    if (sz > 0 && fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        fprintf(stderr, "Short read on %s\n", path);
        exit(1);
    }
    buf[sz] = 0;
    fclose(fp);
    *out_size = (size_t)sz;
    return buf;
}

static int is_memory_op(uint32_t op)
{
    switch (op) {
    case 0x20: case 0x21: case 0x22: case 0x23:
    case 0x24: case 0x25: case 0x26:
    case 0x28: case 0x29: case 0x2A: case 0x2B: case 0x2E:
    case 0x32: case 0x3A:
        return 1;
    default:
        return 0;
    }
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "Usage: %s REDUX_RUN OUTPUT\n", argv[0]);
        return 2;
    }
    const char *run_dir = argv[1];
    const char *out_path = argv[2];

    size_t win_len = 0;
    uint8_t *win_text = read_all(run_dir, "window.txt", &win_len);
    unsigned long field = 0, start = 0, end = 0;
    if (sscanf((const char *)win_text, "%lu %lu %lu", &field, &start, &end) != 3) {
        fprintf(stderr, "Invalid window.txt\n");
        return 1;
    }
    free(win_text);

    char trace_name[64];
    snprintf(trace_name, sizeof trace_name, "trace-%05lu.bin", field);
    size_t trace_len = 0;
    uint8_t *trace = read_all(run_dir, trace_name, &trace_len);
    if (trace_len < TRACE_HEADER_SIZE) {
        fprintf(stderr, "Truncated trace header\n");
        return 1;
    }
    uint32_t version = read_u32_le(trace + 8);
    uint32_t entry_size = read_u32_le(trace + 12);
    uint64_t count = read_u64_le(trace + 16);
    if (memcmp(trace, "PCSXTRC\0", 8) != 0 || version != 2 || entry_size != TRACE_ENTRY_SIZE) {
        fprintf(stderr, "Replay requires a version 2 Redux CPU trace\n");
        return 1;
    }
    if ((uint64_t)trace_len != (uint64_t)TRACE_HEADER_SIZE + (uint64_t)entry_size * count ||
        !(start < end && end < count)) {
        fprintf(stderr, "Replay window is outside the complete field trace\n");
        return 1;
    }

    uint8_t *start_cpu = read_exact(run_dir, "window-start.cpu", CPU_SIZE);
    uint8_t *end_cpu = read_exact(run_dir, "window-end.cpu", CPU_SIZE);
    uint32_t a = read_u32_le(start_cpu);
    uint32_t b = read_u32_le(end_cpu);
    uint32_t trace_a = read_u32_le(trace + TRACE_HEADER_SIZE + (size_t)entry_size * start);
    uint32_t trace_b = read_u32_le(trace + TRACE_HEADER_SIZE + (size_t)entry_size * end);
    if (a != trace_a || b != trace_b) {
        fprintf(stderr, "Snapshot and trace PCs disagree\n");
        return 1;
    }

    uint8_t *start_ram = read_exact(run_dir, "window-start.ram", RAM_SIZE);
    uint8_t *end_ram = read_exact(run_dir, "window-end.ram", RAM_SIZE);
    uint8_t *spad = read_exact(run_dir, "window-start.spad", SPAD_SIZE);
    uint8_t *final_spad = read_exact(run_dir, "window-end.spad", SPAD_SIZE);

    uint8_t page_used[RAM_PAGES];
    memset(page_used, 0, sizeof page_used);
    for (unsigned p = 0; p < RAM_PAGES; ++p) {
        if (memcmp(start_ram + (size_t)p * PAGE_SIZE,
                   end_ram + (size_t)p * PAGE_SIZE, PAGE_SIZE) != 0)
            page_used[p] = 1;
    }

    unsigned long ram_ops = 0, scratch_ops = 0, gte_commands = 0;
    for (unsigned long idx = start; idx < end; ++idx) {
        const uint8_t *e = trace + TRACE_HEADER_SIZE + (size_t)entry_size * idx;
        uint32_t pc = read_u32_le(e);
        uint32_t insn = read_u32_le(e + 4);
        uint32_t rs = read_u32_le(e + 8);
        if (pc == b) {
            fprintf(stderr, "The replay would stop on an earlier visit to %08x\n", b);
            return 1;
        }
        uint32_t physical = pc & 0x1FFFFFFFu;
        if (physical >= 4u * RAM_SIZE) {
            fprintf(stderr, "Code outside RAM at %08x\n", pc);
            return 1;
        }
        page_used[(physical % RAM_SIZE) / PAGE_SIZE] = 1;
        uint32_t op = insn >> 26;
        if (op == 0x12u && (insn & (1u << 25)))
            ++gte_commands;
        if (!is_memory_op(op))
            continue;
        int32_t disp = (int32_t)(int16_t)(insn & 0xFFFFu);
        uint32_t addr = (uint32_t)((int64_t)rs + disp) & 0x1FFFFFFFu;
        if (addr < 4u * RAM_SIZE) {
            page_used[(addr % RAM_SIZE) / PAGE_SIZE] = 1;
            ++ram_ops;
        } else if (addr >= SCRATCH_BASE && addr < SCRATCH_BASE + SPAD_SIZE) {
            ++scratch_ops;
        } else {
            fprintf(stderr, "Device access at %08x to %08x\n", pc, addr);
            return 1;
        }
    }

    uint8_t *normalized_end = calloc(1, RAM_SIZE);
    if (!normalized_end) {
        fprintf(stderr, "Out of memory\n");
        return 1;
    }
    uint32_t page_count = 0;
    for (unsigned p = 0; p < RAM_PAGES; ++p) {
        if (page_used[p]) {
            memcpy(normalized_end + (size_t)p * PAGE_SIZE,
                   end_ram + (size_t)p * PAGE_SIZE, PAGE_SIZE);
            ++page_count;
        }
    }

    uint8_t header[24];
    memcpy(header, "EERPL001", 8);
    write_u32_le(header + 8, (uint32_t)(end - start));
    write_u32_le(header + 12, page_count);
    write_u32_le(header + 16, crc32_ieee(normalized_end, RAM_SIZE));
    write_u32_le(header + 20, crc32_ieee(final_spad, SPAD_SIZE));

    FILE *out = fopen(out_path, "wb");
    if (!out) {
        fprintf(stderr, "Cannot open output %s\n", out_path);
        return 1;
    }
    if (fwrite(header, 1, sizeof header, out) != sizeof header ||
        fwrite(start_cpu, 1, CPU_SIZE, out) != CPU_SIZE ||
        fwrite(end_cpu, 1, CPU_SIZE, out) != CPU_SIZE ||
        fwrite(spad, 1, SPAD_SIZE, out) != SPAD_SIZE) {
        fprintf(stderr, "Write failed\n");
        return 1;
    }
    for (unsigned p = 0; p < RAM_PAGES; ++p) {
        if (!page_used[p]) continue;
        uint8_t off[4];
        write_u32_le(off, (uint32_t)(p * PAGE_SIZE));
        if (fwrite(off, 1, 4, out) != 4 ||
            fwrite(start_ram + (size_t)p * PAGE_SIZE, 1, PAGE_SIZE, out) != PAGE_SIZE) {
            fprintf(stderr, "Write failed\n");
            return 1;
        }
    }
    long out_bytes = ftell(out);
    if (fclose(out) != 0) {
        fprintf(stderr, "Close failed\n");
        return 1;
    }

    printf("{\"field\": %lu, \"first_pc\": \"%08x\", \"end_pc\": \"%08x\", "
           "\"instructions\": %lu, \"pages\": %u, \"ram_ops\": %lu, "
           "\"scratch_ops\": %lu, \"gte_commands\": %lu, \"bytes\": %ld}\n",
           field, a, b, end - start, page_count, ram_ops, scratch_ops, gte_commands, out_bytes);

    free(normalized_end);
    free(final_spad);
    free(spad);
    free(end_ram);
    free(start_ram);
    free(end_cpu);
    free(start_cpu);
    free(trace);
    return 0;
}
