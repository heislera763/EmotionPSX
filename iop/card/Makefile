IOP_BIN = ps1-card.irx
IOP_OBJS = card.o imports.o
IOP_INCS += -I$(ROOT_DIR)/src/ps2 -I$(ROOT_DIR)/include
all: $(IOP_BIN)
include $(PS2SDK)/samples/Makefile.pref
include $(PS2SDK)/samples/Makefile.iopglobal
$(IOP_OBJS_DIR)card.o: $(ROOT_DIR)/src/ps2/card-rpc.h $(ROOT_DIR)/include/memorycard.h
