HOST_CC ?= cc
SRC_CORE = $(ROOT_DIR)/src/core
SRC_JIT  = $(ROOT_DIR)/src/jit
SRC_GPU  = $(ROOT_DIR)/src/gpu
SRC_PS2  = $(ROOT_DIR)/src/ps2
TESTS    = $(ROOT_DIR)/tests
IOP_DIR  = $(ROOT_DIR)/iop

CHECKS = check-scheduler check-cd-fifo check-mdec-dma check-dma-lanes check-spu-clock \
	check-iso-path check-iso-readahead check-counter-wait check-memorycard check-gte \
	check-raster-clock check-raster-hblank check-pcm-submit check-pcm-rate check-packed-rgb \
	check-frametime-hud check-launch-args check-osd check-dualshock check-game-cfg \
	check-hires

.PHONY: check
check: $(CHECKS)
	@set -e; for test in $(CHECKS); do ./$$test; done

check-cd-fifo: $(SRC_CORE)/cdrom.c $(SRC_CORE)/scheduler.c $(TESTS)/check-cd-fifo.c $(SRC_CORE)/cd-xa.c $(SRC_CORE)/cd-xa.h $(SRC_PS2)/usb-trace.h
	$(HOST_CC) -std=c11 -O2 -DGAME_USB_TRACE=1 -I$(ROOT_DIR)/include -I$(SRC_CORE) -I$(SRC_PS2) $(filter %.c,$^) -o $@
check-mdec-dma: $(SRC_CORE)/mdec.c $(TESTS)/check-mdec-dma.c $(SRC_JIT)/jit-publish.h
	$(HOST_CC) -std=c11 -O2 -I$(ROOT_DIR)/include -I$(SRC_JIT) -I$(SRC_PS2) $(filter %.c,$^) -o $@
check-dma-lanes: $(SRC_CORE)/hardware.c $(SRC_CORE)/sio.c $(SRC_CORE)/dma.c $(SRC_CORE)/scheduler.c $(TESTS)/check-dma-lanes.c
	$(HOST_CC) -std=c11 -O2 -I$(ROOT_DIR)/include -I$(SRC_CORE) -I$(SRC_JIT) -I$(SRC_PS2) -DDYNAREC_H $^ -o $@
check-spu-clock: $(SRC_CORE)/spu.c $(SRC_CORE)/scheduler.c $(TESTS)/check-spu-clock.c $(ROOT_DIR)/include/emotion.h $(SRC_JIT)/jit-publish.h $(SRC_CORE)/cd-xa.h $(SRC_PS2)/ee-profile.h
	$(HOST_CC) -std=c11 -O2 -I$(ROOT_DIR)/include -I$(SRC_CORE) -I$(SRC_JIT) -I$(SRC_PS2) $(filter %.c,$^) -o $@
check-iso-readahead: $(SRC_CORE)/iso_image.c $(TESTS)/check-iso-readahead.c
	$(HOST_CC) -std=c11 -O2 -D_DEFAULT_SOURCE -I$(ROOT_DIR)/include -I$(SRC_PS2) -Wl,--wrap=read,--wrap=lseek $^ -o $@
check-counter-wait: $(SRC_JIT)/ee-counter-wait.c $(TESTS)/check-counter-wait.c $(SRC_JIT)/ee-counter-wait.h
	$(HOST_CC) -std=c11 -O2 -I$(ROOT_DIR)/include -I$(SRC_JIT) $(filter %.c,$^) -o $@
check-memorycard: $(SRC_CORE)/memorycard.c $(ROOT_DIR)/include/memorycard.h $(TESTS)/check-memorycard.c
	$(HOST_CC) -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -I$(ROOT_DIR)/include $(filter %.c,$^) -o $@

GTE_VECTORS = $(TESTS)/gte_playground
check-gte: $(SRC_CORE)/gte.c $(ROOT_DIR)/include/emotion.h $(ROOT_DIR)/include/config.h \
		$(TESTS)/check-gte.c $(GTE_VECTORS)/test_all_data.c $(GTE_VECTORS)/test_all_data.h
	$(HOST_CC) -std=c11 -O2 -DDYNAREC_H -I$(ROOT_DIR)/include -I$(SRC_JIT) -I$(GTE_VECTORS) $(filter %.c,$^) -o $@

check-raster-clock: $(TESTS)/check-raster-clock.c $(ROOT_DIR)/include/psx_timing.h
	$(HOST_CC) -std=c11 -O2 -I$(ROOT_DIR)/include $< -o $@

check-raster-hblank: $(TESTS)/check-raster-hblank.c $(SRC_CORE)/raster.c $(SRC_CORE)/timers.c \
		$(SRC_CORE)/scheduler.c $(ROOT_DIR)/include/psx_raster.h $(ROOT_DIR)/include/psx_timing.h $(ROOT_DIR)/include/emotion.h
	$(HOST_CC) -std=c11 -O2 -I$(ROOT_DIR)/include $(filter %.c,$^) -o $@

check-pcm-submit: $(TESTS)/check-pcm-submit.c $(SRC_PS2)/pcm-write.c $(SRC_PS2)/pcm-client.h $(SRC_PS2)/pcm-service.h
	$(HOST_CC) -std=c11 -O2 -I$(SRC_PS2) $(filter %.c,$^) -o $@

check-iso-path: $(SRC_CORE)/iso_fs.c $(TESTS)/check-iso-path.c
	$(HOST_CC) -std=gnu11 -O2 -I$(ROOT_DIR)/include $^ -o $@

check-pcm-rate: $(TESTS)/check-pcm-rate.c $(SRC_PS2)/pcm-rate.h $(IOP_DIR)/pcm/output.h
	$(HOST_CC) -std=c11 -O2 -I$(SRC_PS2) -I$(IOP_DIR)/pcm $< -o $@

check-scheduler: $(TESTS)/check-scheduler.c $(SRC_CORE)/scheduler.c $(ROOT_DIR)/include/scheduler.h
	$(HOST_CC) -std=c11 -O2 -I$(ROOT_DIR)/include $(filter %.c,$^) -o $@

check-packed-rgb: $(TESTS)/check-packed-rgb.c $(SRC_GPU)/packed-rgb.h
	$(HOST_CC) -std=c11 -O2 -I$(SRC_GPU) $< -o $@

check-frametime-hud: $(TESTS)/check-frametime-hud.c $(SRC_GPU)/frametime-hud.c $(SRC_GPU)/frametime-hud.h
	$(HOST_CC) -std=c11 -O2 -I$(SRC_GPU) $(filter %.c,$^) -o $@

check-launch-args: $(TESTS)/check-launch-args.c $(SRC_PS2)/launch-args.c $(SRC_PS2)/launch-args.h
	$(HOST_CC) -std=c11 -O2 -Wall -Wextra -I$(SRC_PS2) $(filter %.c,$^) -o $@

check-osd: $(TESTS)/check-osd.c $(SRC_GPU)/osd.c $(SRC_GPU)/osd.h
	$(HOST_CC) -std=c11 -O2 -Wall -Wextra -I$(SRC_GPU) $(filter %.c,$^) -o $@

check-dualshock: $(SRC_CORE)/sio.c $(SRC_CORE)/scheduler.c $(TESTS)/check-dualshock.c
	$(HOST_CC) -std=c11 -O2 -Wall -Wextra -I$(ROOT_DIR)/include -I$(SRC_CORE) -I$(SRC_JIT) -I$(SRC_PS2) -DDYNAREC_H $(filter %.c,$^) -o $@

check-game-cfg: $(SRC_PS2)/game-cfg.c $(SRC_PS2)/game-cfg.h $(SRC_PS2)/launch-args.h $(TESTS)/check-game-cfg.c
	$(HOST_CC) -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -I$(SRC_PS2) $(filter %.c,$^) -o $@

check-hires: $(SRC_GPU)/hires-layout.h $(TESTS)/check-hires.c
	$(HOST_CC) -std=c11 -O2 -Wall -Wextra -I$(SRC_GPU) $(TESTS)/check-hires.c -o $@
