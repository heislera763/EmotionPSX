/* PS1 physical/virtual memory map, 64 KiB page LUT, and load/store helpers */
#include <fcntl.h>
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "emotion.h"
#include "jit-publish.h"
#include "psx_sio.h"
#include "runner-hooks.h"
#ifdef EE_GAME_RUNNER
#include "launch-config.h"
#include "store-window.h"
#endif

uint8_t  *psx_ram;
uint8_t  *psx_bios;
uint8_t   scratchpad_buf[4096] __attribute__((aligned(8192)));
uint8_t **mem_lut;

static uint32_t cache_ctrl;

static inline int is_cache_isolated_write(uint32_t addr)
{
    return (cpu.cop0[PSX_COP0_SR] & 0x00010000u) &&
           ((addr & 0xE0000000u) != 0xA0000000u);
}

static inline void invalidate_if_code(unsigned physical, unsigned bytes)
{
    if (jit_ram_code_words[physical >> 2])
        jit_invalidate_ram_range(physical, bytes);
}

void Init_MemoryLUT(void)
{
    if (!mem_lut)
        mem_lut = (uint8_t **)memalign(128, MEM_LUT_SIZE * sizeof(uint8_t *));
    if (!mem_lut) {
        printf("ERROR: failed to allocate mem_lut\n");
        return;
    }
    memset(mem_lut, 0, MEM_LUT_SIZE * sizeof(uint8_t *));

    /* Map 2 MiB RAM across all four 2 MiB mirrors in KUSEG, KSEG0, and KSEG1. */
    for (unsigned page = 0; page < 0x20u; ++page) {
        uint8_t *base = psx_ram + (page << 16);
        for (unsigned mirror = 0; mirror < 0x80u; mirror += 0x20u) {
            mem_lut[0x0000u + mirror + page] = base;
            mem_lut[0x8000u + mirror + page] = base;
            mem_lut[0xA000u + mirror + page] = base;
        }
    }

    /* Map 512 KiB BIOS across KUSEG, KSEG0, and KSEG1. */
    for (unsigned page = 0; page < 8u; ++page) {
        uint8_t *base = psx_bios + (page << 16);
        mem_lut[0x1FC0u + page] = base;
        mem_lut[0x9FC0u + page] = base;
        mem_lut[0xBFC0u + page] = base;
    }
}

void Init_Memory(void)
{
    /* 1 MiB RAM alignment and 256 KiB BIOS alignment satisfy EE TLB pages. */
    if (!psx_ram)
        psx_ram = (uint8_t *)memalign(0x100000u, PSX_RAM_SIZE);
    if (!psx_bios)
        psx_bios = (uint8_t *)memalign(0x40000u, PSX_BIOS_SIZE);
    if (!psx_ram || !psx_bios) {
        printf("ERROR: failed to allocate guest RAM/BIOS\n");
        return;
    }

    memset(psx_ram, 0, PSX_RAM_SIZE);
    memset(scratchpad_buf, 0, sizeof scratchpad_buf);
    ResetMemoryControl();
    Init_MemoryLUT();

#ifdef EE_GAME_RUNNER
    if (jit_store_window_open(1) < 0)
        printf("EE store window unavailable, using software store guard\n");
#endif
}

int Load_BIOS(const char *filename)
{
#ifdef EE_GAME_RUNNER
    (void)filename;
    return runner_load_bios();
#else
    int fd = open(filename, O_RDONLY);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) != 0 || st.st_size > (off_t)PSX_BIOS_SIZE) {
            close(fd);
            return -2;
        }
        ssize_t off = 0;
        while (off < st.st_size) {
            ssize_t got = read(fd, psx_bios + off, (size_t)(st.st_size - off));
            if (got <= 0)
                break;
            off += got;
        }
        close(fd);
        return 0;
    }
#ifdef PLATFORM_PS2
    memcpy(psx_bios, (const void *)0xBFC00000u, PSX_BIOS_SIZE);
    return 0;
#else
    return -1;
#endif
#endif
}

uint8_t ReadByte(uint32_t addr)
{
    uint32_t phys = psx_backing_address(addr);
    if (phys < PSX_RAM_SIZE)
        return psx_ram[phys];
    if (phys - 0x1FC00000u < PSX_BIOS_SIZE)
        return psx_bios[phys - 0x1FC00000u];
    if (phys - 0x1F800000u < PSX_SCRATCHPAD_SIZE)
        return scratchpad_buf[phys - 0x1F800000u];
    if (phys - 0x1F801000u < 0x2000u)
        return (uint8_t)ReadHardwareSized(phys, 1);
    return 0;
}

uint16_t ReadHalf(uint32_t addr)
{
    if (addr & 1u) {
        cpu.cop0[PSX_COP0_BADVADDR] = addr;
        cpu.pc = cpu.current_pc;
        PSX_Exception(4u);
        return 0;
    }
    uint32_t phys = psx_backing_address(addr);
    if (phys < PSX_RAM_SIZE)
        return *(const uint16_t *)(psx_ram + phys);
    if (phys - 0x1FC00000u < PSX_BIOS_SIZE)
        return *(const uint16_t *)(psx_bios + (phys - 0x1FC00000u));
    if (phys - 0x1F800000u < PSX_SCRATCHPAD_SIZE)
        return *(const uint16_t *)(scratchpad_buf + (phys - 0x1F800000u));
    if (phys - 0x1F801000u < 0x2000u) {
        if ((phys & ~4u) == 0x1F801120u)
            return ReadTimer2HalfHardware(phys);
        return (uint16_t)ReadHardwareSized(phys, 2);
    }
    return 0;
}

uint32_t ReadWord(uint32_t addr)
{
    if (addr & 3u) {
        cpu.cop0[PSX_COP0_BADVADDR] = addr;
        cpu.pc = cpu.current_pc;
        PSX_Exception(4u);
        return 0;
    }
    uint32_t phys = psx_backing_address(addr);
    if (phys < PSX_RAM_SIZE)
        return *(const uint32_t *)(psx_ram + phys);
    if (phys - 0x1FC00000u < PSX_BIOS_SIZE)
        return *(const uint32_t *)(psx_bios + (phys - 0x1FC00000u));
    if (phys - 0x1F800000u < PSX_SCRATCHPAD_SIZE)
        return *(const uint32_t *)(scratchpad_buf + (phys - 0x1F800000u));
    if (phys == 0x1F801110u)
        return ReadTimer1CounterHardware();
    if (phys - 0x1F801000u < 0x2000u)
        return ReadHardware(phys);
    if (phys == 0x1FFE0130u)
        return cache_ctrl;
    return 0;
}

void WriteByte(uint32_t addr, uint32_t source)
{
    if (is_cache_isolated_write(addr))
        return;

    uint32_t phys = psx_backing_address(addr);
    uint8_t data = (uint8_t)source;

    if (phys >= 0x1F801040u && phys <= 0x1F80105Eu) {
        SIO_Write(phys, data, 1);
        return;
    }
    if (phys < PSX_RAM_SIZE) {
        psx_ram[phys] = data;
        invalidate_if_code(phys, 1u);
        return;
    }
    if (phys - 0x1F800000u < PSX_SCRATCHPAD_SIZE) {
        scratchpad_buf[phys - 0x1F800000u] = data;
        return;
    }
    if (phys - 0x1F801000u < 0x2000u) {
        /* SPU's 16-bit bus can sample D8..D15 on byte stores. */
        uint32_t val = (phys >= 0x1F801C00u && phys < 0x1F801E00u) ? source : data;
        WriteHardware(phys, val, 1);
    }
}

void WriteHalf(uint32_t addr, uint16_t data)
{
    if (addr & 1u) {
        cpu.cop0[PSX_COP0_BADVADDR] = addr;
        cpu.pc = cpu.current_pc;
        PSX_Exception(5u);
        return;
    }
    if (is_cache_isolated_write(addr))
        return;

    uint32_t phys = psx_backing_address(addr);
    if (phys >= 0x1F801040u && phys <= 0x1F80105Eu) {
        SIO_Write(phys, data, 2);
        return;
    }
    if (phys < PSX_RAM_SIZE) {
        *(uint16_t *)(psx_ram + phys) = data;
        invalidate_if_code(phys, 2u);
        return;
    }
    if (phys - 0x1F800000u < PSX_SCRATCHPAD_SIZE) {
        *(uint16_t *)(scratchpad_buf + (phys - 0x1F800000u)) = data;
        return;
    }
    if (phys - 0x1F801000u < 0x2000u)
        WriteHardware(phys, data, 2);
}

void WriteWord(uint32_t addr, uint32_t data)
{
    if (addr & 3u) {
        cpu.cop0[PSX_COP0_BADVADDR] = addr;
        cpu.pc = cpu.current_pc;
        PSX_Exception(5u);
        return;
    }
    if (is_cache_isolated_write(addr))
        return;

    uint32_t phys = psx_backing_address(addr);
    if (phys < PSX_RAM_SIZE) {
        *(uint32_t *)(psx_ram + phys) = data;
        invalidate_if_code(phys, 4u);
        return;
    }
    if (phys - 0x1F800000u < PSX_SCRATCHPAD_SIZE) {
        *(uint32_t *)(scratchpad_buf + (phys - 0x1F800000u)) = data;
        return;
    }
    if (phys - 0x1F801000u < 0x2000u) {
        WriteHardware(phys, data, 4);
        return;
    }
    if (phys == 0x1FFE0130u)
        cache_ctrl = data;
}

uint32_t Helper_LWL(uint32_t addr, uint32_t cur_rt)
{
    uint32_t word = ReadWord(addr & ~3u);
    unsigned shift = (3u - (addr & 3u)) * 8u;
    uint32_t keep = shift ? ((1u << shift) - 1u) : 0u;
    return (word << shift) | (cur_rt & keep);
}

uint32_t Helper_LWR(uint32_t addr, uint32_t cur_rt)
{
    uint32_t word = ReadWord(addr & ~3u);
    unsigned shift = (addr & 3u) * 8u;
    uint32_t keep = shift ? (~0u << (32u - shift)) : 0u;
    return (word >> shift) | (cur_rt & keep);
}

void Helper_SWL(uint32_t addr, uint32_t rt_val)
{
    uint32_t aligned = addr & ~3u;
    uint32_t word = ReadWord(aligned);
    unsigned shift = (3u - (addr & 3u)) * 8u;
    uint32_t mask = 0xFFFFFFFFu >> shift;
    WriteWord(aligned, (word & ~mask) | (rt_val >> shift));
}

void Helper_SWR(uint32_t addr, uint32_t rt_val)
{
    uint32_t aligned = addr & ~3u;
    uint32_t word = ReadWord(aligned);
    unsigned shift = (addr & 3u) * 8u;
    uint32_t mask = 0xFFFFFFFFu << shift;
    WriteWord(aligned, (word & ~mask) | (rt_val << shift));
}

void Helper_DIV(int32_t rs, int32_t rt, uint32_t *lo_out, uint32_t *hi_out)
{
    if (rt == 0) {
        *hi_out = (uint32_t)rs;
        *lo_out = (rs >= 0) ? 0xFFFFFFFFu : 1u;
    } else if ((uint32_t)rs == 0x80000000u && rt == -1) {
        *lo_out = 0x80000000u;
        *hi_out = 0u;
    } else {
        *lo_out = (uint32_t)(rs / rt);
        *hi_out = (uint32_t)(rs % rt);
    }
}

void Helper_DIVU(uint32_t rs, uint32_t rt, uint32_t *lo_out, uint32_t *hi_out)
{
    if (rt == 0) {
        *hi_out = rs;
        *lo_out = 0xFFFFFFFFu;
    } else {
        *lo_out = rs / rt;
        *hi_out = rs % rt;
    }
}
