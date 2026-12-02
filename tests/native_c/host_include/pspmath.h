/* Host stand-in for the PSP SDK's pspmath.h: the patched Lua 5.1 (PSP_LUA_FLOAT) built on a PC for tests. */
#include <math.h>
#define vfpu_sinf sinf
#define vfpu_cosf cosf
