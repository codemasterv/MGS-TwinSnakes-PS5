/* Loading the native game module: dlopen on Linux and macOS, LoadLibrary
 * on Windows, behind one set of names so module.c is written once. */
#ifndef MGS_DYNLIB_H
#define MGS_DYNLIB_H

#if defined(MGS_STATIC_MODULE)
/* The module is linked into the program (the PS5 build: a payload cannot
 * load a shared object). "Opening" it always succeeds and a lookup is a
 * table of the names module.exports lists. */
#include <string.h>
struct ModDesc;
extern const struct ModDesc* staticrecomp_get_module(void);
extern void ppc_set_mem_write_journal(void);
extern void mgs_dispatch_set_patch_hook(void);
extern void mgs_dispatch_patched_calls(void);
extern void mgs_dispatch_set_vmem(void);
extern void mgs_dispatch_set_patch_query(void);
extern void dolrecomp_msr_ee_exit_wanted(void);
extern void mgs_dispatch_fpu_switches(void);
static inline void* mgs_dlopen(const char* path) { (void)path; return (void*)1; }
static inline void* mgs_dlsym(void* handle, const char* name)
{
    static const struct { const char* name; void* addr; } k[] = {
        { "staticrecomp_get_module",       (void*)staticrecomp_get_module },
        { "ppc_set_mem_write_journal",     (void*)ppc_set_mem_write_journal },
        { "mgs_dispatch_set_patch_hook",   (void*)mgs_dispatch_set_patch_hook },
        { "mgs_dispatch_patched_calls",    (void*)mgs_dispatch_patched_calls },
        { "mgs_dispatch_set_vmem",         (void*)mgs_dispatch_set_vmem },
        { "mgs_dispatch_set_patch_query",  (void*)mgs_dispatch_set_patch_query },
        { "dolrecomp_msr_ee_exit_wanted",  (void*)dolrecomp_msr_ee_exit_wanted },
        { "mgs_dispatch_fpu_switches",     (void*)mgs_dispatch_fpu_switches },
    };
    (void)handle;
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i)
        if (!strcmp(k[i].name, name)) return k[i].addr;
    return NULL;
}
static inline void mgs_dlclose(void* handle) { (void)handle; }
static inline const char* mgs_dlerror(void) { return "symbol not linked into this build"; }
#elif defined(_WIN32)
#include <windows.h>
#include <stdio.h>
static inline void* mgs_dlopen(const char* path)
{
    return (void*)LoadLibraryA(path);
}
static inline void* mgs_dlsym(void* handle, const char* name)
{
    return (void*)GetProcAddress((HMODULE)handle, name);
}
static inline void mgs_dlclose(void* handle) { FreeLibrary((HMODULE)handle); }
static inline const char* mgs_dlerror(void)
{
    static char buf[64];
    snprintf(buf, sizeof buf, "Windows error %lu", (unsigned long)GetLastError());
    return buf;
}
#else
#include <dlfcn.h>
static inline void* mgs_dlopen(const char* path) { return dlopen(path, RTLD_NOW | RTLD_LOCAL); }
static inline void* mgs_dlsym(void* handle, const char* name) { return dlsym(handle, name); }
static inline void mgs_dlclose(void* handle) { dlclose(handle); }
static inline const char* mgs_dlerror(void) { return dlerror(); }
#endif

#endif
