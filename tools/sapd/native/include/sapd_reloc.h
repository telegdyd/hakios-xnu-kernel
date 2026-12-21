/*
 * sapd_reloc.h — Packed, versioned binary .reloc sidecar format
 *
 * Written offline by the asset preparation tool (T1.1) and read with zero
 * heap churn by the native Mach-O loader (T1.2). All multi-byte fields are
 * little-endian (matching both x86_64 hosts and arm64 Darwin targets).
 */
#ifndef SAPD_RELOC_H
#define SAPD_RELOC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAPD_RELOC_MAGIC   0x43525053u /* "SPRC" in little-endian */
#define SAPD_RELOC_VERSION 1u

/* Header flags */
#define SAPD_RELOC_FLAG_PAC_STRIPPED     (1u << 0)
#define SAPD_RELOC_FLAG_HAS_SHARED_CACHE (1u << 1)
#define SAPD_RELOC_FLAG_HAS_KERNEL_BASE  (1u << 2)

/* Bind entry flags */
#define SAPD_BIND_FLAG_WEAK (1u << 0)

/* Shared-cache patch kinds (for AppleMediaServices macOS 27 references) */
#define SAPD_SC_PATCH_FUNC 1u
#define SAPD_SC_PATCH_SLOT 2u

#pragma pack(push, 1)

typedef struct sapd_reloc_header {
    uint32_t magic;                /* SAPD_RELOC_MAGIC */
    uint32_t version;              /* SAPD_RELOC_VERSION */
    uint32_t flags;                /* SAPD_RELOC_FLAG_* bitmask */
    uint32_t total_size;           /* Full byte size of the sidecar file */

    uint64_t image_base;           /* Preferred/original Mach-O base address */
    uint64_t image_span;           /* Total virtual span from image_base */
    uint64_t required_page_offset; /* e.g. 0x510 for FairPlayIOKit, else 0 */
    uint64_t kernel_base;          /* e.g. 0xfffffe0007004000 for FairPlayIOKit */

    uint32_t segments_off;
    uint32_t segments_count;

    uint32_t rebases_off;
    uint32_t rebases_count;

    uint32_t binds_off;
    uint32_t binds_count;

    uint32_t sc_patches_off;
    uint32_t sc_patches_count;

    uint32_t kcache_rebases_off;
    uint32_t kcache_rebases_count;

    uint32_t exports_off;
    uint32_t exports_count;

    uint32_t strtab_off;
    uint32_t strtab_size;
} sapd_reloc_header_t;

typedef struct sapd_reloc_segment {
    char     name[16];  /* Segment name, NUL-padded (e.g. "__TEXT") */
    uint64_t vmaddr;    /* Original segment vmaddr */
    uint64_t vmsize;    /* Segment virtual size */
    uint64_t fileoff;   /* File offset in pre-stripped Mach-O */
    uint64_t filesize;  /* Bytes present in file */
    uint32_t maxprot;   /* Mach-O VM_PROT_* */
    uint32_t initprot;  /* Mach-O VM_PROT_* */
    uint32_t flags;     /* Segment flags */
    uint32_t reserved;
} sapd_reloc_segment_t;

typedef struct sapd_reloc_rebase {
    uint64_t seg_offset;    /* Location to patch, relative to image_base */
    uint64_t target_offset; /* Target address, relative to image_base (or kernel_base) */
} sapd_reloc_rebase_t;

typedef struct sapd_reloc_bind {
    uint64_t seg_offset;    /* Location to patch, relative to image_base */
    int64_t  addend;        /* Signed addend added to resolved symbol address */
    uint32_t sym_name_off;  /* Byte offset into strtab (NUL-terminated) */
    uint32_t flags;         /* SAPD_BIND_FLAG_* */
} sapd_reloc_bind_t;

typedef struct sapd_reloc_sc_patch {
    uint64_t orig_addr;     /* Absolute macOS 27 shared-cache address */
    uint32_t sym_name_off;  /* Byte offset into strtab (NUL-terminated) */
    uint32_t kind;          /* SAPD_SC_PATCH_FUNC or SAPD_SC_PATCH_SLOT */
} sapd_reloc_sc_patch_t;

typedef struct sapd_reloc_export {
    uint64_t offset;        /* Export offset relative to image_base */
    uint32_t name_off;      /* Byte offset into strtab (NUL-terminated) */
    uint32_t flags;         /* Reserved (0) */
} sapd_reloc_export_t;

#pragma pack(pop)

_Static_assert(sizeof(sapd_reloc_header_t) == 104, "sapd_reloc_header_t size changed");
_Static_assert(sizeof(sapd_reloc_segment_t) == 64, "sapd_reloc_segment_t size changed");
_Static_assert(sizeof(sapd_reloc_rebase_t) == 16, "sapd_reloc_rebase_t size changed");
_Static_assert(sizeof(sapd_reloc_bind_t) == 24, "sapd_reloc_bind_t size changed");
_Static_assert(sizeof(sapd_reloc_sc_patch_t) == 16, "sapd_reloc_sc_patch_t size changed");
_Static_assert(sizeof(sapd_reloc_export_t) == 16, "sapd_reloc_export_t size changed");

static inline const char *sapd_reloc_str(const sapd_reloc_header_t *hdr, uint32_t name_off) {
    if (!hdr || name_off >= hdr->strtab_size) {
        return "";
    }
    return (const char *)hdr + hdr->strtab_off + name_off;
}

#ifdef __cplusplus
}
#endif

#endif /* SAPD_RELOC_H */
