/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ABI routing — reserved interface for 32-bit (armeabi-v7a) support as a
 * separate, optional plugin (Android32.framework, dropped into LC's
 * plugin folder by the user; no cloud download). The 32-bit translator
 * itself is not implemented here yet — note husk-tl-arm32.* already
 * contains an in-tree ARM32 interpreter the future plugin can build on.
 *
 * Contract (docs/PLUGIN-32BIT.md):
 *   Host detects APK ABIs at import (lib/<abi>/), marks 32-bit-only apps,
 *   discovers the plugin locally, dlopens it and verifies:
 *     int32_t lc_android32_abi_version(void);              // == 1
 *     int32_t lc_android32_init(const char *engine_dir);   // 0 = ok
 *   Reserved launch entry, signature mirrors husk_java_launch:
 *     bool lc_android32_launch(const char *apk, const char *data_dir,
 *                              void *metal_layer, int width, int height,
 *                              const char *angle_path, const char *ca_path);
 *   Before a 32-bit launch the host sets TL_ABI_ROUTE=arm32-plugin and
 *   TL_ANDROID32_PLUGIN=<plugin folder>. Engine code that loads native
 *   libraries consults husk_abi_route() to decide whether ELF32 images
 *   may be handed to the plugin's translator instead of rejected.
 */
#ifndef HUSK_TL_ABI_ROUTE_H
#define HUSK_TL_ABI_ROUTE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HUSK_ABI_ROUTE_ARM64 = 0,       /* normal route (incl. pure-Java apps) */
    HUSK_ABI_ROUTE_ARM32_PLUGIN = 1 /* 32-bit app via Android32 plugin */
} husk_abi_route_t;

/* Current route from TL_ABI_ROUTE (host-set before launch). */
husk_abi_route_t husk_abi_route(void);
/* "arm64" / "arm32-plugin" — for logs. */
const char *husk_abi_route_name(void);
/* Plugin folder from TL_ANDROID32_PLUGIN, or NULL when not set. */
const char *husk_android32_plugin_dir(void);
/* True when `abi` (e.g. "armeabi-v7a") needs the 32-bit plugin. */
bool husk_abi_is_32bit(const char *abi);

#ifdef __cplusplus
}
#endif

#endif
