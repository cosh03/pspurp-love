/**
 * PSPURP: the part of LÖVE 11.5's common/runtime.cpp (zlib licence, Copyright (c) 2006-2023 LOVE Development Team)
 * that love.physics uses, altered for the PSP engine:
 *  - the object registry is keyed by light userdata (lua_Number is a float on the PSP: pointer keys as numbers
 *    would collide);
 *  - every type's metatable answers getmetatable() with a small stand-in without cycles (PSP_LEAF_CLASS in
 *    love_psp.lua), so a game's deepcopy treats our objects as leaves;
 *  - registering the module never creates love._modules (extras.lua fills it later).
 **/
#include "runtime.h"
#include "Object.h"
#include "Module.h"
#include "Reference.h"
#include <cstdarg>
#include <sstream>

namespace love
{

static int w__gc(lua_State *L)
{
	Proxy *p = (Proxy *) lua_touserdata(L, 1);
	if (p->object != nullptr)
	{
		p->object->release();
		p->object = nullptr;
	}
	return 0;
}

static int w__tostring(lua_State *L)
{
	Proxy *p = (Proxy *) lua_touserdata(L, 1);
	const char *typname = lua_tostring(L, lua_upvalueindex(1));
	lua_pushfstring(L, "%s: %p", typname, p->object);
	return 1;
}

static int w__type(lua_State *L)
{
	lua_pushvalue(L, lua_upvalueindex(1));
	return 1;
}

static int w__typeOf(lua_State *L)
{
	Proxy *p = (Proxy *)lua_touserdata(L, 1);
	Type *t = luax_type(L, 2);
	if (!t)
		luax_pushboolean(L, false);
	else
		luax_pushboolean(L, p->type->isa(*t));
	return 1;
}

static int w__eq(lua_State *L)
{
	Proxy *p1 = (Proxy *)lua_touserdata(L, 1);
	Proxy *p2 = (Proxy *)lua_touserdata(L, 2);
	luax_pushboolean(L, p1->object == p2->object && p1->object != nullptr);
	return 1;
}

static int w__release(lua_State *L)
{
	Proxy *p = (Proxy *) lua_touserdata(L, 1);
	Object *object = p->object;

	if (object != nullptr)
	{
		p->object = nullptr;
		object->release();

		luax_getregistry(L, REGISTRY_OBJECTS);
		if (lua_istable(L, -1))
		{
			lua_pushlightuserdata(L, object);
			lua_pushnil(L);
			lua_settable(L, -3);
		}
		lua_pop(L, 1);
	}

	luax_pushboolean(L, object != nullptr);
	return 1;
}

// the stand-in metatable's __index: looks the key up in the real metatable (upvalue 1)
static int w__leafindex(lua_State *L)
{
	lua_pushvalue(L, 2);
	lua_rawget(L, lua_upvalueindex(1));
	return 1;
}

Reference *luax_refif(lua_State *L, int type)
{
	Reference *r = nullptr;
	if (lua_type(L, -1) == type)
		r = new Reference(L);
	else
		lua_pop(L, 1);
	return r;
}

bool luax_toboolean(lua_State *L, int idx)
{
	return (lua_toboolean(L, idx) != 0);
}

bool luax_checkboolean(lua_State *L, int idx)
{
	luaL_checktype(L, idx, LUA_TBOOLEAN);
	return luax_toboolean(L, idx);
}

void luax_pushboolean(lua_State *L, bool b)
{
	lua_pushboolean(L, b ? 1 : 0);
}

bool luax_optboolean(lua_State *L, int idx, bool b)
{
	if (lua_isboolean(L, idx) == 1)
		return (lua_toboolean(L, idx) == 1 ? true : false);
	return b;
}

int luax_assert_argc(lua_State *L, int min)
{
	int argc = lua_gettop(L);
	if (argc < min)
		return luaL_error(L, "Incorrect number of arguments. Got [%d], expected at least [%d]", argc, min);
	return 0;
}

int luax_assert_argc(lua_State *L, int min, int max)
{
	int argc = lua_gettop(L);
	if (argc < min || argc > max)
		return luaL_error(L, "Incorrect number of arguments. Got [%d], expected [%d-%d]", argc, min, max);
	return 0;
}

void luax_setfuncs(lua_State *L, const luaL_Reg *l)
{
	if (l == nullptr)
		return;
	for (; l->name != nullptr; l++)
	{
		lua_pushcfunction(L, l->func);
		lua_setfield(L, -2, l->name);
	}
}

int luax_insist(lua_State *L, int idx, const char *k)
{
	if (idx < 0 && idx > LUA_REGISTRYINDEX)
		idx += lua_gettop(L) + 1;
	lua_getfield(L, idx, k);
	if (!lua_istable(L, -1))
	{
		lua_pop(L, 1);
		lua_newtable(L);
		lua_pushvalue(L, -1);
		lua_setfield(L, idx, k);
	}
	return 1;
}

int luax_insistglobal(lua_State *L, const char *k)
{
	lua_getglobal(L, k);
	if (!lua_istable(L, -1))
	{
		lua_pop(L, 1);
		lua_newtable(L);
		lua_pushvalue(L, -1);
		lua_setglobal(L, k);
	}
	return 1;
}

int luax_insistregistry(lua_State *L, Registry r)
{
	if (r == REGISTRY_OBJECTS)
		return luax_insist(L, LUA_REGISTRYINDEX, "_loveobjects");
	return luaL_error(L, "Attempted to use invalid registry.");
}

int luax_getregistry(lua_State *L, Registry r)
{
	if (r == REGISTRY_OBJECTS)
	{
		lua_getfield(L, LUA_REGISTRYINDEX, "_loveobjects");
		return 1;
	}
	return luaL_error(L, "Attempted to use invalid registry.");
}

static const char *MAIN_THREAD_KEY = "_love_mainthread";

lua_State *luax_getpinnedthread(lua_State *L)
{
	lua_getfield(L, LUA_REGISTRYINDEX, MAIN_THREAD_KEY);
	lua_State *thread = lua_tothread(L, -1);
	lua_pop(L, 1);
	return thread ? thread : L;
}

void luax_markdeprecated(lua_State *, const char *, APIType) {}
void luax_markdeprecated(lua_State *, const char *, APIType, DeprecationType, const char *) {}

extern "C" int luax_typerror(lua_State *L, int narg, const char *tname)
{
	int argtype = lua_type(L, narg);
	const char *argtname = nullptr;

	if (argtype == LUA_TUSERDATA && luaL_getmetafield(L, narg, "type") != 0)
	{
		lua_pushvalue(L, narg);
		if (lua_pcall(L, 1, 1, 0) == 0 && lua_type(L, -1) == LUA_TSTRING)
		{
			argtname = lua_tostring(L, -1);
			if (!Type::byName(argtname))
				argtname = nullptr;
		}
	}

	if (argtname == nullptr)
		argtname = lua_typename(L, argtype);

	const char *msg = lua_pushfstring(L, "%s expected, got %s", tname, argtname);
	return luaL_argerror(L, narg, msg);
}

int luax_enumerror(lua_State *L, const char *enumName, const char *value)
{
	return luaL_error(L, "Invalid %s: %s", enumName, value);
}

int luax_enumerror(lua_State *L, const char *enumName, const std::vector<std::string> &values, const char *value)
{
	std::string s;
	bool first = true;
	for (const auto &v : values)
	{
		s += first ? "'" : ", '";
		s += v;
		s += "'";
		first = false;
	}
	return luaL_error(L, "Invalid %s '%s', expected one of: %s", enumName, value, s.c_str());
}

size_t luax_objlen(lua_State *L, int ndx)
{
	return lua_objlen(L, ndx);
}

Type *luax_type(lua_State *L, int idx)
{
	return Type::byName(luaL_checkstring(L, idx));
}

int luax_register_module(lua_State *L, const WrappedModule &m)
{
	m.type->init();

	// the main thread, for Reference (luax_getpinnedthread)
	lua_getfield(L, LUA_REGISTRYINDEX, MAIN_THREAD_KEY);
	bool have = lua_isthread(L, -1);
	lua_pop(L, 1);
	if (!have)
	{
		lua_pushthread(L);
		lua_setfield(L, LUA_REGISTRYINDEX, MAIN_THREAD_KEY);
	}

	luax_insistglobal(L, "love");
	lua_newtable(L);
	if (m.functions != nullptr)
		luax_setfuncs(L, m.functions);
	if (m.types != nullptr)
		for (const lua_CFunction *t = m.types; *t != nullptr; t++)
			(*t)(L);

	lua_pushvalue(L, -1);
	lua_setfield(L, -3, m.name);        // love.physics = table

	lua_getfield(L, -2, "_modules");    // love._modules.physics = true, only when the wrapper made the table
	if (lua_istable(L, -1))
	{
		lua_pushboolean(L, 1);
		lua_setfield(L, -2, m.name);
	}
	lua_pop(L, 1);
	lua_remove(L, -2);                  // love

	Module::registerInstance(m.module);
	return 1;
}

int luax_register_type(lua_State *L, love::Type *type, ...)
{
	type->init();

	luax_getregistry(L, REGISTRY_OBJECTS);
	if (!lua_istable(L, -1))
	{
		lua_newtable(L);
		lua_replace(L, -2);
		lua_newtable(L);
		lua_pushliteral(L, "v");
		lua_setfield(L, -2, "__mode");
		lua_setmetatable(L, -2);
		lua_setfield(L, LUA_REGISTRYINDEX, "_loveobjects");
	}
	else
		lua_pop(L, 1);

	luaL_newmetatable(L, type->getName());

	lua_pushvalue(L, -1);
	lua_setfield(L, -2, "__index");

	lua_pushcfunction(L, w__gc);
	lua_setfield(L, -2, "__gc");

	lua_pushcfunction(L, w__eq);
	lua_setfield(L, -2, "__eq");

	lua_pushstring(L, type->getName());
	lua_pushcclosure(L, w__tostring, 1);
	lua_setfield(L, -2, "__tostring");

	lua_pushstring(L, type->getName());
	lua_pushcclosure(L, w__type, 1);
	lua_setfield(L, -2, "type");

	lua_pushcfunction(L, w__typeOf);
	lua_setfield(L, -2, "typeOf");

	lua_pushcfunction(L, w__release);
	lua_setfield(L, -2, "release");

	va_list fs;
	va_start(fs, type);
	for (const luaL_Reg *f = va_arg(fs, const luaL_Reg *); f; f = va_arg(fs, const luaL_Reg *))
		luax_setfuncs(L, f);
	va_end(fs);

	// getmetatable(object): a stand-in without cycles (a deepcopy that copies metatables ends at once)
	lua_newtable(L);
	lua_pushvalue(L, -2);
	lua_pushcclosure(L, w__leafindex, 1);
	lua_setfield(L, -2, "__index");
	lua_getfield(L, -2, "__tostring");
	lua_setfield(L, -2, "__tostring");
	lua_getfield(L, -2, "__eq");
	lua_setfield(L, -2, "__eq");
	lua_setfield(L, -2, "__metatable");

	lua_pop(L, 1);
	return 0;
}

void luax_rawnewtype(lua_State *L, love::Type &type, love::Object *object)
{
	Proxy *u = (Proxy *)lua_newuserdata(L, sizeof(Proxy));

	object->retain();

	u->object = object;
	u->type = &type;

	luaL_newmetatable(L, type.getName());
	lua_getfield(L, -1, "__gc");
	bool has_gc = !lua_isnoneornil(L, -1);
	lua_pop(L, 1);
	if (!has_gc)
	{
		lua_pushcfunction(L, w__gc);
		lua_setfield(L, -2, "__gc");
	}
	lua_setmetatable(L, -2);
}

void luax_pushtype(lua_State *L, love::Type &type, love::Object *object)
{
	if (object == nullptr)
	{
		lua_pushnil(L);
		return;
	}

	luax_getregistry(L, REGISTRY_OBJECTS);
	if (lua_isnoneornil(L, -1))
	{
		lua_pop(L, 1);
		return luax_rawnewtype(L, type, object);
	}

	lua_pushlightuserdata(L, object);
	lua_rawget(L, -2);

	if (lua_type(L, -1) != LUA_TUSERDATA)
	{
		lua_pop(L, 1);
		luax_rawnewtype(L, type, object);
		lua_pushlightuserdata(L, object);
		lua_pushvalue(L, -2);
		lua_rawset(L, -4);
	}

	lua_remove(L, -2);
}

bool luax_istype(lua_State *L, int idx, love::Type &type)
{
	if (lua_type(L, idx) != LUA_TUSERDATA)
		return false;
	Proxy *p = (Proxy *) lua_touserdata(L, idx);
	if (p->type != nullptr)
		return p->type->isa(type);
	return false;
}

} // love

// ---- PSPURP: libstdc++ trimmed for the PSP ----------------------------------------------------------------------
// The default terminate handler demangles the exception's type name: libstdc++'s demangler is 56 KB of code. An
// uncaught exception reports the mangled name instead.
extern "C" char *__cxa_demangle(const char *, char *, size_t *, int *status)
{
	if (status) *status = -2;
	return nullptr;
}

namespace __gnu_cxx { void __freeres(); }

// main.c calls this first thing: libstdc++ mallocs an emergency pool for exceptions thrown while out of memory at
// start-up (tens of KB the PSP heap needs more). Exceptions are still allocated with malloc.
extern "C" void psp_cxx_freeres(void)
{
	__gnu_cxx::__freeres();
}
