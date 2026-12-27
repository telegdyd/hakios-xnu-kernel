/*
 * loader.c — Native ARM64 Mach-O mmap loader + relocator (T1.2)
 *
 * Loads a pre-stripped (PAC-free) ARM64 Mach-O image alongside its packed
 * .reloc sidecar (sapd_reloc.h) at a dynamic 16 KB-aligned userland base,
 * preserving any required intra-page offset (e.g. 0x510 for FairPlayIOKit).
 */
#include "sapd_loader.h"
#include "sapd_reloc.h"

#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define SAPD_PAGE_SIZE 0x4000ULL
#define SAPD_PAGE_MASK (SAPD_PAGE_SIZE - 1ULL)

/* Mach-O VM_PROT_* flags */
#define SAPD_VM_PROT_READ    1u
#define SAPD_VM_PROT_WRITE   2u
#define SAPD_VM_PROT_EXECUTE 4u

struct sapd_image {
    uint8_t *reserve_base;
    size_t   reserve_size;
    uint8_t *loaded_base;
    size_t   span;

    const sapd_reloc_header_t *reloc_hdr;
    void    *reloc_map;
    size_t   reloc_size;
};

static int vm_prot_to_mmap_prot(uint32_t vm_prot) {
    int p = 0;
    if (vm_prot & SAPD_VM_PROT_READ) {
        p |= PROT_READ;
    }
    if (vm_prot & SAPD_VM_PROT_WRITE) {
        p |= PROT_WRITE;
    }
    if (vm_prot & SAPD_VM_PROT_EXECUTE) {
        p |= PROT_EXEC;
    }
    return p;
}

static size_t align_up_page(size_t n) {
    return (n + (size_t)SAPD_PAGE_MASK) & ~(size_t)SAPD_PAGE_MASK;
}

static bool check_table_bounds(uint32_t total_size,
                               uint32_t off,
                               uint32_t count,
                               size_t elem_size) {
    if (count == 0) {
        return off <= total_size;
    }
    if (off > total_size) {
        return false;
    }
    uint64_t bytes = (uint64_t)count * (uint64_t)elem_size;
    if (bytes > (uint64_t)(total_size - off)) {
        return false;
    }
    return true;
}

static bool validate_reloc(const sapd_reloc_header_t *hdr, size_t file_size) {
    if (file_size < sizeof(sapd_reloc_header_t)) {
        fprintf(stderr, "sapd_loader: reloc file too small (%zu)\n", file_size);
        return false;
    }
    if (hdr->magic != SAPD_RELOC_MAGIC) {
        fprintf(stderr, "sapd_loader: bad reloc magic 0x%08x\n", hdr->magic);
        return false;
    }
    if (hdr->version != SAPD_RELOC_VERSION) {
        fprintf(stderr, "sapd_loader: unsupported reloc version %u\n", hdr->version);
        return false;
    }
    if (hdr->total_size < sizeof(sapd_reloc_header_t) ||
        (size_t)hdr->total_size > file_size) {
        fprintf(stderr, "sapd_loader: bad reloc total_size %u (file %zu)\n",
                hdr->total_size, file_size);
        return false;
    }
    if (!check_table_bounds(hdr->total_size, hdr->segments_off,
                            hdr->segments_count, sizeof(sapd_reloc_segment_t)) ||
        !check_table_bounds(hdr->total_size, hdr->rebases_off,
                            hdr->rebases_count, sizeof(sapd_reloc_rebase_t)) ||
        !check_table_bounds(hdr->total_size, hdr->binds_off,
                            hdr->binds_count, sizeof(sapd_reloc_bind_t)) ||
        !check_table_bounds(hdr->total_size, hdr->sc_patches_off,
                            hdr->sc_patches_count, sizeof(sapd_reloc_sc_patch_t)) ||
        !check_table_bounds(hdr->total_size, hdr->kcache_rebases_off,
                            hdr->kcache_rebases_count, sizeof(sapd_reloc_rebase_t)) ||
        !check_table_bounds(hdr->total_size, hdr->exports_off,
                            hdr->exports_count, sizeof(sapd_reloc_export_t)) ||
        !check_table_bounds(hdr->total_size, hdr->strtab_off,
                            hdr->strtab_size, 1u)) {
        fprintf(stderr, "sapd_loader: reloc section table out of bounds\n");
        return false;
    }
    return true;
}

static ssize_t pread_all(int fd, void *buf, size_t len, off_t offset) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, p + done, len - done, offset + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            break;
        }
        done += (size_t)n;
    }
    return (ssize_t)done;
}

static bool seg_name_eq(const sapd_reloc_segment_t *seg, const char *name) {
    return strncmp(seg->name, name, sizeof(seg->name)) == 0;
}

sapd_image_t *sapd_image_load(const char *path,
                              const char *reloc_path,
                              uint64_t required_page_offset,
                              sapd_sym_resolver_fn resolver,
                              void *resolver_ctx) {
    if (!path || !reloc_path) {
        return NULL;
    }

    int reloc_fd = open(reloc_path, O_RDONLY);
    if (reloc_fd < 0) {
        fprintf(stderr, "sapd_loader: open(%s) failed: %s\n", reloc_path, strerror(errno));
        return NULL;
    }

    struct stat rst;
    if (fstat(reloc_fd, &rst) != 0 || rst.st_size <= 0) {
        fprintf(stderr, "sapd_loader: fstat(%s) failed\n", reloc_path);
        close(reloc_fd);
        return NULL;
    }

    size_t reloc_size = (size_t)rst.st_size;
    void *reloc_map = mmap(NULL, reloc_size, PROT_READ, MAP_PRIVATE, reloc_fd, 0);
    close(reloc_fd);
    if (reloc_map == MAP_FAILED) {
        fprintf(stderr, "sapd_loader: mmap(%s) failed: %s\n", reloc_path, strerror(errno));
        return NULL;
    }

    const sapd_reloc_header_t *hdr = (const sapd_reloc_header_t *)reloc_map;
    if (!validate_reloc(hdr, reloc_size)) {
        munmap(reloc_map, reloc_size);
        return NULL;
    }

    const sapd_reloc_segment_t *segs =
        (const sapd_reloc_segment_t *)((const uint8_t *)hdr + hdr->segments_off);

    uint64_t span = hdr->image_span;
    for (uint32_t i = 0; i < hdr->segments_count; i++) {
        if (segs[i].vmsize == 0 || segs[i].vmaddr < hdr->image_base) {
            continue;
        }
        uint64_t end = (segs[i].vmaddr - hdr->image_base) + segs[i].vmsize;
        if (end > span) {
            span = end;
        }
    }
    if (span == 0) {
        fprintf(stderr, "sapd_loader: image span is 0 for %s\n", path);
        munmap(reloc_map, reloc_size);
        return NULL;
    }

    uint64_t req_off = (required_page_offset != 0 ? required_page_offset
                                                  : hdr->required_page_offset) &
                       SAPD_PAGE_MASK;

    size_t reserve_size = align_up_page((size_t)span + (size_t)SAPD_PAGE_SIZE);
    void *reserve_base = mmap(NULL, reserve_size, PROT_NONE,
                              MAP_PRIVATE | MAP_ANON, -1, 0);
    if (reserve_base == MAP_FAILED) {
        fprintf(stderr, "sapd_loader: reserve mmap(%zu) failed: %s\n",
                reserve_size, strerror(errno));
        munmap(reloc_map, reloc_size);
        return NULL;
    }

    uintptr_t rb = (uintptr_t)reserve_base;
    uintptr_t cur_off = rb & SAPD_PAGE_MASK;
    uintptr_t delta = (req_off >= cur_off)
                          ? (req_off - cur_off)
                          : (SAPD_PAGE_SIZE - cur_off + req_off);
    uint8_t *loaded_base = (uint8_t *)(rb + delta);

    int img_fd = open(path, O_RDONLY);
    if (img_fd < 0) {
        fprintf(stderr, "sapd_loader: open(%s) failed: %s\n", path, strerror(errno));
        munmap(reserve_base, reserve_size);
        munmap(reloc_map, reloc_size);
        return NULL;
    }

    struct stat ist;
    if (fstat(img_fd, &ist) != 0 || ist.st_size <= 0) {
        fprintf(stderr, "sapd_loader: fstat(%s) failed\n", path);
        close(img_fd);
        munmap(reserve_base, reserve_size);
        munmap(reloc_map, reloc_size);
        return NULL;
    }

    sapd_image_t *img = (sapd_image_t *)calloc(1, sizeof(sapd_image_t));
    if (!img) {
        close(img_fd);
        munmap(reserve_base, reserve_size);
        munmap(reloc_map, reloc_size);
        return NULL;
    }
    img->reserve_base = (uint8_t *)reserve_base;
    img->reserve_size = reserve_size;
    img->loaded_base = loaded_base;
    img->span = (size_t)span;
    img->reloc_hdr = hdr;
    img->reloc_map = reloc_map;
    img->reloc_size = reloc_size;

    uint32_t seg_count = hdr->segments_count;
    bool *seg_rw_temp = seg_count > 0 ? (bool *)calloc(seg_count, sizeof(bool)) : NULL;
    if (seg_count > 0 && !seg_rw_temp) {
        close(img_fd);
        sapd_image_unload(img);
        return NULL;
    }

    for (uint32_t i = 0; i < seg_count; i++) {
        const sapd_reloc_segment_t *seg = &segs[i];
        if (seg->vmsize == 0) {
            continue;
        }
        if (seg->vmaddr < hdr->image_base) {
            fprintf(stderr, "sapd_loader: segment %.16s below image_base\n", seg->name);
            free(seg_rw_temp);
            close(img_fd);
            sapd_image_unload(img);
            return NULL;
        }
        uint64_t rel_vm = seg->vmaddr - hdr->image_base;
        if (rel_vm > span || seg->vmsize > span - rel_vm) {
            fprintf(stderr, "sapd_loader: segment %.16s exceeds span\n", seg->name);
            free(seg_rw_temp);
            close(img_fd);
            sapd_image_unload(img);
            return NULL;
        }
        if (seg->filesize > 0 &&
            (seg->fileoff > (uint64_t)ist.st_size ||
             seg->filesize > (uint64_t)ist.st_size - seg->fileoff)) {
            fprintf(stderr, "sapd_loader: segment %.16s exceeds file size\n", seg->name);
            free(seg_rw_temp);
            close(img_fd);
            sapd_image_unload(img);
            return NULL;
        }

        uintptr_t seg_va = (uintptr_t)loaded_base + (uintptr_t)rel_vm;
        uintptr_t seg_va_page = seg_va & ~SAPD_PAGE_MASK;
        size_t seg_page_pad = (size_t)(seg_va - seg_va_page);
        size_t map_len = align_up_page(seg_page_pad + (size_t)seg->vmsize);
        int target_prot = vm_prot_to_mmap_prot(seg->initprot);

        bool needs_reloc_rw = (seg->initprot & SAPD_VM_PROT_WRITE) != 0 ||
                              seg_name_eq(seg, "__DATA_CONST") ||
                              seg_name_eq(seg, "__AUTH_CONST");
        if (needs_reloc_rw) {
            void *m = mmap((void *)seg_va_page, map_len,
                           PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_FIXED | MAP_ANON, -1, 0);
            if (m == MAP_FAILED) {
                fprintf(stderr, "sapd_loader: mmap RW %.16s failed: %s\n",
                        seg->name, strerror(errno));
                free(seg_rw_temp);
                close(img_fd);
                sapd_image_unload(img);
                return NULL;
            }
            if (seg->filesize > 0) {
                ssize_t got = pread_all(img_fd, (void *)seg_va,
                                        (size_t)seg->filesize, (off_t)seg->fileoff);
                if (got != (ssize_t)seg->filesize) {
                    fprintf(stderr, "sapd_loader: pread %.16s failed\n", seg->name);
                    free(seg_rw_temp);
                    close(img_fd);
                    sapd_image_unload(img);
                    return NULL;
                }
            }
        } else if (seg->filesize > 0 &&
                   (seg->fileoff & SAPD_PAGE_MASK) == seg_page_pad &&
                   seg->vmsize <= seg->filesize) {
            off_t aligned_off = (off_t)(seg->fileoff - seg_page_pad);
            void *m = mmap((void *)seg_va_page, map_len, target_prot,
                           MAP_PRIVATE | MAP_FIXED, img_fd, aligned_off);
            if (m == MAP_FAILED) {
                fprintf(stderr, "sapd_loader: file mmap %.16s failed: %s\n",
                        seg->name, strerror(errno));
                free(seg_rw_temp);
                close(img_fd);
                sapd_image_unload(img);
                return NULL;
            }
        } else {
            void *m = mmap((void *)seg_va_page, map_len,
                           PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_FIXED | MAP_ANON, -1, 0);
            if (m == MAP_FAILED) {
                fprintf(stderr, "sapd_loader: fallback mmap %.16s failed: %s\n",
                        seg->name, strerror(errno));
                free(seg_rw_temp);
                close(img_fd);
                sapd_image_unload(img);
                return NULL;
            }
            if (seg->filesize > 0) {
                ssize_t got = pread_all(img_fd, (void *)seg_va,
                                        (size_t)seg->filesize, (off_t)seg->fileoff);
                if (got != (ssize_t)seg->filesize) {
                    fprintf(stderr, "sapd_loader: pread fallback %.16s failed\n", seg->name);
                    free(seg_rw_temp);
                    close(img_fd);
                    sapd_image_unload(img);
                    return NULL;
                }
            }
            seg_rw_temp[i] = true;
        }
    }
    close(img_fd);

    /* Apply internal rebases */
    const sapd_reloc_rebase_t *rebases =
        (const sapd_reloc_rebase_t *)((const uint8_t *)hdr + hdr->rebases_off);
    for (uint32_t i = 0; i < hdr->rebases_count; i++) {
        uint64_t off = rebases[i].seg_offset;
        if (off + sizeof(uint64_t) > span) {
            fprintf(stderr, "sapd_loader: rebase[%u] offset 0x%llx out of span\n",
                    i, (unsigned long long)off);
            free(seg_rw_temp);
            sapd_image_unload(img);
            return NULL;
        }
        uint64_t val = (uint64_t)(uintptr_t)loaded_base + rebases[i].target_offset;
        memcpy(loaded_base + off, &val, sizeof(val));
    }

    /* Apply kernel-cache rebases (FairPlayIOKit) */
    const sapd_reloc_rebase_t *krebases =
        (const sapd_reloc_rebase_t *)((const uint8_t *)hdr + hdr->kcache_rebases_off);
    for (uint32_t i = 0; i < hdr->kcache_rebases_count; i++) {
        uint64_t off = krebases[i].seg_offset;
        if (off + sizeof(uint64_t) > span) {
            fprintf(stderr, "sapd_loader: kcache_rebase[%u] offset 0x%llx out of span\n",
                    i, (unsigned long long)off);
            free(seg_rw_temp);
            sapd_image_unload(img);
            return NULL;
        }
        uint64_t val = (uint64_t)(uintptr_t)loaded_base + krebases[i].target_offset;
        memcpy(loaded_base + off, &val, sizeof(val));
    }

    /* Apply symbol binds */
    const sapd_reloc_bind_t *binds =
        (const sapd_reloc_bind_t *)((const uint8_t *)hdr + hdr->binds_off);
    for (uint32_t i = 0; i < hdr->binds_count; i++) {
        uint64_t off = binds[i].seg_offset;
        if (off + sizeof(uint64_t) > span) {
            fprintf(stderr, "sapd_loader: bind[%u] offset 0x%llx out of span\n",
                    i, (unsigned long long)off);
            free(seg_rw_temp);
            sapd_image_unload(img);
            return NULL;
        }
        const char *name = sapd_reloc_str(hdr, binds[i].sym_name_off);
        void *addr = resolver ? resolver(resolver_ctx, name) : NULL;
        if (!addr && !(binds[i].flags & SAPD_BIND_FLAG_WEAK)) {
            fprintf(stderr, "sapd_loader: unresolved bind '%s' in %s\n", name, path);
            free(seg_rw_temp);
            sapd_image_unload(img);
            return NULL;
        }
        uint64_t val = addr ? ((uint64_t)(uintptr_t)addr + (uint64_t)binds[i].addend) : 0;
        memcpy(loaded_base + off, &val, sizeof(val));
    }

    /*
     * Apply shared-cache pointer and branch-stub patches (AppleMediaServices, AppleAccount):
     *  - SAPD_SC_PATCH_SLOT: ADRP+LDR references a shared-cache GOT/data slot inside
     *    our reserved VA span (e.g. ___stack_chk_guard, ___chkstk_darwin, kCFAllocator*).
     *    Map each unique 16 KB page RW once and write the resolved pointer there.
     *  - SAPD_SC_PATCH_FUNC: direct B/BL calls a shared-cache stub island inside our
     *    reserved VA span (e.g. AppleAccount 0x1a010xxxx..0x1a011xxxx). Map each unique
     *    16 KB page RW once, write a 16-byte ARM64 trampoline (ldr x16, #8; br x16; .quad),
     *    then flush icache and switch those pages to RX.
     *  - All patches: also scan writable / *_CONST segments for any data
     *    pointers still holding the original macOS 27 shared-cache address.
     */
    if (hdr->sc_patches_count > 0 && resolver) {
        const sapd_reloc_sc_patch_t *patches =
            (const sapd_reloc_sc_patch_t *)((const uint8_t *)hdr + hdr->sc_patches_off);
        size_t max_pages = (size_t)hdr->sc_patches_count * 2u;
        uintptr_t *slot_pages = (uintptr_t *)calloc(max_pages, sizeof(uintptr_t));
        size_t slot_page_count = 0;
        uintptr_t *func_pages = (uintptr_t *)calloc(max_pages, sizeof(uintptr_t));
        size_t func_page_count = 0;
        if (!slot_pages || !func_pages) {
            free(slot_pages);
            free(func_pages);
            free(seg_rw_temp);
            sapd_image_unload(img);
            return NULL;
        }

        for (uint32_t p = 0; p < hdr->sc_patches_count; p++) {
            uint64_t orig = patches[p].orig_addr;
            if (orig == 0) {
                continue;
            }
            const char *name = sapd_reloc_str(hdr, patches[p].sym_name_off);
            void *addr = NULL;
            bool resolved = false;

            if (patches[p].kind == SAPD_SC_PATCH_SLOT &&
                orig >= hdr->image_base &&
                (orig - hdr->image_base) + sizeof(uint64_t) <= span) {
                addr = resolver(resolver_ctx, name);
                resolved = true;
                if (addr) {
                    uintptr_t slot_va = (uintptr_t)loaded_base + (uintptr_t)(orig - hdr->image_base);
                    uintptr_t slot_page = slot_va & ~SAPD_PAGE_MASK;
                    bool in_seg = false;
                    for (uint32_t s = 0; s < seg_count; s++) {
                        if (orig >= segs[s].vmaddr && orig < segs[s].vmaddr + segs[s].vmsize) {
                            in_seg = true;
                            break;
                        }
                    }
                    bool already = false;
                    for (size_t k = 0; k < slot_page_count; k++) {
                        if (slot_pages[k] == slot_page) {
                            already = true;
                            break;
                        }
                    }
                    if (!in_seg && !already) {
                        void *m = mmap((void *)slot_page, SAPD_PAGE_SIZE,
                                       PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_FIXED | MAP_ANON, -1, 0);
                        if (m == MAP_FAILED) {
                            fprintf(stderr, "sapd_loader: mmap sc slot %s failed: %s\n",
                                    name, strerror(errno));
                            free(slot_pages);
                            free(func_pages);
                            free(seg_rw_temp);
                            sapd_image_unload(img);
                            return NULL;
                        }
                        slot_pages[slot_page_count++] = slot_page;
                    }
                    uint64_t val = (uint64_t)(uintptr_t)addr;
                    memcpy((void *)slot_va, &val, sizeof(val));
                }
            } else if (patches[p].kind == SAPD_SC_PATCH_FUNC &&
                       orig >= hdr->image_base &&
                       (orig - hdr->image_base) + 16u <= span) {
                bool in_seg = false;
                for (uint32_t s = 0; s < seg_count; s++) {
                    if (orig >= segs[s].vmaddr && orig < segs[s].vmaddr + segs[s].vmsize) {
                        in_seg = true;
                        break;
                    }
                }
                if (!in_seg) {
                    addr = resolver(resolver_ctx, name);
                    resolved = true;
                    if (addr) {
                        uintptr_t tramp_va = (uintptr_t)loaded_base + (uintptr_t)(orig - hdr->image_base);
                        uintptr_t p0 = tramp_va & ~SAPD_PAGE_MASK;
                        uintptr_t p1 = (tramp_va + 15u) & ~SAPD_PAGE_MASK;
                        uintptr_t need[2] = { p0, p1 };
                        size_t nneed = (p1 != p0) ? 2u : 1u;
                        for (size_t ni = 0; ni < nneed; ni++) {
                            bool already = false;
                            for (size_t k = 0; k < func_page_count; k++) {
                                if (func_pages[k] == need[ni]) {
                                    already = true;
                                    break;
                                }
                            }
                            if (!already) {
                                void *m = mmap((void *)need[ni], SAPD_PAGE_SIZE,
                                               PROT_READ | PROT_WRITE,
                                               MAP_PRIVATE | MAP_FIXED | MAP_ANON, -1, 0);
                                if (m == MAP_FAILED) {
                                    fprintf(stderr, "sapd_loader: mmap sc tramp %s failed: %s\n",
                                            name, strerror(errno));
                                    free(slot_pages);
                                    free(func_pages);
                                    free(seg_rw_temp);
                                    sapd_image_unload(img);
                                    return NULL;
                                }
                                func_pages[func_page_count++] = need[ni];
                            }
                        }
                        uint32_t ldr_x16 = 0x58000050u; /* ldr x16, #8 */
                        uint32_t br_x16  = 0xd61f0200u; /* br x16 */
                        uint64_t target  = (uint64_t)(uintptr_t)addr;
                        memcpy((uint8_t *)tramp_va + 0, &ldr_x16, 4);
                        memcpy((uint8_t *)tramp_va + 4, &br_x16, 4);
                        memcpy((uint8_t *)tramp_va + 8, &target, 8);
                    }
                }
            }

            for (uint32_t s = 0; s < seg_count; s++) {
                bool writable = (segs[s].initprot & SAPD_VM_PROT_WRITE) != 0 ||
                                seg_name_eq(&segs[s], "__DATA_CONST") ||
                                seg_name_eq(&segs[s], "__AUTH_CONST");
                if (!writable || segs[s].vmsize < 8) {
                    continue;
                }
                uint64_t rel_vm = segs[s].vmaddr - hdr->image_base;
                uint8_t *base = loaded_base + rel_vm;
                size_t limit = (size_t)segs[s].vmsize & ~(size_t)7u;
                for (size_t o = 0; o < limit; o += 8) {
                    uint64_t cur = 0;
                    memcpy(&cur, base + o, sizeof(cur));
                    if (cur == orig) {
                        if (!resolved) {
                            addr = resolver(resolver_ctx, name);
                            resolved = true;
                        }
                        if (addr) {
                            uint64_t val = (uint64_t)(uintptr_t)addr;
                            memcpy(base + o, &val, sizeof(val));
                        }
                    }
                }
            }
        }

        for (size_t k = 0; k < func_page_count; k++) {
            sys_icache_invalidate((void *)func_pages[k], SAPD_PAGE_SIZE);
            if (mprotect((void *)func_pages[k], SAPD_PAGE_SIZE, PROT_READ | PROT_EXEC) != 0) {
                fprintf(stderr, "sapd_loader: mprotect RX sc tramp failed: %s\n",
                        strerror(errno));
                free(slot_pages);
                free(func_pages);
                free(seg_rw_temp);
                sapd_image_unload(img);
                return NULL;
            }
        }
        free(slot_pages);
        free(func_pages);
    }

    /* Restore protections and flush icache where needed */
    for (uint32_t i = 0; i < seg_count; i++) {
        const sapd_reloc_segment_t *seg = &segs[i];
        if (seg->vmsize == 0) {
            continue;
        }
        uint64_t rel_vm = seg->vmaddr - hdr->image_base;
        uintptr_t seg_va = (uintptr_t)loaded_base + (uintptr_t)rel_vm;
        uintptr_t seg_va_page = seg_va & ~SAPD_PAGE_MASK;
        size_t seg_page_pad = (size_t)(seg_va - seg_va_page);
        size_t map_len = align_up_page(seg_page_pad + (size_t)seg->vmsize);

        if (seg_rw_temp[i]) {
            int target_prot = vm_prot_to_mmap_prot(seg->initprot);
            if (target_prot & PROT_EXEC) {
                sys_icache_invalidate((void *)seg_va_page, map_len);
            }
            if (mprotect((void *)seg_va_page, map_len, target_prot) != 0) {
                fprintf(stderr, "sapd_loader: mprotect %.16s failed: %s\n",
                        seg->name, strerror(errno));
                free(seg_rw_temp);
                sapd_image_unload(img);
                return NULL;
            }
        } else if (seg_name_eq(seg, "__DATA_CONST") || seg_name_eq(seg, "__AUTH_CONST")) {
            if (mprotect((void *)seg_va_page, map_len, PROT_READ) != 0) {
                fprintf(stderr, "sapd_loader: mprotect RO %.16s failed: %s\n",
                        seg->name, strerror(errno));
                free(seg_rw_temp);
                sapd_image_unload(img);
                return NULL;
            }
        }
    }

    free(seg_rw_temp);
    return img;
}

uint64_t sapd_image_export(const sapd_image_t *img, const char *name) {
    if (!img || !img->reloc_hdr || !name) {
        return 0;
    }
    const sapd_reloc_header_t *hdr = img->reloc_hdr;
    const sapd_reloc_export_t *exps =
        (const sapd_reloc_export_t *)((const uint8_t *)hdr + hdr->exports_off);
    for (uint32_t i = 0; i < hdr->exports_count; i++) {
        const char *ename = sapd_reloc_str(hdr, exps[i].name_off);
        if (strcmp(ename, name) == 0) {
            return exps[i].offset;
        }
    }
    return 0;
}

void *sapd_image_addr(const sapd_image_t *img, uint64_t offset) {
    if (!img || !img->loaded_base || offset >= img->span) {
        return NULL;
    }
    return img->loaded_base + offset;
}

void *sapd_image_base(const sapd_image_t *img) {
    return img ? img->loaded_base : NULL;
}

size_t sapd_image_span(const sapd_image_t *img) {
    return img ? img->span : 0;
}

void sapd_image_unload(sapd_image_t *img) {
    if (!img) {
        return;
    }
    if (img->reserve_base && img->reserve_size > 0) {
        munmap(img->reserve_base, img->reserve_size);
    }
    if (img->reloc_map && img->reloc_size > 0) {
        munmap(img->reloc_map, img->reloc_size);
    }
    free(img);
}
