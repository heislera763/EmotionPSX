#include <kernel.h>
#include <stdlib.h>
#include <string.h>
#include "fastmem.h"
#include "store-window.h"

enum { ENTRY_COUNT = 48, RAM_MIRRORS = 4, FLAT_MAPS = RAM_MIRRORS + 2,
       GLOBAL = 1, VALID = 2, DIRTY = 4, CACHED = 3 << 3 };

struct entry {
    uint32_t mask, hi, lo[2];
};

static struct entry saved[ENTRY_COUNT];
static int previous_wired = -1;
enum { COMBINED_STORES = 12 };
static int displaced[FLAT_MAPS + COMBINED_STORES];
static unsigned installed_count;

_Static_assert((STORE_WINDOW_BASE & (4 * GUEST_RAM_BYTES - 1)) == 3 * GUEST_RAM_BYTES,
               "The store window must fold all four RAM aliases");
_Static_assert((READ_STORE_WINDOW_BASE & (4 * GUEST_RAM_BYTES - 1)) == 3 * GUEST_RAM_BYTES,
               "The combined store window must fold all four RAM aliases");


static struct entry read_entry(unsigned index)
{
    set_mips_cop_reg(0, COP0_REG_Index, index);
    EE_SYNCP();
    __asm__ volatile("tlbr" ::: "memory");
    EE_SYNCP();
    return (struct entry){
        get_mips_cop_reg(0, COP0_REG_PageMask), get_mips_cop_reg(0, COP0_REG_EntryHi),
        {get_mips_cop_reg(0, COP0_REG_EntryLo0), get_mips_cop_reg(0, COP0_REG_EntryLo1)}
    };
}

static void write_entry(unsigned index, struct entry entry)
{
    set_mips_cop_reg(0, COP0_REG_Index, index);
    set_mips_cop_reg(0, COP0_REG_PageMask, entry.mask);
    set_mips_cop_reg(0, COP0_REG_EntryHi, entry.hi);
    set_mips_cop_reg(0, COP0_REG_EntryLo0, entry.lo[0]);
    set_mips_cop_reg(0, COP0_REG_EntryLo1, entry.lo[1]);
    EE_SYNCP();
    __asm__ volatile("tlbwi" ::: "memory");
    EE_SYNCP();
}

static void clear_entry(unsigned index)
{
    write_entry(index, (struct entry){.hi = 0x60000000u + index * 0x2000u});
}

static int occupied(struct entry entry)
{
    return (entry.lo[0] | entry.lo[1]) & VALID;
}

static struct entry mapping(uint32_t address, const void *buffer, unsigned size, unsigned flags)
{
    uint32_t pfn = ((uintptr_t)buffer & 0x1fffffffu) >> 6;
    return (struct entry){(size - 0x1000u) << 1, address,
                          {pfn | flags, (pfn + (size >> 6)) | flags}};
}

static void leave_kernel(uint32_t entry_hi, uint32_t previous_mode, int irq)
{
    set_mips_cop_reg(0, COP0_REG_EntryHi, entry_hi);
    ee_set_opmode(previous_mode & 0x18);
    if (irq) EIntr();
}

static int install_entries(const struct entry *maps, unsigned mapped, unsigned count,
                           uint32_t store_base)
{
    if (previous_wired >= 0 || count > sizeof displaced / sizeof *displaced) return -1;
    int irq = DIntr();
    uint32_t mode = ee_get_opmode() << 3;
    ee_kmode_enter();
    uint32_t entry_hi = get_mips_cop_reg(0, COP0_REG_EntryHi);
    unsigned wired = get_mips_cop_reg(0, COP0_REG_Wired);
    if (wired + count >= ENTRY_COUNT) goto unavailable;
    for (unsigned i = 0; i < ENTRY_COUNT; ++i) {
        saved[i] = read_entry(i);
        unsigned span_mask = (saved[i].mask & 0x01ffe000u) | 0x1fffu;
        unsigned base = saved[i].hi & ~span_mask;
        if ((base >= GUEST_WINDOW && base < GUEST_WINDOW + 0x20000000u) ||
            (store_base && base < store_base + GUEST_RAM_BYTES && (base | span_mask) >= store_base))
            goto unavailable;
    }
    unsigned spare = wired + count;
    for (unsigned i = 0; i < count; ++i) {
        displaced[i] = -1;
        if (!occupied(saved[wired + i])) continue;
        while (spare < ENTRY_COUNT && occupied(saved[spare])) ++spare;
        if (spare == ENTRY_COUNT) goto unavailable;
        displaced[i] = spare++;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (displaced[i] >= 0) {
            clear_entry(wired + i);
            write_entry(displaced[i], saved[wired + i]);
        }
        if (i < mapped) write_entry(wired + i, maps[i]);
        else clear_entry(wired + i);
    }
    set_mips_cop_reg(0, COP0_REG_Wired, wired + count);
    previous_wired = wired;
    installed_count = count;
    leave_kernel(entry_hi, mode, irq);
    return (int)wired;

unavailable:
    leave_kernel(entry_hi, mode, irq);
    return -2;
}

static int prepare_flat_maps(void *ram, void *scratch, void *bios, struct entry maps[FLAT_MAPS])
{
    if (!ram || !scratch || !bios ||
        ((uintptr_t)ram & 0xfffff) || ((uintptr_t)scratch & 0xfff) || ((uintptr_t)bios & 0x3ffff))
        return -1;
    for (unsigned i = 0; i < RAM_MIRRORS; ++i)
        maps[i] = mapping(GUEST_WINDOW + i * GUEST_RAM_BYTES, ram, 0x100000, CACHED | DIRTY | VALID | GLOBAL);
    maps[4] = mapping(GUEST_WINDOW + GUEST_SCRATCH, scratch, 0x1000, CACHED | DIRTY | VALID | GLOBAL);
    maps[4].lo[1] = GLOBAL;
    maps[5] = mapping(GUEST_WINDOW + GUEST_BIOS, bios, 0x40000, CACHED | VALID | GLOBAL);
    return 0;
}

int fastmem_install(void *ram, void *scratch, void *bios)
{
    struct entry maps[FLAT_MAPS];
    if (prepare_flat_maps(ram, scratch, bios, maps) < 0)
        return -1;
    return install_entries(maps, FLAT_MAPS, FLAT_MAPS, 0);
}

int fastmem_set_ram_writable(unsigned half, int writable)
{
    if (installed_count != FLAT_MAPS || half >= 2) return -1;
    int irq = DIntr();
    uint32_t mode = ee_get_opmode() << 3;
    ee_kmode_enter();
    uint32_t entry_hi = get_mips_cop_reg(0, COP0_REG_EntryHi);
    for (unsigned i = 0; i < RAM_MIRRORS; ++i) {
        unsigned index = previous_wired + i;
        struct entry entry = read_entry(index);
        entry.lo[half] = (entry.lo[half] & ~DIRTY) | (writable ? DIRTY : 0);
        write_entry(index, entry);
    }
    leave_kernel(entry_hi, mode, irq);
    return 0;
}

void fastmem_remove(void)
{
    if (previous_wired < 0) return;
    int irq = DIntr();
    uint32_t mode = ee_get_opmode() << 3;
    ee_kmode_enter();
    uint32_t entry_hi = get_mips_cop_reg(0, COP0_REG_EntryHi);
    for (unsigned i = 0; i < installed_count; ++i) {
        if (displaced[i] >= 0) write_entry(displaced[i], saved[displaced[i]]);
        write_entry(previous_wired + i, saved[previous_wired + i]);
    }
    set_mips_cop_reg(0, COP0_REG_Wired, previous_wired);
    previous_wired = -1;
    installed_count = 0;
    leave_kernel(entry_hi, mode, irq);
}

enum { TLB_LOAD = 2, TLB_STORE = 3 };

int jit_load_window_active;
int jit_load_window_bios_mapped;
volatile uint32_t jit_load_window_faults;
uint32_t ee_mmio_load_scratch;
uint32_t gpu_stat __attribute__((weak));
uint64_t jit_chain_origin_cycle __attribute__((aligned(8)));
uint64_t timer1_fast_safe_until __attribute__((aligned(8)));
uint32_t timer1_fast_val;
uint64_t timer2_mode_fast_safe_until __attribute__((aligned(8)));
uint32_t timer2_mode_fast_val;
uint16_t *jit_load_window_fixups;
void *jit_load_window_previous;
const void *jit_load_window_code;
extern void jit_load_window_refill(void);

uint32_t store_window_base;
uint32_t store_window_first;
uint32_t store_window_next;
uint32_t store_window_slot_mask;
uint32_t store_window_pfn;
volatile uint32_t store_window_refills;
uint8_t store_window_dirty[GUEST_RAM_BYTES / 8192];
uint8_t store_window_clean_32k[GUEST_RAM_BYTES / 32768];
uint8_t store_window_clean_128k[GUEST_RAM_BYTES / 131072];
uint8_t store_window_clean_512k[GUEST_RAM_BYTES / 524288];
void *store_window_previous;
extern void store_window_refill(void);
static unsigned store_slots;
static int store_large_pages;

static void store_window_reset_clean(int enable_large)
{
    uint8_t fill = enable_large ? 1 : 0;
    memset(store_window_clean_32k, fill, sizeof store_window_clean_32k);
    memset(store_window_clean_128k, fill, sizeof store_window_clean_128k);
    memset(store_window_clean_512k, fill, sizeof store_window_clean_512k);
}

static void store_window_update_clean(unsigned page)
{
    if (!store_large_pages) return;
    unsigned idx32 = page >> 3;
    unsigned b = idx32 << 2;
    uint8_t c32 = (store_window_dirty[b] == 3 && store_window_dirty[b + 1] == 3 &&
                   store_window_dirty[b + 2] == 3 && store_window_dirty[b + 3] == 3) ? 1 : 0;
    store_window_clean_32k[idx32] = c32;

    unsigned idx128 = page >> 5;
    b = idx128 << 2;
    uint8_t c128 = (store_window_clean_32k[b] && store_window_clean_32k[b + 1] &&
                    store_window_clean_32k[b + 2] && store_window_clean_32k[b + 3]) ? 1 : 0;
    store_window_clean_128k[idx128] = c128;

    unsigned idx512 = page >> 7;
    b = idx512 << 2;
    uint8_t c512 = (store_window_clean_128k[b] && store_window_clean_128k[b + 1] &&
                    store_window_clean_128k[b + 2] && store_window_clean_128k[b + 3]) ? 1 : 0;
    store_window_clean_512k[idx512] = c512;
}

enum { FIXUP_COUNT = (1u << JIT_LOAD_OFFSET_BITS) / 4 };
_Static_assert(STORE_WINDOW_SLOTS <= sizeof displaced / sizeof *displaced,
               "Standalone store ring must fit the saved layout");

void jit_load_window_reset(const void *code)
{
    jit_load_window_code = code;
    if (jit_load_window_fixups)
        memset(jit_load_window_fixups, 0, FIXUP_COUNT * sizeof *jit_load_window_fixups);
}

static int install_read_window(void *ram, void *scratch, void *bios, unsigned *mapped)
{
    struct entry maps[FLAT_MAPS];
    if (prepare_flat_maps(ram, scratch, bios, maps) < 0)
        return -1;
    jit_load_window_previous = GetExceptionHandler(TLB_LOAD);
    if (!jit_load_window_previous)
        return -1;
    jit_load_window_fixups = calloc(FIXUP_COUNT, sizeof *jit_load_window_fixups);
    if (!jit_load_window_fixups)
        return -1;

    for (unsigned i = 0; i < FLAT_MAPS; ++i) {
        maps[i].lo[0] &= ~DIRTY;
        maps[i].lo[1] &= ~DIRTY;
    }
    /* Keep every live launcher translation. On a 1 MiB-aligned RAM build,
     * five entries cover the four mirrors and scratchpad. The sixth maps
     * BIOS data; a missing BIOS page uses the ordinary guarded bus load. */
    /* Claim as many free TLB store slots as the console allows, preferring
     * at least 4 store slots over mapping BIOS (BIOS reads are rare in-game,
     * whereas 3 store slots heavily thrash RAM writes). */
    static const struct { unsigned reads, min_stores; } tiers[] = {
        { FLAT_MAPS,     4 },
        { FLAT_MAPS - 1, 4 },
        { FLAT_MAPS,     2 },
        { FLAT_MAPS - 1, 2 },
    };
    for (unsigned t = 0; t < sizeof tiers / sizeof *tiers; ++t) {
        unsigned reads = tiers[t].reads;
        for (unsigned stores = COMBINED_STORES; stores >= tiers[t].min_stores; --stores) {
            int wired = install_entries(maps, reads, reads + stores, READ_STORE_WINDOW_BASE);
            if (wired < 0) continue;
            SetVTLBRefillHandler(TLB_LOAD, jit_load_window_refill);
            if (GetExceptionHandler(TLB_LOAD) == (void *)jit_load_window_refill) {
                *mapped = reads;
                return wired;
            }
            SetVTLBRefillHandler(TLB_LOAD, jit_load_window_previous);
            fastmem_remove();
            goto fail;
        }
    }
fail:
    free(jit_load_window_fixups);
    jit_load_window_fixups = NULL;
    return -1;
}

int store_window_open(void *ram, void *scratch, void *bios)
{
    if (previous_wired >= 0 || !ram || ((uintptr_t)ram & 0xfff)) return -1;
    store_window_previous = GetExceptionHandler(TLB_STORE);
    if (!store_window_previous) return -1;

    unsigned mapped = 0;
    int wired = scratch && bios ? install_read_window(ram, scratch, bios, &mapped) : -1;
    store_window_base = mapped ? READ_STORE_WINDOW_BASE : STORE_WINDOW_BASE;
    if (!mapped)
        wired = install_entries(NULL, 0, STORE_WINDOW_SLOTS, store_window_base);
    if (wired < 0) return wired;

    jit_load_window_active = mapped != 0;
    jit_load_window_bios_mapped = mapped == FLAT_MAPS;
    jit_load_window_faults = 0;
    store_slots = installed_count - mapped;
    store_window_slot_mask = store_slots - 1;
    store_window_first = wired + mapped;
    store_window_next = 0;
    store_window_pfn = ((uintptr_t)ram & 0x1fffffffu) >> 6;
    store_window_refills = 0;
    store_large_pages = mapped != 0 && (((uintptr_t)ram & 0x3ffffu) == 0);
    memset(store_window_dirty, 3, sizeof store_window_dirty);
    store_window_reset_clean(store_large_pages);
    SetVTLBRefillHandler(TLB_STORE, store_window_refill);
    if (GetExceptionHandler(TLB_STORE) != (void *)store_window_refill) {
        store_window_close();
        return -1;
    }
    return wired;
}

void store_window_set_writable(unsigned page, int writable)
{
    if (!store_slots || page >= GUEST_RAM_BYTES / 4096) return;
    unsigned half = page & 1;
    unsigned pair = page >> 1;
    unsigned dirty = 1 << half;
    unsigned value = (store_window_dirty[pair] & ~dirty) | (writable ? dirty : 0);
    if (value == store_window_dirty[pair]) return;

    int irq = DIntr();
    uint32_t mode = ee_get_opmode() << 3;
    ee_kmode_enter();
    uint32_t old_hi = get_mips_cop_reg(0, COP0_REG_EntryHi);
    store_window_dirty[pair] = value;
    if (store_large_pages) {
        store_window_update_clean(page);
        /* Clear any store-window slot overlapping this 512 KiB dyadic region so
         * demotions drop stale writable mappings and promotions never overlap. */
        uint32_t region_start = store_window_base + ((page >> 7) << 19);
        uint32_t region_end = region_start + 0x80000u;
        for (unsigned i = 0; i < store_slots; ++i) {
            struct entry entry = read_entry(store_window_first + i);
            if (!occupied(entry)) continue;
            uint32_t span = (entry.mask & 0x01ffe000u) | 0x1fffu;
            uint32_t va = entry.hi & ~span;
            if (va >= region_start && va < region_end)
                clear_entry(store_window_first + i);
        }
    } else {
        set_mips_cop_reg(0, COP0_REG_EntryHi, store_window_base + pair * 8192u);
        EE_SYNCP();
        __asm__ volatile("tlbp" ::: "memory");
        EE_SYNCP();
        unsigned index = get_mips_cop_reg(0, COP0_REG_Index);
        if (index - store_window_first < store_slots) {
            struct entry entry = read_entry(index);
            entry.lo[half] = (entry.lo[half] & ~DIRTY) | (writable ? DIRTY : 0);
            write_entry(index, entry);
        }
    }
    leave_kernel(old_hi, mode, irq);
}

void store_window_close(void)
{
    if (!store_slots) return;
    SetVTLBRefillHandler(TLB_STORE, store_window_previous);
    if (jit_load_window_active)
        SetVTLBRefillHandler(TLB_LOAD, jit_load_window_previous);
    jit_load_window_active = 0;
    jit_load_window_bios_mapped = 0;
    store_slots = 0;
    store_large_pages = 0;
    fastmem_remove();
    free(jit_load_window_fixups);
    jit_load_window_fixups = NULL;
    jit_load_window_code = NULL;
}

void store_window_reset(void)
{
    if (!store_slots) return;
    int irq = DIntr();
    uint32_t mode = ee_get_opmode() << 3;
    ee_kmode_enter();
    uint32_t old_hi = get_mips_cop_reg(0, COP0_REG_EntryHi);
    for (unsigned i = 0; i < store_slots; ++i)
        clear_entry(store_window_first + i);
    memset(store_window_dirty, 3, sizeof store_window_dirty);
    store_window_reset_clean(store_large_pages);
    store_window_next = 0;
    leave_kernel(old_hi, mode, irq);
}

void publish_code_ranges(const struct code_range *ranges, unsigned count)
{
    int irq = DIntr();
    uint32_t mode = ee_get_opmode() << 3;
    ee_kmode_enter();
    for (unsigned i = 0; i < count; ++i) {
        uintptr_t start = (uintptr_t)ranges[i].start;
        uintptr_t end = start + ranges[i].bytes;
        for (uintptr_t line = start & ~(uintptr_t)63; line < end; line += 64)
            __asm__ volatile(".set push\n\t.set noreorder\n\tsync.l\n\tcache 0x18, 0(%0)\n\tsync.l\n\t.set pop"
                             :: "r"(line) : "memory");
    }
    for (unsigned i = 0; i < count; ++i) {
        uintptr_t start = (uintptr_t)ranges[i].start;
        uintptr_t end = start + ranges[i].bytes;
        for (uintptr_t line = start & ~(uintptr_t)63; line < end; line += 64)
            __asm__ volatile(".set push\n\t.set noreorder\n\tsync.p\n\tcache 0x0b, 0(%0)\n\t.set pop"
                             :: "r"(line) : "memory");
    }
    __asm__ volatile("sync.p" ::: "memory");
    ee_set_opmode(mode & 0x18);
    if (irq) EIntr();
}

void publish_code(void *start, unsigned bytes)
{
    if (bytes) {
        const struct code_range range = {start, bytes};
        publish_code_ranges(&range, 1);
    }
}
