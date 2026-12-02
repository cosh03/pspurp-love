/* PSPURP: minimal Module (LÖVE common/Module.cpp, zlib): only the physics module registers. */
#include "Module.h"
#include <cstring>
namespace love
{
love::Type Module::type("Module", &Object::type);
Module *Module::instances[] = {};
Module::Module() {}
Module::~Module()
{
	for (int i = 0; i < (int) M_MAX_ENUM; i++)
		if (instances[i] == this) instances[i] = nullptr;
}
void Module::registerInstance(Module *instance)
{
	if (instance == nullptr) return;
	ModuleType t = instance->getModuleType();
	Module *old = instances[t];
	if (old == instance) return;
	instances[t] = instance;
	if (old) old->release();
}
Module *Module::getInstance(const std::string &name)
{
	for (int i = 0; i < (int) M_MAX_ENUM; i++)
		if (instances[i] && name == instances[i]->getName()) return instances[i];
	return nullptr;
}
} // love
