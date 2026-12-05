IOP_BIN = emotion-pcm.irx
IOP_OBJS = service.o imports.o
IOP_INCS += -I$(ROOT_DIR)/src/ps2
all: $(IOP_BIN)
include $(PS2SDK)/samples/Makefile.pref
include $(PS2SDK)/samples/Makefile.iopglobal
$(IOP_OBJS_DIR)service.o: $(ROOT_DIR)/src/ps2/pcm-service.h $(ROOT_DIR)/src/ps2/pcm-rate.h $(IOP_SRC_DIR)output.h
