#pragma once

#include <stdint.h>

#define SN2_ABI_VERSION 1u

#ifdef __cplusplus
extern "C" {
#endif

typedef enum Sn2LogLevel {
    SN2_LOG_TRACE = 0,
    SN2_LOG_DEBUG = 1,
    SN2_LOG_INFO = 2,
    SN2_LOG_WARN = 3,
    SN2_LOG_ERROR = 4
} Sn2LogLevel;

typedef void (*Sn2CommandFn)(int argc, const char* const* argv, void* user);
typedef void (*Sn2DrawFn)(void* draw_list, void* io, void* user);
typedef void (*Sn2WorldTickFn)(void* world, int tick_type, float delta_seconds, void* user);

typedef struct Sn2Api {
    uint32_t struct_size;
    uint32_t abi_version;
    const char* (*loader_version)(void);
    void (*log)(int level, const char* message);
    int (*register_command)(const char* name, const char* help, Sn2CommandFn fn, void* user);
    /* Hooks are owned by the calling plugin; return 0 on success. */
    int (*hook_install)(const char* name, void* target, void* detour, void** original);
    int (*hook_remove)(void* target);
    void (*print)(const char* text);
    int (*register_draw)(Sn2DrawFn fn, void* user);
    /* Returns the address of a known symbol, or NULL if unknown/unavailable. */
    void* (*resolve_symbol)(const char* name);
    /* Loader-owned UWorld::Tick dispatcher; several plugins may register. */
    int (*register_world_tick)(Sn2WorldTickFn fn, void* user);
} Sn2Api;

typedef int (*Sn2PluginEntryFn)(const Sn2Api* api);

#ifdef __cplusplus
}
#endif

#define SN2_PLUGIN_ENTRY_NAME "SN2_PluginEntry"

#ifdef __cplusplus
#define SN2_PLUGIN_EXPORT extern "C" __declspec(dllexport)
#else
#define SN2_PLUGIN_EXPORT __declspec(dllexport)
#endif

#define SN2_PLUGIN_ENTRY(api_ptr) \
    SN2_PLUGIN_EXPORT int SN2_PluginEntry(const Sn2Api* api_ptr)
