/*
 * ModMenu C API, version 2.
 *
 * Lets another mod give ModMenu a settings screen, point the Config button
 * at its own menu, add command buttons, or add metadata at run time. It is a
 * plain C ABI looked up at run time, so a mod never links against ModMenu and
 * keeps working when ModMenu is not installed:
 *
 *     HMODULE menu = GetModuleHandleW(L"ModMenu.dll");
 *     ModMenu_GetApiFn getApi = menu ? (ModMenu_GetApiFn)GetProcAddress(menu, "ModMenu_GetApi") : NULL;
 *     ModMenuApi const* api = getApi ? getApi(2) : NULL;
 *     if (api) api->setExternalScreen("MyMod", openMyMenu, NULL);
 *
 * The function table has the same layout as ModMenuBE's API v2, so one
 * integration serves both menus; only the module name differs.
 *
 *  - `mod` is the "name" in your manifest.json.
 *  - Strings are UTF-8 and copied.
 *  - Registration may happen on any thread.
 *  - get/set/action callbacks run on the game's render thread while the menu
 *    is open: keep them short and thread-safe. A callback that faults turns
 *    the screen off instead of crashing the game.
 *  - Functions return 1 on success and 0 on failure.
 */
#ifndef MODMENU_API_H
#define MODMENU_API_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MODMENU_API_VERSION 2u

typedef int (*ModMenuGetBoolFn)(void* user);
typedef void (*ModMenuSetBoolFn)(void* user, int value);
typedef int64_t (*ModMenuGetIntFn)(void* user);
typedef void (*ModMenuSetIntFn)(void* user, int64_t value);
typedef double (*ModMenuGetFloatFn)(void* user);
typedef void (*ModMenuSetFloatFn)(void* user, double value);
/* Writes at most `capacity` bytes, including the terminating zero. */
typedef void (*ModMenuGetStringFn)(void* user, char* out, uint32_t capacity);
typedef void (*ModMenuSetStringFn)(void* user, char const* value);
typedef void (*ModMenuActionFn)(void* user);

typedef struct ModMenuApi {
    uint32_t version;     /* API version of this table */
    uint32_t structSize;  /* sizeof(ModMenuApi) on ModMenu's side */

    /* Starts or replaces the settings screen of `mod`. `title` may be NULL. */
    int (*beginScreen)(char const* mod, char const* title);
    /* Starts a tab; later options go into it. Without one, a "General" tab is used. */
    int (*addCategory)(char const* mod, char const* id, char const* title);
    /* A heading line in the current tab. */
    int (*addHeader)(char const* mod, char const* text);
    int (*addBool)(char const* mod, char const* id, char const* label, char const* tooltip,
                   ModMenuGetBoolFn get, ModMenuSetBoolFn set, void* user);
    int (*addInt)(char const* mod, char const* id, char const* label, char const* tooltip,
                  int64_t min, int64_t max, ModMenuGetIntFn get, ModMenuSetIntFn set, void* user);
    /* step <= 0: continuous. format: printf style, NULL for "%.2f". */
    int (*addFloat)(char const* mod, char const* id, char const* label, char const* tooltip,
                    double min, double max, double step, char const* format,
                    ModMenuGetFloatFn get, ModMenuSetFloatFn set, void* user);
    int (*addString)(char const* mod, char const* id, char const* label, char const* tooltip,
                     uint32_t maxBytes, ModMenuGetStringFn get, ModMenuSetStringFn set, void* user);
    /* `choices` is zero-separated and ends with two zeros: "Low\0High\0\0". Values are indices. */
    int (*addEnum)(char const* mod, char const* id, char const* label, char const* tooltip,
                   char const* choices, ModMenuGetIntFn get, ModMenuSetIntFn set, void* user);
    int (*addButton)(char const* mod, char const* id, char const* label, char const* tooltip,
                     ModMenuActionFn onClick, void* user);
    /* Called when the player leaves the screen. */
    int (*setOnSave)(char const* mod, ModMenuActionFn onSave, void* user);
    /* The Config button closes ModMenu and calls `open` (your own menu). */
    int (*setExternalScreen)(char const* mod, ModMenuActionFn open, void* user);
    /* JSON object merged over the mod's metadata (same keys as modmenu.json). */
    int (*setMetadata)(char const* mod, char const* jsonObject);
    /* Removes everything `mod` registered. */
    int (*unregister)(char const* mod);
    /* `mod` may be NULL; otherwise it is selected (and configured when openConfig != 0). */
    int (*openMenu)(char const* mod, int openConfig);
    int (*closeMenu)(void);
    int (*isMenuOpen)(void);

    /* Version 2. A command button: `command` has no leading slash; it is
     * typed into the chat and sent. `label` and `description` may be NULL. */
    int (*addCommand)(char const* mod, char const* command, char const* label, char const* description);
} ModMenuApi;

/* Returns NULL when ModMenu is older than `minVersion`. */
typedef ModMenuApi const* (*ModMenu_GetApiFn)(uint32_t minVersion);

#ifdef __cplusplus
}
#endif

#endif /* MODMENU_API_H */
