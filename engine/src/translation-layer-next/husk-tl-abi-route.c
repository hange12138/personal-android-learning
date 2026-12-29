/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ABI routing — see husk-tl-abi-route.h. Reserved 32-bit plugin seam. */
#include "husk-tl-abi-route.h"

#include <stdlib.h>
#include <string.h>

husk_abi_route_t husk_abi_route(void) {
    const char *route = getenv("TL_ABI_ROUTE");
    if (route && strcmp(route, "arm32-plugin") == 0)
        return HUSK_ABI_ROUTE_ARM32_PLUGIN;
    return HUSK_ABI_ROUTE_ARM64;
}

const char *husk_abi_route_name(void) {
    return husk_abi_route() == HUSK_ABI_ROUTE_ARM32_PLUGIN
               ? "arm32-plugin"
               : "arm64";
}

const char *husk_android32_plugin_dir(void) {
    const char *dir = getenv("TL_ANDROID32_PLUGIN");
    return (dir && dir[0]) ? dir : NULL;
}

bool husk_abi_is_32bit(const char *abi) {
    return abi && (strcmp(abi, "armeabi-v7a") == 0 ||
                   strcmp(abi, "armeabi") == 0);
}
