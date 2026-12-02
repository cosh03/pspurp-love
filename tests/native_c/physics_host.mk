# Host build of love.physics (native/src/physics) and the patched Lua 5.1 with float numbers, for tests/physics_test.lua.
#   make -f tests/native_c/physics_host.mk [SAN=1]       -> $(OUT)/physhost
# SAN=1 adds AddressSanitizer + UBSan (a separate output folder).
OUT ?= tests/.physics-host$(if $(SAN),-san)
P = native/src/physics
LUA = native/third_party/lua-5.1.5/src
SAN_ON = -fsanitize=address -fsanitize=undefined -fno-omit-frame-pointer
SANFLAGS = $(if $(SAN),$(SAN_ON))
CXXFLAGS = -O1 -g -std=gnu++11 -DPSP_LUA_FLOAT -I$(P) -I$(P)/modules -I$(LUA) -MMD $(SANFLAGS)
CFLAGS = -O1 -g -DPSP_LUA_FLOAT -DLUA_USE_POSIX -I$(LUA) -Itests/native_c/host_include -MMD $(SANFLAGS)
LUA_SRCS = lapi lcode ldebug ldo ldump lfunc lgc llex lmem lobject lopcodes lparser lstate lstring ltable ltm lundump lvm lzio lauxlib lbaselib ldblib liolib lmathlib loslib ltablib lstrlib loadlib linit
PHYS_SRCS = $(shell find $(P) -name '*.cpp' | sort)
OBJS = $(patsubst %.cpp,$(OUT)/%.o,$(PHYS_SRCS)) $(addprefix $(OUT)/lua/,$(addsuffix .o,$(LUA_SRCS))) $(OUT)/physics_host.o

$(OUT)/physhost: $(OBJS)
	$(CXX) $(SANFLAGS) -o $@ $^ -lm

$(OUT)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/lua/%.o: $(LUA)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/physics_host.o: tests/native_c/physics_host.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

-include $(OBJS:.o=.d)
