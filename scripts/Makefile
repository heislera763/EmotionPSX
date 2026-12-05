EE_CFLAGS += -MMD -MP
EE_BIN = FASTMEM.ELF
EE_OBJS = probe.o fastmem.o store-window.o $(REPORT_OBJS)
EE_LIBS = -ldebug
EE_LDFLAGS += -s

SRC_CORE = $(ROOT_DIR)/src/core
SRC_JIT  = $(ROOT_DIR)/src/jit
SRC_GPU  = $(ROOT_DIR)/src/gpu
SRC_PS2  = $(ROOT_DIR)/src/ps2
TESTS_PS2 = $(ROOT_DIR)/tests/ps2

EE_INCS += -I$(SRC_PS2) -I$(SRC_JIT) -I$(TESTS_PS2)

ifneq ($(strip $(QR_LIB)),)
REPORT_OBJS = qrcodegen.o
EE_INCS += -I$(QR_LIB)
endif

ifneq ($(filter $(EE_BIN),REPLAY.ELF RUNNER.ELF),)
# Group hot execution-loop objects contiguously so run_jit_chain, idle-wait,
# timers, bus I/O, DMA, and EE asm GTE kernels fit cleanly in the 16 KiB EE I-cache.
CORE_OBJS = \
	jit-run.o ee-counter-wait.o scheduler.o raster.o timers.o \
	memory.o hardware.o dma.o sio.o spu.o cd-xa.o \
	gte-nclip.o gte-intpl.o gte-rtpt.o mdec-mmi.o spu-mmi.o \
	fastmem.o store-window.o jit-store.o jit-store-asm.o jit-publish.o jit-cache.o cpu.o \
	jit-ir.o jit-emit.o gte.o mdec.o cdrom.o \
	audio_ps2_backend.o pcm-client.o pcm-write.o pcm-irx.o joystick_ps2.o \
	sdk-startup.o config.o interpreter.o memorycard.o iso_image.o iso_fs.o loader.o
EE_CFLAGS += -O3 -DPLATFORM_PS2 -DPLATFORM_PS2_SPR_CPU -ffunction-sections -fdata-sections
EE_INCS += -I$(ROOT_DIR)/include -I$(SRC_CORE) -I$(SRC_GPU)
EE_LDFLAGS += -Wl,--gc-sections,-Map,$(EE_BIN).map,--defsym=cpu=0x70000000
EE_LIBS += -lpatches -lmtap -lpad -lfileXio
endif

ifeq ($(EE_BIN),REPLAY.ELF)
EE_OBJS = sdk-input.o sdk-input-irx.o verify.o fixture.o $(REPORT_OBJS) gpu_stub.o $(CORE_OBJS)
endif

ifeq ($(EE_BIN),RUNNER.ELF)
EE_OBJS = sdk-input.o sdk-input-irx.o runner.o openbios.o iop-drivers.o init.o $(REPORT_OBJS) \
	gs-gif.o gs-hires.o gs-vram.o gs-texcache.o gs-draw.o gs-cmd.o gs-dma.o \
	scanout.o frametime-hud.o $(CORE_OBJS)
ifeq ($(DISC_PICKER),1)
EE_OBJS += disc-picker.o
endif
ifeq ($(OSD),1)
EE_OBJS += osd.o game-cfg.o
EE_LIBS += -lelf-loader
endif
ifneq (,$(filter 1,$(DISC_PICKER) $(OSD)))
EE_OBJS += launch-args.o
endif
EE_CFLAGS += -DEE_GAME_RUNNER
ifneq ($(TRACE_IRX),)
EE_OBJS += usb-trace.o usb-trace-irx.o
endif
ifneq ($(CARD_IRX),)
EE_OBJS += card-ps2.o card-irx.o
endif
endif

ifneq ($(EMOTION_EE_RUNTIME),)
ifeq ($(EE_BIN),REPLAY.ELF)
EE_OBJS += runtime-check.o
EE_CFLAGS += -DEMOTION_CHECK_RUNTIME
endif
endif

all: $(EE_BIN)

ifneq ($(TRACE_IRX),)
usb-trace-irx.o: $(SRC_PS2)/usb-trace-irx.S $(TRACE_IRX) $(PS2SDK)/iop/irx/usbd.irx
	$(EE_CC) $(EE_CFLAGS) -Wa,-I$(dir $(TRACE_IRX)),-I$(PS2SDK)/iop/irx -c $< -o $@
endif

ifneq ($(EMOTION_EE_RUNTIME),)
runtime-check.o: $(SRC_PS2)/ee-runtime/check.c
	$(EE_CC) $(EE_CFLAGS) -c $< -o $@

EE_LDFLAGS += -nostartfiles -specs=$(SRC_PS2)/ee-runtime/builtins.specs -L$(EMOTION_EE_RUNTIME)
EE_LDFLAGS += -Wl,-T,$(SRC_PS2)/ee-runtime/sections.ld
EE_LDFLAGS += $(shell $(EE_CC) -print-file-name=crt0.o) $(EMOTION_EE_RUNTIME)/ee-init.o
$(EE_BIN): $(EMOTION_EE_RUNTIME)/libemotion-builtins.a $(EMOTION_EE_RUNTIME)/ee-init.o $(SRC_PS2)/ee-runtime/sections.ld
endif

$(EE_OBJS): $(ROOT_DIR)/scripts/Makefile
ifneq ($(filter $(EE_BIN),REPLAY.ELF RUNNER.ELF),)
$(EE_OBJS): $(ROOT_DIR)/include/psx_timing.h
raster.o timers.o jit-run.o: $(ROOT_DIR)/include/psx_raster.h
endif
probe.o verify.o runner.o: report-config.h $(SRC_PS2)/screen-report.h
fastmem.o probe.o: $(SRC_JIT)/fastmem.h
fastmem.o probe.o store-window.o: $(SRC_JIT)/store-window.h
jit-store.o jit-store-asm.o memory.o jit-cache.o jit-run.o jit-ir.o jit-emit.o verify.o runner.o: $(SRC_JIT)/store-window.h
jit-publish.o: $(SRC_JIT)/fastmem.h
jit-emit.o verify.o runner.o: $(SRC_JIT)/fastmem.h
jit-publish.o gs-dma.o spu.o memory.o jit-cache.o jit-run.o jit-emit.o dma.o mdec.o verify.o runner.o: $(SRC_JIT)/jit-publish.h
runner.o jit-run.o jit-emit.o jit-publish.o gs-gif.o gs-dma.o iso_image.o mdec.o spu.o: $(SRC_PS2)/ee-profile.h
runner.o jit-emit.o: $(SRC_PS2)/ee-cd-trace.h
runner.o jit-run.o jit-ir.o jit-emit.o ee-counter-wait.o: $(SRC_JIT)/ee-counter-wait.h
jit-cache.o jit-run.o jit-ir.o jit-emit.o jit-store.o verify.o: $(SRC_JIT)/jit.h $(SRC_JIT)/jit-r5900.h
fixture.o: $(TESTS_PS2)/fixture.S street.bin
	$(EE_CC) $(EE_CFLAGS) -c $< -o $@
runner.o: launch-config.h $(addprefix $(SRC_PS2)/,bench-hdd.h hdd-drivers.h usb-module.h runner-hooks.h) $(SRC_GPU)/scanout.h
runner.o disc-picker.o: $(SRC_PS2)/disc-picker.h
runner.o card-ps2.o: $(SRC_PS2)/card-ps2.h $(ROOT_DIR)/include/memorycard.h
card-ps2.o: $(SRC_PS2)/card-rpc.h
ifneq ($(CARD_IRX),)
card-irx.o: $(SRC_PS2)/card-irx.S $(CARD_IRX)
	$(EE_CC) $(EE_CFLAGS) -Wa,-I$(dir $(CARD_IRX)) -c $< -o $@
endif
cd-xa.o spu.o cdrom.o runner.o: $(SRC_CORE)/cd-xa.h
ifeq ($(EE_BIN),RUNNER.ELF)
cpu.o memory.o memorycard.o sio.o iso_image.o cdrom.o spu.o gs-gif.o gs-hires.o gs-cmd.o gs-dma.o audio_ps2_backend.o joystick_ps2.o sdk-input.o disc-picker.o ee-counter-wait.o: launch-config.h
endif
scanout.o frametime-hud.o: $(SRC_GPU)/frametime-hud.h
scanout.o osd.o runner.o: $(SRC_GPU)/osd.h
runner.o disc-picker.o launch-args.o game-cfg.o: $(SRC_PS2)/launch-args.h
runner.o game-cfg.o: $(SRC_PS2)/game-cfg.h
scanout.o gs-gif.o gs-hires.o gs-vram.o gs-texcache.o gs-draw.o: $(SRC_GPU)/scanout.h
pcm-irx.o: $(SRC_PS2)/pcm-irx.S $(PS2SDK)/iop/irx/libsd.irx $(PCM_IRX)
	$(EE_CC) $(EE_CFLAGS) -Wa,-I$(PS2SDK)/iop/irx -Wa,-I$(dir $(PCM_IRX)) -c $< -o $@
sdk-input-irx.o: $(SRC_PS2)/sdk-input-irx.S $(addprefix $(PS2SDK)/iop/irx/,freesio2.irx freemtap.irx freepad.irx)
	$(EE_CC) $(EE_CFLAGS) -Wa,-I$(PS2SDK)/iop/irx -c $< -o $@
openbios.o: $(SRC_PS2)/openbios.S openbios.bin
	$(EE_CC) $(EE_CFLAGS) -c $< -o $@
HDD_MODULES = $(if $(EMOTION_HDD_MODULES),$(EMOTION_HDD_MODULES),$(PS2SDK)/iop/irx)
HDD_FS_MODULE = $(if $(filter exfat,$(PS2_EE_HDD_FS)),bdmfs_fatfs.irx,ps2fs.irx)
iop-drivers.o: $(SRC_PS2)/iop-drivers.S launch-config.h $(FATFS_IRX) $(HDD_MODULES)/$(HDD_FS_MODULE) $(addprefix $(PS2SDK)/iop/irx/,iomanX.irx fileXio.irx ps2dev9.irx $(if $(filter exfat,$(PS2_EE_HDD_FS)),bdm.irx ata_bd.irx,ps2atad.irx ps2hdd.irx))
	$(EE_CC) $(EE_CFLAGS) -I. -Wa,-I$(HDD_MODULES) -Wa,-I$(PS2SDK)/iop/irx -c $< -o $@
qrcodegen.o: $(QR_LIB)/qrcodegen.c $(QR_LIB)/qrcodegen.h
	$(EE_CC) $(EE_CFLAGS) $(EE_INCS) -DNDEBUG -c $< -o $@

include $(PS2SDK)/samples/Makefile.pref
include $(PS2SDK)/samples/Makefile.eeglobal

-include $(EE_OBJS:.o=.d)

gs-gif.o gs-hires.o gs-vram.o gs-texcache.o gs-draw.o gs-cmd.o gs-dma.o scanout.o: $(SRC_GPU)/gs.h $(SRC_GPU)/hires-layout.h $(ROOT_DIR)/include/gpu.h

spu.o audio_ps2_backend.o pcm-client.o runner.o: $(SRC_PS2)/pcm-client.h $(SRC_PS2)/pcm-service.h
