EE_BIN = PCM.ELF
EE_OBJS = pcm-probe.o pcm-client.o pcm-write.o pcm-irx.o $(REPORT_OBJS)
EE_INCS += -I$(ROOT_DIR)/src/ps2 -I.
EE_CFLAGS += -O2 -MMD -MP
EE_LDFLAGS += -s -Wl,-Map,$(EE_BIN).map
EE_LIBS = -ldebug -lpatches -lm
ifneq ($(strip $(QR_LIB)),)
REPORT_OBJS = qrcodegen.o
EE_INCS += -I$(QR_LIB)
endif
all: $(EE_BIN)
pcm-irx.o: $(ROOT_DIR)/src/ps2/pcm-irx.S $(PS2SDK)/iop/irx/libsd.irx $(PCM_IOP)/emotion-pcm.irx
	$(EE_CC) $(EE_CFLAGS) -Wa,-I$(PS2SDK)/iop/irx -Wa,-I$(PCM_IOP) -c $< -o $@
qrcodegen.o: $(QR_LIB)/qrcodegen.c $(QR_LIB)/qrcodegen.h
	$(EE_CC) $(EE_CFLAGS) $(EE_INCS) -DNDEBUG -c $< -o $@
include $(PS2SDK)/samples/Makefile.pref
include $(PS2SDK)/samples/Makefile.eeglobal
-include $(EE_OBJS:.o=.d)
