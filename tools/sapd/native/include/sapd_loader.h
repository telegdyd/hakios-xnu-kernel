/*
 * sapd_loader.h — Native ARM64 Mach-O mmap loader API (T1.2)
 */
#ifndef SAPD_LOADER_H
#define SAPD_LOADER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* FairPlayIOKit must preserve its original 0x510 intra-page offset for ADRP. */
#define SAPD_FAIRPLAY_KEXT_PAGE_OFFSET 0x510ULL

/* Opaque handle for a loaded Mach-O image. */
typedef struct sapd_image sapd_image_t;

/*
 * Callback invoked by the loader for each bound symbol import (and shared-cache
 * function/slot patch). Returns the resolved host/shim address, or NULL if
 * unresolved.
 */
typedef void *(*sapd_sym_resolver_fn)(void *ctx, const char *name);

/*
 * Load a pre-stripped ARM64 Mach-O image together with its .reloc sidecar.
 *
 * path                 - Path to the PAC-stripped Mach-O file on disk.
 * reloc_path           - Path to the matching .reloc sidecar file.
 * required_page_offset - Required offset within a 16 KB page (0 if none;
 *                        SAPD_FAIRPLAY_KEXT_PAGE_OFFSET for FairPlayIOKit).
 * resolver             - Symbol resolver callback for binds/patches.
 * resolver_ctx         - Opaque context passed to resolver.
 *
 * Returns a loaded image handle on success, or NULL on failure.
 */
sapd_image_t *sapd_image_load(const char *path,
                              const char *reloc_path,
                              uint64_t required_page_offset,
                              sapd_sym_resolver_fn resolver,
                              void *resolver_ctx);

/*
 * Look up an exported symbol offset (relative to the image base) from the
 * image's .reloc export table. Returns 0 if not found.
 */
uint64_t sapd_image_export(const sapd_image_t *img, const char *name);

/*
 * Convert an offset (relative to the image base) to a live virtual address.
 * Returns NULL if img is NULL or the offset is outside the mapped span.
 */
void *sapd_image_addr(const sapd_image_t *img, uint64_t offset);

/* Base address where the image is mapped, or NULL if img is NULL. */
void *sapd_image_base(const sapd_image_t *img);

/* Total mapped virtual span in bytes, or 0 if img is NULL. */
size_t sapd_image_span(const sapd_image_t *img);

/* Unmap all regions and free resources associated with img. Safe on NULL. */
void sapd_image_unload(sapd_image_t *img);

#ifdef __cplusplus
}
#endif

#endif /* SAPD_LOADER_H */
