/*
 * FairPlay text crypter: the kernel's decrypter for App Store (FairPlay) encrypted Mach-O text.
 *
 * XNU already has the whole path: a Mach-O with LC_ENCRYPTION_INFO_64 cryptid=1 makes
 * set_code_unprotect() ask the "com.apple.unfree" text crypter for page_decrypt/crypt_end/crypt_ops,
 * then maps the encrypted range with vm_map_apple_protected(); the apple_protect pager calls
 * page_decrypt(src, dst, absolute_file_offset, crypt_ops) for each 4 KiB page. On HakiOS the
 * text_crypter_create hook was NULL, so every encrypted executable failed before a page was touched.
 *
 * This file registers the hook and supplies the three callbacks. For each encrypted image it reads
 * <dir>/SC_Info/<exe>.sinf and the SUPP page table (<exe>.supp, or <exe>.v4.supp when the v1 file is
 * absent), tries each 16-byte credential in /private/var/local/fairplay/credentials.bin until one
 * unwraps the SINF priv record to the 16-byte work key, and keeps the page records (32 bytes per
 * 4 KiB page) with that work key in a fresh per-image state. The pure parsing and crypto live in
 * fairplay_core.h, which the workbench tests on the host against independent vectors.
 *
 * Ownership contract (osfmk/vm/vm_apple_protect.c and osfmk/vm/vm_map.c):
 *   - text_crypter_create fills the caller's stack pager_crypt_info; its crypt_refcnt is ignored.
 *   - apple_protect_pager_setup copies that struct into a heap pager_crypt_info with refcnt 1 and
 *     never reuses it for another create because crypt_ops is a fresh allocation every time (the
 *     match-on-(page_decrypt, crypt_end, crypt_ops) reuse branch cannot match).
 *   - crypt_info_deallocate() calls crypt_end(crypt_ops) once when the last reference goes away and
 *     then frees only the heap pager_crypt_info; crypt_end must free only our state.
 *   - apple_protect_pager_terminate_internal runs after the pager is unmapped/dequeued and holds no
 *     in-flight page faults, so crypt_end does not race page_decrypt; page_decrypt calls may race
 *     each other and touch only read-only state plus stack locals.
 *   - An early vm_map_apple_protected failure before apple_protect_pager_setup (range overflow,
 *     vm_map_copy_extract/preflight/lock errors) returns without calling crypt_end and neither
 *     caller tears crypt_info down. That is upstream XNU's gap; our state is capped at
 *     FP_MAX_TABLE_BYTES + header so such a failed exec leaks a bounded object, and the create log
 *     still counts it (remaining live). Normal App Store binaries do not take those paths.
 */

#include <kern/kalloc.h>
#include <kern/page_decrypt.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>

#include "fairplay_core.h"

#define FP_CREDENTIALS_PATH     "/private/var/local/fairplay/credentials.bin"

extern void loader_log_line(const char *line);

static uint32_t g_fp_live;
static uint64_t g_fp_live_bytes;
static uint64_t g_fp_peak_bytes;

static int fp_page_decrypt(const void *src, void *dst, unsigned long long src_offset, void *ops);
static void fp_crypt_end(void *ops);

static void __printflike(1, 2)
fp_log(const char *fmt, ...)
{
	char line[384];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	loader_log_line(line);
}

static void *
fp_kalloc(void *ctx __unused, size_t size)
{
	return kalloc_data(size, Z_WAITOK);
}

static void
fp_kfree(void *ctx __unused, void *ptr, size_t size)
{
	kfree_data(ptr, size);
}

static const struct fp_allocator fp_kernel_alloc = {
	.alloc = fp_kalloc,
	.free = fp_kfree,
	.ctx = NULL,
};

/* Whole-file read into a fresh kalloc buffer, through the root file system's vnode interface. */
static int
fp_read_whole(const char *path, uint8_t **out, size_t *out_len, size_t max)
{
	vfs_context_t context = vfs_context_kernel();
	vnode_t vp = NULLVP;
	struct vnode_attr va;
	uint8_t *buf;
	uint64_t size;
	int left = 0;
	int err;

	*out = NULL;
	*out_len = 0;
	err = vnode_lookup(path, 0, &vp, context);
	if (err != 0) {
		return err;
	}
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	err = vnode_getattr(vp, &va, context);
	if (err != 0) {
		vnode_put(vp);
		return err;
	}
	size = va.va_data_size;
	if (size == 0 || size > (uint64_t)max) {
		vnode_put(vp);
		return size == 0 ? EINVAL : EFBIG;
	}
	buf = kalloc_data((size_t)size, Z_WAITOK);
	if (buf == NULL) {
		vnode_put(vp);
		return ENOMEM;
	}
	err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)size, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(context), &left, vfs_context_proc(context));
	vnode_put(vp);
	if (err != 0 || left != 0) {
		kfree_data(buf, (size_t)size);
		return err != 0 ? err : EIO;
	}
	*out = buf;
	*out_len = (size_t)size;
	return 0;
}

/* A SUPP file kept open for the header read plus the records read into the state. */
struct fp_supp_file {
	vnode_t vp;
	uint64_t size;
	uint32_t hdr_len;
	uint8_t hdr[28];
};

static int
fp_supp_open(const char *path, struct fp_supp_file *sf)
{
	vfs_context_t context = vfs_context_kernel();
	vnode_t vp = NULLVP;
	struct vnode_attr va;
	int left = 0;
	int err;

	sf->vp = NULLVP;
	sf->size = 0;
	sf->hdr_len = 0;
	err = vnode_lookup(path, 0, &vp, context);
	if (err != 0) {
		return err;
	}
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	err = vnode_getattr(vp, &va, context);
	if (err != 0) {
		vnode_put(vp);
		return err;
	}
	sf->size = va.va_data_size;
	sf->hdr_len = sf->size < sizeof(sf->hdr) ? (uint32_t)sf->size : (uint32_t)sizeof(sf->hdr);
	if (sf->hdr_len != 0) {
		err = vn_rdwr(UIO_READ, vp, (caddr_t)sf->hdr, (int)sf->hdr_len, 0, UIO_SYSSPACE, 0,
		    vfs_context_ucred(context), &left, vfs_context_proc(context));
		if (err != 0 || left != 0) {
			vnode_put(vp);
			return err != 0 ? err : EIO;
		}
	}
	sf->vp = vp;
	return 0;
}

static void
fp_supp_close(struct fp_supp_file *sf)
{
	if (sf->vp != NULLVP) {
		vnode_put(sf->vp);
		sf->vp = NULLVP;
	}
}

static int
fp_vfs_read_records(void *ctx, uint32_t records_offset, void *dst, size_t len)
{
	struct fp_supp_file *sf = ctx;
	vfs_context_t context = vfs_context_kernel();
	int left = 0;
	int err;

	if (sf->vp == NULLVP || len > 0x7fffffffu) {
		return -1;
	}
	err = vn_rdwr(UIO_READ, sf->vp, (caddr_t)dst, (int)len, (off_t)records_offset, UIO_SYSSPACE, 0,
	    vfs_context_ucred(context), &left, vfs_context_proc(context));
	return (err == 0 && left == 0) ? 0 : -1;
}

/* Sc_Info path: dirname(filename) + "/SC_Info/" + basename + "." + suffix. */
static int
fp_scinfo_path(char *out, size_t cap, const char *filename, const char *base, const char *suffix)
{
	size_t prefix = (size_t)(base - filename);
	size_t base_len = 0, suffix_len = 0;

	while (base[base_len] != 0) {
		base_len++;
	}
	while (suffix[suffix_len] != 0) {
		suffix_len++;
	}
	if (prefix == 0 || prefix + 8 + base_len + 1 + suffix_len + 1 > cap) {
		return ENAMETOOLONG;
	}
	memcpy(out, filename, prefix);
	memcpy(out + prefix, "SC_Info/", 8);
	memcpy(out + prefix + 8, base, base_len);
	out[prefix + 8 + base_len] = '.';
	memcpy(out + prefix + 8 + base_len + 1, suffix, suffix_len);
	out[prefix + 8 + base_len + 1 + suffix_len] = 0;
	return 0;
}

static int
fp_create_errno(int rc)
{
	switch (rc) {
	case FP_ERR_ARG:
	case FP_ERR_SINF:
	case FP_ERR_SUPP:
		return EINVAL;
	case FP_ERR_CRED:
		return EACCES;
	case FP_ERR_NOMEM:
		return ENOMEM;
	case FP_ERR_IO:
		return EIO;
	default:
		return EINVAL;
	}
}

static int
fp_text_crypter_create(struct pager_crypt_info *crypt_info, const char *id, void *data)
{
	crypt_file_data_t *crypt_data = data;
	struct fp_supp_file supp;
	struct fp_state *state = NULL;
	struct fp_load_info info;
	uint8_t *creds = NULL, *sinf = NULL;
	char *filename = NULL, *path = NULL;
	const char *base;
	size_t fn_len = 0, creds_len = 0, sinf_len = 0;
	uint32_t live;
	uint64_t total, peak;
	uint64_t state_bytes;
	int err, rc;

	supp.vp = NULLVP;
	supp.size = 0;
	supp.hdr_len = 0;
	if (crypt_info == NULL || id == NULL || data == NULL || strcmp(id, "com.apple.unfree") != 0) {
		return EINVAL;
	}
	if (crypt_data->filename == NULL) {
		return EINVAL;
	}
	while (fn_len < MAXPATHLEN && crypt_data->filename[fn_len] != 0) {
		fn_len++;
	}
	if (fn_len == 0 || fn_len >= MAXPATHLEN) {
		return EINVAL;
	}
	filename = kalloc_data(fn_len + 1, Z_WAITOK);
	path = kalloc_data(MAXPATHLEN + 64, Z_WAITOK);
	if (filename == NULL || path == NULL) {
		err = ENOMEM;
		fp_log("fairplay crypter: create: out of memory\n");
		goto fail;
	}
	memcpy(filename, crypt_data->filename, fn_len + 1);
	base = filename;
	for (size_t i = 0; i < fn_len; i++) {
		if (filename[i] == '/') {
			base = filename + i + 1;
		}
	}
	if (*base == 0) {
		err = EINVAL;
		fp_log("fairplay crypter: create: bad path %s\n", filename);
		goto fail;
	}

	err = fp_read_whole(FP_CREDENTIALS_PATH, &creds, &creds_len, FP_MAX_CRED_BYTES);
	if (err != 0) {
		fp_log("fairplay crypter: %s: credentials file %s: error %d\n", filename, FP_CREDENTIALS_PATH, err);
		goto fail;
	}
	err = fp_scinfo_path(path, MAXPATHLEN + 64, filename, base, "sinf");
	if (err == 0) {
		err = fp_read_whole(path, &sinf, &sinf_len, FP_MAX_SINF_SIZE);
	}
	if (err != 0) {
		fp_log("fairplay crypter: %s: SINF read error %d\n", filename, err);
		goto fail;
	}

	err = fp_scinfo_path(path, MAXPATHLEN + 64, filename, base, "supp");
	if (err == 0) {
		err = fp_supp_open(path, &supp);
	}
	if (err == ENOENT) {
		err = fp_scinfo_path(path, MAXPATHLEN + 64, filename, base, "v4.supp");
		if (err == 0) {
			err = fp_supp_open(path, &supp);
		}
	}
	if (err != 0) {
		fp_log("fairplay crypter: %s: SUPP open error %d\n", filename, err);
		goto fail;
	}

	rc = fp_load(&fp_kernel_alloc, creds, creds_len, sinf, sinf_len, supp.hdr, supp.hdr_len,
	    supp.size, fp_vfs_read_records, &supp, base, &state, &info);
	fp_supp_close(&supp);
	if (rc != FP_OK) {
		err = fp_create_errno(rc);
		if (rc == FP_ERR_CRED) {
			fp_log("fairplay crypter: %s: no credential for %08x:%08x (%llu rows)\n",
			    filename, info.user, info.key, (unsigned long long)(creds_len / 16));
		} else if (rc == FP_ERR_SUPP) {
			fp_log("fairplay crypter: %s: bad SUPP table (error %d)\n", filename, rc);
		} else {
			fp_log("fairplay crypter: %s: create failed: %d\n", filename, rc);
		}
		goto fail;
	}

	state_bytes = (uint64_t)info.state_bytes;
	live = os_atomic_inc(&g_fp_live, relaxed);
	total = os_atomic_add(&g_fp_live_bytes, state_bytes, relaxed);
	peak = os_atomic_load(&g_fp_peak_bytes, relaxed);
	while (total > peak) {
		if (os_atomic_cmpxchg(&g_fp_peak_bytes, peak, total, relaxed)) {
			peak = total;
			break;
		}
		peak = os_atomic_load(&g_fp_peak_bytes, relaxed);
	}
	fp_log("fairplay crypter: %s user=%08x key=%08x cred#%u fp=%02x%02x%02x%02x table=supp%u pages=%u bytes=%llu live=%u total=%llu peak=%llu\n",
	    filename, info.user, info.key, info.cred_index + 1, info.cred_fp[0], info.cred_fp[1],
	    info.cred_fp[2], info.cred_fp[3], info.variant, info.pages,
	    (unsigned long long)info.state_bytes, live, (unsigned long long)total, (unsigned long long)peak);

	crypt_info->page_decrypt = fp_page_decrypt;
	crypt_info->crypt_end = fp_crypt_end;
	crypt_info->crypt_ops = state;
	crypt_info->crypt_refcnt = 1;

	cc_clear(sinf_len, sinf);
	kfree_data(sinf, sinf_len);
	cc_clear(creds_len, creds);
	kfree_data(creds, creds_len);
	kfree_data(path, MAXPATHLEN + 64);
	kfree_data(filename, fn_len + 1);
	return 0;

fail:
	if (supp.vp != NULLVP) {
		fp_supp_close(&supp);
	}
	if (sinf != NULL) {
		cc_clear(sinf_len, sinf);
		kfree_data(sinf, sinf_len);
	}
	if (creds != NULL) {
		cc_clear(creds_len, creds);
		kfree_data(creds, creds_len);
	}
	if (path != NULL) {
		kfree_data(path, MAXPATHLEN + 64);
	}
	if (filename != NULL) {
		kfree_data(filename, fn_len + 1);
	}
	return err;
}

static int
fp_page_decrypt(const void *src, void *dst, unsigned long long src_offset, void *ops)
{
	struct fp_state *state = ops;
	uint64_t page = (uint64_t)src_offset >> 12;
	int rc;

	if (state == NULL || state->magic != FP_STATE_MAGIC) {
		fp_log("fairplay crypter: page: bad state\n");
		return KERN_FAILURE;
	}
	if (page >= (uint64_t)state->count) {
		fp_log("fairplay crypter: %s: page %llu outside table (%u)\n", state->name,
		    (unsigned long long)page, state->count);
		return KERN_FAILURE;
	}
	rc = fp_state_decrypt_page(state, page, src, dst);
	if (rc != FP_OK) {
		fp_log("fairplay crypter: %s: page %llu decrypt failed (%d)\n", state->name,
		    (unsigned long long)page, rc);
		return KERN_FAILURE;
	}
	return 0;
}

static void
fp_crypt_end(void *ops)
{
	struct fp_state *state = ops;
	char name[sizeof(state->name)];
	size_t bytes;
	uint32_t pages, live;
	uint64_t total, peak;

	if (state == NULL || state->magic != FP_STATE_MAGIC) {
		fp_log("fairplay crypter: end: bad state\n");
		return;
	}
	pages = state->count;
	bytes = fp_state_size(pages);
	memcpy(name, state->name, sizeof(name));
	name[sizeof(name) - 1] = 0;
	live = os_atomic_dec(&g_fp_live, relaxed);
	total = os_atomic_sub(&g_fp_live_bytes, (uint64_t)bytes, relaxed);
	peak = os_atomic_load(&g_fp_peak_bytes, relaxed);
	fp_log("fairplay crypter: end %s pages=%u bytes=%llu live=%u total=%llu peak=%llu\n", name,
	    pages, (unsigned long long)bytes, live, (unsigned long long)total, (unsigned long long)peak);
	fp_state_free(&fp_kernel_alloc, state);
}

void
hakios_fairplay_crypter_start(void)
{
	text_crypter_create_hook_set(fp_text_crypter_create);
	fp_log("fairplay crypter: text crypter hook registered\n");
}
