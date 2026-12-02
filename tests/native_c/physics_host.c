/* Host runner for love.physics (native/src/physics): a Lua 5.1 state with the PSP's float numbers, the module
 * registered as love.physics, then each script argument run in turn. Exit status 1 on the first error. */
#include <stdio.h>
#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"

int luaopen_love_physics(lua_State *L);

/* what the PSP Lua patch (lgc.c) reads from the engine */
unsigned psp_gc_us;
unsigned int sceKernelGetSystemTimeLow(void) { return 0; }

int main(int argc, char **argv) {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);
    lua_pushcfunction(L, luaopen_love_physics);
    lua_call(L, 0, 1);
    lua_pop(L, 1);
    for (int i = 1; i < argc; i++) {
        if (luaL_dofile(L, argv[i])) {
            fprintf(stderr, "%s\n", lua_tostring(L, -1));
            lua_close(L);
            return 1;
        }
    }
    lua_close(L);
    return 0;
}
