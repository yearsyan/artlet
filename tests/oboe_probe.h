#pragma once
#include <dlfcn.h>
#include <stdio.h>

static const char* oboe_probe(void) {
    void* lib = dlopen("/data/user/0/dev.artlet.factorytest/liboboe_probe.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return dlerror();
    const char* (*run)(void) = dlsym(lib, "oboe_probe");
    const char* issue = run ? run() : "Oboe client symbol";
    static char message[128];
    if (issue) snprintf(message, sizeof message, "%s", issue);
    if (dlclose(lib)) return "Oboe close DSO";
    return issue ? message : NULL;
}
