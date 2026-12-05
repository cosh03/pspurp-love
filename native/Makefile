LUAFLOAT ?= -DPSP_LUA_FLOAT
OPT ?= -O2
TARGET = LOVEPSP
LUADIR = third_party/lua-5.1.5/src
LUA_SRCS = lapi lcode ldebug ldo ldump lfunc lgc llex lmem lobject lopcodes lparser lstate lstring ltable ltm lundump lvm lzio lauxlib lbaselib ldblib liolib lmathlib loslib ltablib lstrlib loadlib linit
# love.physics: LÖVE 11.5's module (src/physics/modules, common/ = the part of LÖVE's runtime it needs) over its
# Box2D 2.3.2 (src/physics/Box2D); C++ with exceptions (LÖVE reports Box2D assertions and bad arguments by throwing)
# Built only with PHYSICS=1 (the physics player, players/love-physics): it costs every game ~0.55 MB of heap, so the
# default player has none and love.physics there is a stub that names the physics player (love_psp.lua).
PHYSICS ?= 0
ifeq ($(PHYSICS),1)
PHYS_OBJS = $(patsubst %.cpp,%.o,$(shell find src/physics -name '*.cpp' | sort))
PHYS_FLAGS = -DLOVE_PSP_PHYSICS
PHYS_LIBS = -lstdc++
$(PHYS_OBJS): CXXFLAGS += -Isrc/physics -Isrc/physics/modules -std=gnu++11 -fexceptions
# the Lua glue small (-Os); Box2D itself keeps $(OPT)
$(filter-out src/physics/Box2D/%,$(PHYS_OBJS)): CXXFLAGS += -Os
endif
# main.o is rebuilt when PHYSICS changes since the last build (both players come from this one tree)
$(shell [ "$$(cat .physics.stamp 2>/dev/null)" = "$(PHYSICS)" ] || echo "$(PHYSICS)" > .physics.stamp)
OBJS = $(PHYS_OBJS) src/main.o src/engine.o src/audio.o src/mix.o src/lbit.o src/psp_exec.o src/lastrun.o src/cardfile.o src/pspurp_cardlock.o src/pspurp_remote.o src/pspurp_controls.o $(addprefix $(LUADIR)/,$(addsuffix .o,$(LUA_SRCS)))

INCDIR = $(LUADIR)
VERSION ?= dev
CFLAGS = $(OPT) -G0 -Wall -DLUA_ANSI -DLOVE_PSP_VERSION=\"$(VERSION)\" $(LUAFLOAT) $(PHYS_FLAGS) $(EXTRA_CFLAGS)
CXXFLAGS = $(CFLAGS)
ASFLAGS = $(CFLAGS)
LIBDIR =
LIBS = $(PHYS_LIBS) -lpspusb -lpspgu -lpspge -lpspdisplay -lpspctrl -lpsppower -lpspaudiocodec -lpspaudio -lpsprtc -lpspvram -lpspmath -lz -lm
# exit()/abort() (os.exit, a library assert, main returning) go through psp_leave / psp_fatal (main.c)
# PSPURP card lock (pspurp_cardlock.c, shared with the HOME menu plugin when it is installed): every Memory Stick
# write call of the program (libc's, Lua io's, ours) takes it per call; opens for writing refused below 1 MB free
LDFLAGS = -Wl,--wrap=exit,--wrap=abort,--wrap=memalign,--wrap=free \
	-Wl,--wrap=sceIoOpen,--wrap=sceIoClose,--wrap=sceIoWrite,--wrap=sceIoRemove,--wrap=sceIoRename,--wrap=sceIoMkdir,--wrap=sceIoRmdir

BUILD_PRX = 1
PSP_LARGE_MEMORY = 1
EXTRA_TARGETS = EBOOT.PBP imports-ok
PSP_EBOOT_TITLE = PSPURP LOVE

PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak
src/main.o: .physics.stamp
src/pspurp_cardlock.o: CFLAGS += -DPCL_WRAP

# Every import stub must sit in exactly one library entry, or the PSP never links that function (the emulator
# hides it). Fails the build otherwise; fix by adding the function to a -Wl,-u first-pass list in LDFLAGS.
.PHONY: imports-ok
imports-ok: EBOOT.PBP
	python3 ../tools/check-imports.py $(TARGET).elf psp-objdump
