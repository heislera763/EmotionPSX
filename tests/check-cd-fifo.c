#include <assert.h>
#include <string.h>
#include "cd-xa.h"
#include "iso_image.h"
#include "scheduler.h"
#include "emotion.h"
#include "config.h"
#include "usb-trace.h"

PSXConfig psx_config;

static int mixed_stream;
static unsigned disc_offset;
static int xa_fixture;
static uint32_t disc_sectors = UINT32_MAX;

int ISO_IsLoaded(void) { return 1; }
uint32_t ISO_GetSectorCount(void) { return disc_sectors; }

static int audio_disc, audio_read_error;
enum { TRACK2 = 75, TRACK3 = 150, AUDIO_END = 225 };

unsigned ISO_GetTrackCount(void) { return audio_disc ? 3 : 1; }

int ISO_GetTrackStart(unsigned track, uint32_t *lba)
{
    if (!track || track > ISO_GetTrackCount()) return -1;
    *lba = (track - 1) * 75;
    return 0;
}

int ISO_GetPosition(uint32_t lba, struct ISOPosition *position)
{
    if (lba >= disc_sectors) return -1;
    unsigned track = audio_disc ? lba / 75 + 1 : 1;
    *position = (struct ISOPosition){ .track = track, .index = 1, .track_start = (track - 1) * 75,
                                     .audio = track > 1 };
    return 0;
}

int ISO_ReadAudio(uint32_t lba, int16_t *samples)
{
    assert(audio_disc && lba >= TRACK2 && lba < AUDIO_END);
    if (audio_read_error) return -1;
    for (unsigned i = 0; i < CDDA_SECTOR_FRAMES; ++i) {
        samples[2 * i] = 1000 + lba;
        samples[2 * i + 1] = -2000 - (int)lba;
    }
    return 0;
}

int ISO_ReadSector(uint32_t lba, uint8_t *bytes)
{
    memset(bytes, 0xa0 + lba, ISO_SECTOR_SIZE);
    return 0;
}

int ISO_ReadRawData(uint32_t lba, uint8_t *bytes)
{
    memset(bytes, 0xb0 + lba + disc_offset, RAW_SECTOR_SIZE - 12);
    if (mixed_stream) {
        bytes[3] = 2;
        bytes[6] = lba == 1 || lba == 3 ? 0x64 : 0x48;
        if (xa_fixture && (bytes[6] & 4)) {
            bytes[4] = 1;
            bytes[5] = lba == 1 ? 2 : 3;
            bytes[7] = 1;
            for (unsigned i = 0; i < 18; ++i) {
                uint8_t *group = bytes + 12 + 128 * i;
                memset(group, 0, 16);
                memset(group + 16, 0xd3, 112);
            }
        }
        memcpy(bytes + 8, bytes + 4, 4);
    }
    return 0;
}

R3000CPU cpu;
static unsigned trace_reports, trace_field, trace_faults;

void usb_trace_state(unsigned field, unsigned kind, const uint32_t words[10])
{
    assert(kind == TRACE_CD);
    ++trace_reports;
    trace_field = field;
    trace_faults = words[0];
}

static void check_deferred_trace(void)
{
    Sched_Init();
    CDROM_Init();
    CDROM_InsertDisc();
    CDROM_Write(1, 1); /* GetStat queues a deferred response. */
    assert(sched_active[SCHED_EVENT_CDROM_DEFERRED]);

    CDROM_TraceField(60);
    assert(trace_reports == 1 && trace_field == 60 && trace_faults == 0);
    Sched_Remove(SCHED_EVENT_CDROM_DEFERRED);
    CDROM_TraceField(61);
    assert(trace_reports == 2 && trace_field == 61 && trace_faults == 4);
    CDROM_TraceField(62);
    assert(trace_reports == 2);
    CDROM_Init();
    CDROM_TraceField(63);
    assert(trace_reports == 3 && trace_field == 63 && trace_faults == 0);
}

static unsigned irq_edges;
void SignalInterrupt(uint32_t irq)
{
    assert(irq == 2);
    ++irq_edges;
}
static uint64_t last_spu_catchup;
void SPU_CatchUp(void) { last_spu_catchup = global_cycles; }
void SPU_CatchUpTo(uint64_t cycle) { last_spu_catchup = cycle; }

static void fire(int id)
{
    assert(sched_active[id]);
    sched_callback_t callback = sched_callback[id];
    global_cycles = sched_deadline[id];
    Sched_Remove(id);
    callback(0);
}

static void clear_interrupt(void)
{
    CDROM_Write(0, 1);
    CDROM_Write(3, 7);
    CDROM_Write(0, 0);
}

/* GetStat returns INT3, encoded as status bits 0 and 1. The CD host
 * interrupt pin asserts when any enabled status bit is high. The system
 * controller latches each rising request, even with delivery masked. */
static void check_irq_edges(void)
{
    Sched_Init();
    CDROM_Init();
    CDROM_InsertDisc();
    irq_edges = 0;
    CDROM_Write(1, 1);
    fire(SCHED_EVENT_CDROM_DEFERRED);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 3);
    CDROM_Write(2, 4);
    fire(SCHED_EVENT_CDROM_IRQ);
    assert(irq_edges == 0);
    CDROM_Write(2, 1);
    assert(irq_edges == 1);
    CDROM_Write(2, 3);
    CDROM_Write(2, 2);
    assert(irq_edges == 1);
    CDROM_Write(3, 2);  /* Drop bit 1, leave the disabled bit 0 pending. */
    assert((CDROM_Read(3) & 7) == 1 && irq_edges == 1);
    CDROM_Write(2, 1);
    assert(irq_edges == 2);
    clear_interrupt();
    CDROM_Write(1, 1);
    fire(SCHED_EVENT_CDROM_DEFERRED);
    clear_interrupt();  /* Acknowledge before the signal arrives. */
    assert(!sched_active[SCHED_EVENT_CDROM_IRQ] && irq_edges == 2);
}

static void check_disc_handoff(void)
{
    Sched_Init();
    CDROM_Init();
    CDROM_InsertDisc();
    assert(CDROM_Read(3) == 0);
    irq_edges = 0;
    CDROM_SetInterruptMask(0x1f);
    assert(CDROM_Read(3) == 0x1f && irq_edges == 0);
    CDROM_Write(1, 1); /* GetStat immediately after entering the executable. */
    fire(SCHED_EVENT_CDROM_DEFERRED);
    fire(SCHED_EVENT_CDROM_IRQ);
    assert(irq_edges == 1);
    clear_interrupt();
    CDROM_Init();
    assert(CDROM_Read(3) == 0);
}

static void acknowledge(void)
{
    fire(SCHED_EVENT_CDROM_DEFERRED);
    clear_interrupt();
}

static unsigned command_status(unsigned command)
{
    CDROM_Write(1, command);
    fire(SCHED_EVENT_CDROM_DEFERRED);
    unsigned status = CDROM_Read(1);
    clear_interrupt();
    return status;
}

static void begin_read(unsigned mode, unsigned command)
{
    Sched_Init();
    CDROM_Init();
    CDROM_InsertDisc();
    CDROM_Write(2, mode);
    CDROM_Write(1, 0x0e); /* SetMode */
    acknowledge();
    CDROM_Write(2, 0);
    CDROM_Write(2, 2);
    CDROM_Write(2, 0);
    CDROM_Write(1, 2); /* Setloc 00:02:00 */
    acknowledge();
    CDROM_Write(1, command);
    acknowledge();
    fire(SCHED_EVENT_CDROM); /* Seek completes. */
    fire(SCHED_EVENT_CDROM); /* First sector arrives. */
    const unsigned sectors_per_second = (mode & 0x80) ? 150 : 75;
    assert(sched_deadline[SCHED_EVENT_CDROM] - global_cycles == PSX_CPU_FREQ / sectors_per_second);
}

static void check_pause_status(unsigned active_status)
{
    assert(command_status(9) == active_status);
    fire(SCHED_EVENT_CDROM_PENDING);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 2 && CDROM_Read(1) == 2);
    clear_interrupt();
}

/* SCPH-5501 followup20 03SPD/04GLP, spindle on and no read in progress.
 * Check the observed envelope, including the separation of the two replies. */
static void check_idle_pause(void)
{
    uint64_t start = global_cycles;
    assert(command_status(9) == 2);
    uint64_t ack = global_cycles;
    fire(SCHED_EVENT_CDROM_PENDING);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 2 && CDROM_Read(1) == 2);
    assert(ack - start >= 25000 && ack - start <= 60000);
    assert(global_cycles - start >= 33000 && global_cycles - start <= 68000);
    assert(global_cycles - ack >= 7700 && global_cycles - ack <= 7900);
    clear_interrupt();
}

static void check_motor_rejected(unsigned status, unsigned error)
{
    CDROM_Write(1, 7);
    fire(SCHED_EVENT_CDROM_DEFERRED);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 5);
    assert(CDROM_Read(1) == status && CDROM_Read(1) == error);
    assert(!(CDROM_Read(0) & 0x20)); /* Exactly two response bytes. */
    clear_interrupt();
    assert(!sched_active[SCHED_EVENT_CDROM_PENDING]);
}

static void check_motor_start(void)
{
    /* SCPH-5501 03AMD and 05GPS: MotorOn after a completed stop. */
    CDROM_Write(1, 8);
    acknowledge();
    fire(SCHED_EVENT_CDROM_PENDING);
    clear_interrupt();
    uint64_t start = global_cycles;
    CDROM_Write(1, 7);
    fire(SCHED_EVENT_CDROM_DEFERRED);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 3 && CDROM_Read(1) == 0);
    assert(global_cycles - start >= 51000 && global_cycles - start <= 70000);
    clear_interrupt();
    fire(SCHED_EVENT_CDROM_PENDING);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 2 && CDROM_Read(1) == 2);
    assert(global_cycles - start >= 62000000 && global_cycles - start <= 109000000);
    clear_interrupt();
    check_motor_rejected(0x03, 0x20);
    assert(command_status(1) == 2);
}

static void check_split_fifo(void)
{
    uint8_t output[RAW_SECTOR_SIZE - 12];
    begin_read(0, 6); /* ReadN */
    assert(!(CDROM_Read(0) & 0x40));
    assert(CDROM_ReadDataFIFO(output, sizeof output) == 0);
    CDROM_Write(3, 0x80);
    assert(CDROM_Read(0) & 0x40);
    assert(CDROM_ReadDataFIFO(output, 12) == 12);
    acknowledge();
    fire(SCHED_EVENT_CDROM); /* Next sector arrives before split DMA finishes. */
    assert(CDROM_ReadDataFIFO(output + 12, ISO_SECTOR_SIZE - 12) == ISO_SECTOR_SIZE - 12);
    for (unsigned i = 0; i < ISO_SECTOR_SIZE; ++i) assert(output[i] == 0xa0);
    assert(!(CDROM_Read(0) & 0x40));
    CDROM_Write(3, 0);
    CDROM_Write(3, 0x80);
    assert(CDROM_ReadDataFIFO(output, sizeof output) == ISO_SECTOR_SIZE);
    for (unsigned i = 0; i < ISO_SECTOR_SIZE; ++i) assert(output[i] == 0xa1);
    acknowledge();
    CDROM_Write(2, 0xa0);
    CDROM_Write(1, 0x0e); /* SetMode with the raw window. */
    acknowledge();
    fire(SCHED_EVENT_CDROM);
    CDROM_Write(3, 0x80);
    assert(CDROM_ReadDataFIFO(output, sizeof output) == sizeof output);
    for (unsigned i = 0; i < sizeof output; ++i) assert(output[i] == 0xb2);
    CDROM_EjectDisc();
    assert(!sched_active[SCHED_EVENT_CDROM]);
    assert(!sched_active[SCHED_EVENT_CDROM_DEFERRED]);
    assert(CDROM_Read(1) & 0x10); /* ShellOpen. */
    CDROM_Write(3, 0x80);
    assert(!(CDROM_Read(0) & 0x40));
    CDROM_Write(0, 1);
    CDROM_Write(3, 7);
    CDROM_Write(0, 0);
    CDROM_Write(1, 0x1b); /* ReadS with the cover open. */
    fire(SCHED_EVENT_CDROM_DEFERRED);
    assert(CDROM_Read(1) & 0x10);
    assert(CDROM_Read(1) == 0x08);
    assert(!sched_active[SCHED_EVENT_CDROM]);
    CDROM_Write(0, 1);
    CDROM_Write(3, 7);
    CDROM_Write(0, 0);

    disc_offset = 0x20;
    CDROM_InsertDisc();
    CDROM_Write(1, 0x1b);
    acknowledge();
    fire(SCHED_EVENT_CDROM);
    fire(SCHED_EVENT_CDROM);
    CDROM_Write(3, 0x80);
    assert(CDROM_ReadDataFIFO(output, sizeof output) == sizeof output);
    for (unsigned i = 0; i < sizeof output; ++i) assert(output[i] == 0xd0);
    disc_offset = 0;
}

static void check_mixed_stream(unsigned mode)
{
    uint8_t output[RAW_SECTOR_SIZE - 12];
    unsigned bytes = (mode & 0x20) ? sizeof output : ISO_SECTOR_SIZE;
    mixed_stream = 1;
    begin_read(mode, 0x1b); /* ReadS */
    acknowledge();
    fire(SCHED_EVENT_CDROM); /* XA must leave the staged sector intact. */
    assert(!sched_active[SCHED_EVENT_CDROM_DEFERRED]);
    CDROM_Write(3, 0x80);
    assert(CDROM_ReadDataFIFO(output, sizeof output) == bytes);
    assert(output[12] == 0xb0);
    fire(SCHED_EVENT_CDROM); /* The following video sector reaches the CPU. */
    assert(sched_active[SCHED_EVENT_CDROM_DEFERRED]);
    CDROM_Write(3, 0x80);
    assert(CDROM_ReadDataFIFO(output, sizeof output) == bytes);
    assert(output[12] == 0xb2);
    acknowledge();
    CDROM_Write(2, mode & ~0x48);
    CDROM_Write(1, 0x0e); /* Without XA routing, ReadS delivers audio sectors too. */
    acknowledge();
    fire(SCHED_EVENT_CDROM);
    assert(sched_active[SCHED_EVENT_CDROM_DEFERRED]);
    CDROM_Write(3, 0x80);
    assert(CDROM_ReadDataFIFO(output, sizeof output) == bytes);
    assert((mode & 0x20 ? output[6] : output[12]) == (mode & 0x20 ? 0x64 : 0xa3));
}

static void check_lid_latch(void)
{
    Sched_Init();
    CDROM_Init();
    CDROM_InsertDisc();
    assert(!(command_status(1) & 0x10));
    CDROM_EjectDisc();
    clear_interrupt();
    assert(command_status(1) & 0x10);
    assert(command_status(1) & 0x10);
    CDROM_InsertDisc();
    assert(command_status(0x0f) & 0x10); /* GetParam leaves it latched. */
    assert(command_status(1) & 0x10); /* The first Nop reports and clears it. */
    assert(!(command_status(1) & 0x10));
}

static void check_xa_filter_and_volume(void)
{
    xa_fixture = mixed_stream = psx_config.audio_enabled = 1;
    begin_read(0x68, 0x1b);
    acknowledge();
    CDROM_Write(2, 1);
    CDROM_Write(2, 2);
    CDROM_Write(1, 0x0d); /* Filter file 1, channel 2. */
    acknowledge();
    fire(SCHED_EVENT_CDROM);
    assert(xa_sectors_decoded == 1);
    assert(!sched_active[SCHED_EVENT_CDROM_DEFERRED]);

    int32_t left[8] = {0}, right[8] = {0};
    CDROM_MixXA(left, right, 8, 16384, 16384);
    assert(left[7] == 6144 && right[7] == -6144);

    CDROM_Write(0, 2);
    CDROM_Write(2, 0); /* Stage muted L→L gain. */
    CDROM_Write(0, 3);
    CDROM_Write(3, 0x20); /* Apply staged matrix. */
    CDROM_MixXA(left, right, 8, 16384, 16384);
    assert(left[7] == 6144 && right[7] == -12288);
    CDROM_Write(3, 1); /* Mute XA without discarding the unread stream. */
    CDROM_MixXA(left, right, 8, 16384, 16384);
    assert(left[7] == 6144 && right[7] == -12288);
    CDROM_Write(3, 0);
    CDROM_Write(0, 0);

    fire(SCHED_EVENT_CDROM); /* Data sector between both XA channels. */
    acknowledge();
    fire(SCHED_EVENT_CDROM); /* Channel 3 stays out of both destinations. */
    assert(xa_sectors_decoded == 1);
    assert(!sched_active[SCHED_EVENT_CDROM_DEFERRED]);
}

static void check_xa_mono_rate(void)
{
    uint8_t groups[18 * 128] = {0};
    static int32_t left[4705], right[4705];
    const uint8_t identity[4] = {[XA_LL] = 128, [XA_RR] = 128};
    for (unsigned group = 0; group < 18; ++group)
        memset(groups + group * 128 + 16, 0xfe, 112);
    XA_Reset();
    XA_QueueSector(groups, 0x14); /* Mono, 8-bit, 18.9 kHz. */
    XA_Mix(left, right, 4705, 16384, 16384, identity);
    assert(left[4703] == -256 && right[4703] == -256);
    assert(left[4704] == 0 && right[4704] == 0);
}

static void check_data_end(unsigned mode, unsigned command)
{
    uint8_t output[RAW_SECTOR_SIZE - 12];
    unsigned bytes = (mode & 0x20) ? sizeof output : ISO_SECTOR_SIZE;
    unsigned last_value = (mode & 0x20) ? 0xb1 : 0xa1;
    disc_sectors = 2;
    begin_read(mode, command);
    acknowledge();
    fire(SCHED_EVENT_CDROM); /* Last data sector. */
    acknowledge();
    fire(SCHED_EVENT_CDROM); /* Lead-out. */
    assert(!sched_active[SCHED_EVENT_CDROM]);
    fire(SCHED_EVENT_CDROM_DEFERRED);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 4); /* DataEnd */
    assert(CDROM_Read(1) == 0x02); /* Motor on, no longer reading. */
    clear_interrupt();

    CDROM_Write(3, 0x80);
    assert(CDROM_ReadDataFIFO(output, sizeof output) == bytes);
    for (unsigned i = 0; i < bytes; ++i) assert(output[i] == last_value);
    CDROM_Write(3, 0x80);
    assert(CDROM_ReadDataFIFO(output, sizeof output) == 0);
    disc_sectors = UINT32_MAX;
}

static void check_command_during_data_ready(int interrupt_delivered)
{
    uint8_t output[ISO_SECTOR_SIZE];
    begin_read(0, 6);
    const uint64_t data_deadline = sched_deadline[SCHED_EVENT_CDROM_DEFERRED];
    if (interrupt_delivered)
        fire(SCHED_EVENT_CDROM_DEFERRED);
    else
        ++global_cycles;

    CDROM_Write(1, 0x0f); /* GetParam while a sector is pending. */
    assert(CDROM_Read(0) & 0x80);
    if (!interrupt_delivered) {
        assert(sched_deadline[SCHED_EVENT_CDROM_DEFERRED] == data_deadline);
        fire(SCHED_EVENT_CDROM_DEFERRED);
    }
    assert(!sched_active[SCHED_EVENT_CDROM_DEFERRED]);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 1);
    assert(CDROM_Read(1) == 0x22); /* Reading + motor on. */
    clear_interrupt();

    CDROM_Write(3, 0x80);
    assert(CDROM_ReadDataFIFO(output, sizeof output) == sizeof output);
    for (unsigned i = 0; i < sizeof output; ++i) assert(output[i] == 0xa0);
    fire(SCHED_EVENT_CDROM_DEFERRED);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 3); /* Now acknowledge GetParam. */
    assert(!(CDROM_Read(0) & 0x80));
    clear_interrupt();
}

static void check_sector_during_command_response(void)
{
    begin_read(0, 6);
    acknowledge();
    global_cycles = sched_deadline[SCHED_EVENT_CDROM] - 1;
    CDROM_Write(1, 0x0f);
    const uint64_t command_deadline = sched_deadline[SCHED_EVENT_CDROM_DEFERRED];
    fire(SCHED_EVENT_CDROM);
    assert(sched_deadline[SCHED_EVENT_CDROM_DEFERRED] == command_deadline);
    fire(SCHED_EVENT_CDROM_DEFERRED);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 3);
    clear_interrupt();
    fire(SCHED_EVENT_CDROM);
    fire(SCHED_EVENT_CDROM_DEFERRED);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 1);
    clear_interrupt();
}

static void check_cdda(void)
{
    audio_disc = psx_config.audio_enabled = 1;
    disc_sectors = AUDIO_END;
    Sched_Init();
    CDROM_Init();
    CDROM_InsertDisc();
    CDROM_Write(1, 0x13); /* GetTN */
    fire(SCHED_EVENT_CDROM_DEFERRED);
    assert(CDROM_Read(1) == 2 && CDROM_Read(1) == 1 && CDROM_Read(1) == 3);
    clear_interrupt();
    CDROM_Write(2, 3);
    CDROM_Write(1, 0x14); /* Track 3 at absolute 00:04:00. */
    fire(SCHED_EVENT_CDROM_DEFERRED);
    assert(CDROM_Read(1) == 2 && CDROM_Read(1) == 0 && CDROM_Read(1) == 4);
    clear_interrupt();
    CDROM_Write(2, 0x06); /* Report and autopause at normal speed. */
    CDROM_Write(1, 0x0e);
    acknowledge();
    CDROM_Write(2, 2);
    uint64_t start = global_cycles;
    assert(command_status(3) == 0x02);
    assert(sched_deadline[SCHED_EVENT_CDROM] == start + CDROM_READ_CYCLES_1X);
    fire(SCHED_EVENT_CDROM);
    assert(cdda_sectors_played == 1);
    fire(SCHED_EVENT_CDROM_DEFERRED);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 1);
    uint8_t report[8];
    for (unsigned i = 0; i < sizeof report; ++i) report[i] = CDROM_Read(1);
    assert(report[0] == 0x82 && report[1] == 2 && report[2] == 1);
    assert(report[3] == 0 && report[4] == 3 && report[5] == 0);
    assert((report[6] | (report[7] << 8)) == (0x8000 | (2000 + TRACK2)));
    clear_interrupt();
    CDROM_Write(0, 3);
    CDROM_Write(3, 1); /* XA-only mute leaves CDDA audible. */
    CDROM_Write(0, 0);
    int32_t left[CDDA_SECTOR_FRAMES + 1] = {0}, right[CDDA_SECTOR_FRAMES + 1] = {0};
    CDROM_MixXA(left, right, CDDA_SECTOR_FRAMES + 1, 32768, 32768);
    assert(left[587] == 1075 && right[587] == -2075 && left[588] == 0 && right[588] == 0);
    assert(cdda_frames_mixed == CDDA_SECTOR_FRAMES && cdda_frames_short == 1);
    assert(command_status(0x0b) == 0x82);
    fire(SCHED_EVENT_CDROM);
    left[0] = right[0] = 0;
    CDROM_MixXA(left, right, 1, 32768, 32768);
    assert(!left[0] && !right[0]);
    for (unsigned i = TRACK2 + 2; i < TRACK3; ++i) {
        fire(SCHED_EVENT_CDROM);
        if (sched_active[SCHED_EVENT_CDROM_DEFERRED]) acknowledge();
    }
    assert(cdda_sectors_played == 75);
    fire(SCHED_EVENT_CDROM);
    assert(!sched_active[SCHED_EVENT_CDROM]);
    fire(SCHED_EVENT_CDROM_DEFERRED);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 4 && CDROM_Read(1) == 0x82);
    clear_interrupt();
    assert(command_status(1) == 0x02);
    CDROM_Write(1, 0x11);
    fire(SCHED_EVENT_CDROM_DEFERRED);
    assert(CDROM_Read(1) == 2 && CDROM_Read(1) == 1);
    clear_interrupt();
    CDROM_Write(2, 3);
    assert(command_status(3) == 0x02);
    assert(command_status(1) == 0x82);
    assert(command_status(3) == 0x82); /* No-parameter Play during playback. */
    check_pause_status(0x82);
    CDROM_Write(2, 3);
    assert(command_status(3) == 0x02);
    CDROM_EjectDisc();
    assert(!sched_active[SCHED_EVENT_CDROM]);
    left[0] = right[0] = 0;
    CDROM_MixXA(left, right, 1, 32768, 32768);
    assert(!left[0] && !right[0]);
}

int main(void)
{
    check_deferred_trace();
    check_irq_edges();
    check_disc_handoff();
    check_motor_rejected(0x11, 0x80);
    CDROM_InsertDisc();
    check_motor_start();
    begin_read(0, 6);
    acknowledge(); /* Consume the first data-ready interrupt. */
    uint64_t next_sector = sched_deadline[SCHED_EVENT_CDROM];
    check_motor_rejected(0x23, 0x20);
    assert(sched_active[SCHED_EVENT_CDROM] && sched_deadline[SCHED_EVENT_CDROM] == next_sector);
    fire(SCHED_EVENT_CDROM);
    acknowledge();
    check_pause_status(0x22);
    check_idle_pause();
    check_idle_pause();
    check_split_fifo();
    check_lid_latch();
    check_data_end(0, 6); /* Cooked ReadN. */
    check_data_end(0xa0, 0x1b); /* Double-speed raw ReadS. */
    check_command_during_data_ready(0);
    check_command_during_data_ready(1);
    check_sector_during_command_response();
    check_mixed_stream(0xe0); /* XA with raw video sectors. */
    check_mixed_stream(0x48); /* XA with cooked data sectors. */
    check_mixed_stream(0xa8); /* The filter also suppresses XA from the CPU. */
    check_xa_filter_and_volume();
    check_xa_mono_rate();
    /* Verify CDROM_EventCallback stays phase-locked under late dispatch and
     * streams XA audio sectors at exact spindle deadlines without stalling on
     * unacknowledged command responses. */
    {
        xa_fixture = mixed_stream = psx_config.audio_enabled = 1;
        xa_sectors_decoded = 0;
        begin_read(0xe8, 0x1b); /* 2x + XA + filter + raw */
        acknowledge();
        CDROM_Write(2, 1);
        CDROM_Write(2, 2);
        CDROM_Write(1, 0x0d); /* Filter file 1, channel 2. */
        acknowledge();
        /* Leave an unacknowledged GetStat response active while an XA sector arrives late. */
        CDROM_Write(1, 1);
        fire(SCHED_EVENT_CDROM_DEFERRED);
        const uint64_t d0 = sched_deadline[SCHED_EVENT_CDROM];
        const int late = 3000;
        sched_callback_t cb = sched_callback[SCHED_EVENT_CDROM];
        global_cycles = d0 + (uint64_t)late;
        Sched_Remove(SCHED_EVENT_CDROM);
        cb(late);
        assert(xa_sectors_decoded == 1);
        assert(last_spu_catchup == d0);
        assert(sched_deadline[SCHED_EVENT_CDROM] == d0 + CDROM_READ_CYCLES_2X);
        clear_interrupt();
        xa_fixture = mixed_stream = psx_config.audio_enabled = 0;
    }
    check_cdda();
    Sched_Init();
    CDROM_Init();
    CDROM_InsertDisc();
    CDROM_Write(2, 3);
    assert(command_status(3) == 2);
    for (unsigned i = TRACK3; i < AUDIO_END; ++i) fire(SCHED_EVENT_CDROM);
    fire(SCHED_EVENT_CDROM); /* Lead-out with AutoPause and Report disabled. */
    fire(SCHED_EVENT_CDROM_DEFERRED);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 4 && CDROM_Read(1) == 2);
    clear_interrupt();
    assert(command_status(1) == 0);
    Sched_Init();
    CDROM_Init();
    CDROM_InsertDisc();
    audio_read_error = 1;
    CDROM_Write(2, 2);
    assert(command_status(3) == 0x02);
    fire(SCHED_EVENT_CDROM);
    fire(SCHED_EVENT_CDROM_DEFERRED);
    CDROM_Write(0, 1);
    assert((CDROM_Read(3) & 7) == 5 && CDROM_Read(1) == 3 && CDROM_Read(1) == 0x80);
    assert(cdda_sectors_played == 150 && !sched_active[SCHED_EVENT_CDROM]);
    return 0;
}
