IOP_BIN = usb-trace.irx
IOP_OBJS = trace.o imports.o
IOP_INCS += -I$(ROOT_DIR)/src/ps2
all: $(IOP_BIN)
include $(PS2SDK)/samples/Makefile.pref
include $(PS2SDK)/samples/Makefile.iopglobal
$(IOP_OBJS_DIR)trace.o: $(ROOT_DIR)/src/ps2/usb-trace.h
