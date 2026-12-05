#pragma once

// Kiln C API for other mods. Kiln.dll exports these functions; load them with
// GetProcAddress(GetModuleHandleW(L"Kiln.dll"), "kiln_api_version") and so on, so your mod still runs without Kiln.
// Strings are UTF-8. Unless noted, the functions may be called from any thread.

#ifdef __cplusplus
extern "C" {
#endif

// API version (1). Later versions only add functions.
typedef int (*kiln_api_version_fn)(void);

// 1 when Kiln draws Java models (config "enabled"), otherwise 0.
typedef int (*kiln_enabled_fn)(void);

// Writes the active Java packs (" + " between names, lowest first) into buf, NUL-terminated and cut to size.
// Returns the full length without the NUL, so a call with size 0 asks how large buf must be.
typedef int (*kiln_active_packs_fn)(char* buf, int size);

// 1 when Kiln draws the Bedrock block (for example "minecraft:glass") with a Java model.
typedef int (*kiln_draws_block_fn)(char const* bedrockName);

// Asks the game to reload resource packs, as F3+R does. Main thread only. Returns 1 when the request was taken.
typedef int (*kiln_request_reload_fn)(void);

// 1 while a reload started by Kiln is still running.
typedef int (*kiln_reload_busy_fn)(void);

#ifdef __cplusplus
}
#endif
