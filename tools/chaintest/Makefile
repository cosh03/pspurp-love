TARGET = chaintest
OBJS = main.o psp_exec.o
CFLAGS = -Os -G0 -Wall
ASFLAGS = $(CFLAGS)
LIBS = -lpspctrl
EXTRA_TARGETS = EBOOT.PBP
PSP_EBOOT_TITLE = chaintest
PSPSDK := $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak

psp_exec.o: ../../native/src/psp_exec.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

imports: EBOOT.PBP
	python3 ../check-imports.py $(TARGET).elf psp-objdump
