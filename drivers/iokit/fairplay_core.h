/*
 * FairPlay text crypter core: the parts of iokit/Kernel/FairPlayCrypter.c that do no I/O and
 * touch no kernel state, so the workbench can test them on the host with the same crypto the
 * kernel links (osfmk/minicrypto, through corecrypto's ccmode and ccdigest descriptors).
 *
 * The input formats are the App Store's: SINF (atoms user, key , iviv, name, priv), SUPP page
 * tables (byte 0 is 1 or 4, a page count, then 32 bytes per 4 KiB page of the file from offset
 * 0: 16 wrapped key bytes and 16 IV bytes), and the per-page key derivation and AES-CBC page
 * decryption the public tools (`core.py`, ipadecrypt) use.
 */
#ifndef _IOKIT_FAIRPLAY_CORE_H
#define _IOKIT_FAIRPLAY_CORE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <corecrypto/ccdigest.h>
#include <corecrypto/ccmode.h>

/* minicrypto (crypto/ in the repository, osfmk/minicrypto in the kernel tree) */
extern const struct ccmode_ecb mc_aes_ecb_encrypt;
extern const struct ccmode_cbc mc_aes_cbc_decrypt;
extern const struct ccdigest_info mc_md5_di;

#define FP_PAGE_SIZE            4096u
#define FP_RECORD_SIZE          32u
#define FP_MAX_SINF_SIZE        (1u << 20)      /* SINF files are 1032/1056 bytes; cap at 1 MiB */
#define FP_MAX_CRED_BYTES       4096u           /* 256 concatenated 16-byte credentials */
#define FP_MAX_TABLE_BYTES      (8u << 20)      /* cap on the raw page-table asset */
#define FP_SUPP_MAX_RECORDS     (FP_MAX_TABLE_BYTES / FP_RECORD_SIZE)

/* load results (kernel create maps these onto an errno-style failure) */
#define FP_OK                   0
#define FP_ERR_ARG              -1
#define FP_ERR_SINF             -2
#define FP_ERR_CRED             -3
#define FP_ERR_SUPP             -4
#define FP_ERR_NOMEM            -5
#define FP_ERR_IO               -6

/* allocator seam: the kernel passes kalloc_data/kfree_data; the host test an instrumented one */
struct fp_allocator {
	void *(*alloc)(void *ctx, size_t size);
	void (*free)(void *ctx, void *ptr, size_t size);
	void *ctx;
};

/* Parsed pointers into the SINF buffer (valid while that buffer is). */
struct fp_sinf {
	const uint8_t *name;
	size_t name_len;        /* up to the first NUL */
	const uint8_t *iviv;    /* 16 bytes */
	const uint8_t *priv;    /* 440 or 448 bytes */
	size_t priv_len;
	uint32_t user;          /* selector bytes, big-endian (e.g. 0x0d2cac34) */
	uint32_t key;           /* key slot, big-endian (e.g. 0x0000002f) */
};

struct fp_supp {
	uint8_t variant;        /* 1 or 4 */
	uint32_t count;
	uint32_t records_offset;    /* 28 for v1, 8 for v4 */
};

/* One loaded encrypted image: work key plus the page records, read-only after create. */
#define FP_STATE_MAGIC          0x46504352u     /* 'FPCR' */
struct fp_state {
	uint32_t magic;
	uint32_t count;
	uint8_t variant;
	uint8_t reserved[3];
	uint8_t work[16];
	char name[48];          /* basename, for the log */
	uint8_t records[];      /* count * 32 bytes: wrapped[16] || iv[16], indexed by absolute page */
};

struct fp_load_info {
	uint32_t user;
	uint32_t key;
	uint32_t cred_index;    /* 0-based row in the credentials file that decoded the SINF */
	uint8_t cred_fp[4];     /* first 4 bytes of MD5(credential) for the log */
	uint32_t pages;
	uint8_t variant;
	size_t state_bytes;
};

typedef int (*fp_read_records_fn)(void *ctx, uint32_t records_offset, void *dst, size_t len);

static inline uint32_t
fp_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint16_t
fp_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline void
fp_put_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static inline void
fp_put_be64(uint8_t *p, uint64_t v)
{
	for (int i = 0; i < 8; i++) {
		p[i] = (uint8_t)(v >> (56 - 8 * i));
	}
}

/* MD5(a || b) as the SINF iv and the log fingerprint need it. */
static inline void
fp_md5_two(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen, uint8_t out[16])
{
	ccdigest_di_decl(&mc_md5_di, ctx);

	ccdigest_init(&mc_md5_di, ctx);
	if (alen != 0) {
		ccdigest_update(&mc_md5_di, ctx, alen, a);
	}
	if (blen != 0) {
		ccdigest_update(&mc_md5_di, ctx, blen, b);
	}
	mc_md5_di.final(&mc_md5_di, ctx, out);
	ccdigest_di_clear(&mc_md5_di, ctx);
}

/*
 * SINF: <sinf> { <schi> { user(4), key(4), iviv(16), name, priv(440/448) } ... } ...
 * Other siblings inside sinf/schi are ignored; duplicates of the fields we need are refused.
 */
static inline int
fp_next_atom(const uint8_t *data, size_t *off, size_t end, uint32_t *tag, size_t *body, size_t *body_end)
{
	size_t at = *off;
	uint32_t size;

	if (at > end || end - at < 8) {
		return -1;
	}
	size = fp_be32(data + at);
	if (size < 8 || (size_t)size > end - at) {
		return -1;
	}
	*tag = fp_be32(data + at + 4);
	*body = at + 8;
	*body_end = at + (size_t)size;
	*off = at + (size_t)size;
	return 0;
}

static inline int
fp_sinf_parse(const uint8_t *sinf, size_t len, struct fp_sinf *out)
{
	enum {
		TAG_SINF = 0x73696e66u,     /* "sinf" */
		TAG_SCHI = 0x73636869u,     /* "schi" */
		TAG_USER = 0x75736572u,     /* "user" */
		TAG_KEY  = 0x6b657920u,     /* "key " */
		TAG_IVIV = 0x69766976u,     /* "iviv" */
		TAG_NAME = 0x6e616d65u,     /* "name" */
		TAG_PRIV = 0x70726976u,     /* "priv" */
	};
	size_t off = 0, root_body = 0, root_end = 0;
	size_t child_off, schi_off = 0, schi_end = 0, schis = 0;
	uint32_t tag;
	struct fp_sinf fields;
	unsigned seen = 0;

	if (sinf == NULL || out == NULL) {
		return FP_ERR_ARG;
	}
	memset(&fields, 0, sizeof(fields));

	/* Exactly one top-level atom, sinf, spanning the whole file. */
	if (fp_next_atom(sinf, &off, len, &tag, &root_body, &root_end) != 0 || tag != TAG_SINF || off != len) {
		return FP_ERR_SINF;
	}

	/* Within it exactly one schi container; other siblings (frma, schm, sign) are ignored. */
	child_off = root_body;
	while (child_off < root_end) {
		size_t cbody, cend;

		if (fp_next_atom(sinf, &child_off, root_end, &tag, &cbody, &cend) != 0) {
			return FP_ERR_SINF;
		}
		if (tag == TAG_SCHI) {
			schis++;
			schi_off = cbody;
			schi_end = cend;
		}
	}
	if (schis != 1) {
		return FP_ERR_SINF;
	}

	off = schi_off;
	while (off < schi_end) {
		size_t fbody, fend;
		size_t flen;

		if (fp_next_atom(sinf, &off, schi_end, &tag, &fbody, &fend) != 0) {
			return FP_ERR_SINF;
		}
		flen = fend - fbody;
		switch (tag) {
		case TAG_USER:
			if (flen != 4 || (seen & (1u << 0))) {
				return FP_ERR_SINF;
			}
			fields.user = fp_be32(sinf + fbody);
			seen |= 1u << 0;
			break;
		case TAG_KEY:
			if (flen != 4 || (seen & (1u << 1))) {
				return FP_ERR_SINF;
			}
			fields.key = fp_be32(sinf + fbody);
			seen |= 1u << 1;
			break;
		case TAG_IVIV:
			if (flen != 16 || (seen & (1u << 2))) {
				return FP_ERR_SINF;
			}
			fields.iviv = sinf + fbody;
			seen |= 1u << 2;
			break;
		case TAG_NAME:
			if (seen & (1u << 3)) {
				return FP_ERR_SINF;
			}
			fields.name = sinf + fbody;
			fields.name_len = flen;
			seen |= 1u << 3;
			break;
		case TAG_PRIV:
			if ((flen != 440 && flen != 448) || (seen & (1u << 4))) {
				return FP_ERR_SINF;
			}
			if (flen == 440) {
				for (size_t i = 432; i < 440; i++) {
					if (sinf[fbody + i] != 0) {
						return FP_ERR_SINF;
					}
				}
			}
			fields.priv = sinf + fbody;
			fields.priv_len = flen;
			seen |= 1u << 4;
			break;
		default:
			break;
		}
	}
	if (seen != 0x1fu || fields.name == NULL || fields.iviv == NULL || fields.priv == NULL) {
		return FP_ERR_SINF;
	}
	/* Trim name at the first NUL, as the license's name is a C string in a fixed 256-byte atom. */
	for (size_t i = 0; i < fields.name_len; i++) {
		if (fields.name[i] == 0) {
			fields.name_len = i;
			break;
		}
	}
	*out = fields;
	return FP_OK;
}

/* Unwrap the SINF priv record with a 16-byte account credential; yields the 16-byte work key. */
static inline int
fp_derive_work(const uint8_t credential[16], const struct fp_sinf *sinf, uint8_t work[16])
{
	const struct ccmode_cbc *cbc = &mc_aes_cbc_decrypt;
	uint8_t iv[16], key[16], iv_ctx[16], clear[448];
	size_t clear_len;
	int rc;

	if (credential == NULL || sinf == NULL || work == NULL || sinf->iviv == NULL || sinf->priv == NULL) {
		return FP_ERR_ARG;
	}
	if (sinf->priv_len != 440 && sinf->priv_len != 448) {
		return FP_ERR_SINF;
	}
	if (sinf->priv_len == 440) {
		for (size_t i = 432; i < 440; i++) {
			if (sinf->priv[i] != 0) {
				return FP_ERR_SINF;
			}
		}
		clear_len = 432;
	} else {
		clear_len = 448;
	}
	if (sinf->name_len > FP_MAX_SINF_SIZE) {
		return FP_ERR_SINF;
	}

	fp_md5_two(sinf->name, sinf->name_len, sinf->iviv, 16, iv);
	for (size_t i = 0; i < 16; i++) {
		key[i] = credential[i] ^ 0x30;
	}
	memcpy(iv_ctx, iv, 16);

	cccbc_ctx_decl(cbc->size, cctx);
	rc = cbc->init(cbc, cctx, 16, key);
	if (rc == 0) {
		rc = cbc->cbc(cctx, (cccbc_iv *)iv_ctx, clear_len / 16, sinf->priv, clear);
	}
	cccbc_ctx_clear(cbc->size, cctx);
	cc_clear(sizeof(iv), iv);
	cc_clear(sizeof(key), key);
	cc_clear(sizeof(iv_ctx), iv_ctx);
	if (rc != 0) {
		cc_clear(sizeof(clear), clear);
		return FP_ERR_CRED;
	}

	if (memcmp(clear, "itun", 4) != 0 || memcmp(clear + 20, "key ", 4) != 0 ||
	    memcmp(clear + 44, "iviv", 4) != 0) {
		cc_clear(sizeof(clear), clear);
		return FP_ERR_CRED;
	}
	memcpy(work, clear + 24, 16);
	cc_clear(sizeof(clear), clear);
	return FP_OK;
}

/*
 * SUPP header (up to 28 bytes): variant 1 has 4 magic bytes, a 20-byte code-signature SHA-1, then
 * the count; variant 4 has the magic and count only. Records are indexed by absolute file page.
 */
static inline int
fp_supp_parse(const uint8_t *header, size_t header_len, uint64_t file_size, struct fp_supp *out)
{
	uint8_t variant;
	size_t pos;
	uint32_t count;
	uint64_t records_offset, records_bytes;

	if (header == NULL || out == NULL) {
		return FP_ERR_ARG;
	}
	if (header_len < 8) {
		return FP_ERR_SUPP;
	}
	variant = header[0];
	if (variant == 1) {
		pos = 24;
		if (header_len < 28) {
			return FP_ERR_SUPP;
		}
	} else if (variant == 4) {
		pos = 4;
	} else {
		return FP_ERR_SUPP;
	}
	count = fp_be32(header + pos);
	if (count == 0 || count > FP_SUPP_MAX_RECORDS) {
		return FP_ERR_SUPP;
	}
	records_offset = (uint64_t)pos + 4;
	records_bytes = (uint64_t)count * FP_RECORD_SIZE;
	if (file_size < records_offset || file_size - records_offset < records_bytes) {
		return FP_ERR_SUPP;
	}
	out->variant = variant;
	out->count = count;
	out->records_offset = (uint32_t)records_offset;
	return FP_OK;
}

/* finish(): the per-page key mixing function (four 16-bit rounds, then four 32-bit quartets). */
static inline void
fp_finish(const uint8_t in[16], uint8_t out[16])
{
	static const uint8_t selectors[4][4][2] = {
		{ { 0, 1 }, { 2, 3 }, { 4, 5 }, { 6, 7 } },
		{ { 2, 1 }, { 0, 3 }, { 4, 7 }, { 6, 5 } },
		{ { 2, 0 }, { 4, 1 }, { 6, 3 }, { 7, 5 } },
		{ { 1, 2 }, { 4, 0 }, { 7, 3 }, { 5, 6 } },
	};
	static const uint32_t round_constants[4] = { 0x68547c2eu, 0x7e05e1deu, 0xd495038bu, 0x0ab24addu };
	static const uint8_t final_selectors[4][4] = {
		{ 0, 1, 2, 3 }, { 0, 2, 4, 6 }, { 0, 3, 5, 7 }, { 4, 5, 6, 7 },
	};
	static const uint32_t final_constants[4] = { 0x5b7198c7u, 0xeb5de22cu, 0x0f8aa8fau, 0xf6e1bb3fu };
	uint32_t initial[8], src[8], dst[8];

	for (size_t i = 0; i < 8; i++) {
		initial[i] = fp_be16(in + 2 * i);
		src[i] = initial[i];
	}
	for (size_t r = 0; r < 4; r++) {
		for (size_t pair = 0; pair < 4; pair++) {
			uint32_t mixed = src[selectors[r][pair][0]] + src[selectors[r][pair][1]];
			uint32_t x = mixed * mixed ^ (mixed >> 16) ^ round_constants[pair];

			dst[pair * 2] = x & 0xffffu;
			dst[pair * 2 + 1] = x >> 16;
		}
		memcpy(src, dst, sizeof(src));
	}
	for (size_t i = 0; i < 4; i++) {
		const uint8_t *q = final_selectors[i];
		uint32_t mixed = ((src[q[1]] << 16) | src[q[0]]) + ((src[q[3]] << 16) | src[q[2]]);
		uint64_t square = (uint64_t)mixed * (uint64_t)mixed;
		uint32_t x = (uint32_t)square ^ (uint32_t)(square >> 32) ^ final_constants[i];
		uint16_t lo = (uint16_t)(initial[i * 2] ^ (x & 0xffffu));
		uint16_t hi = (uint16_t)(initial[i * 2 + 1] ^ (x >> 16));

		fp_put_be16(out + i * 4, lo);
		fp_put_be16(out + i * 4 + 2, hi);
	}
}

/* Page key from the per-page wrapped 16 bytes and the absolute page index (page << 12 encoded BE64). */
static inline int
fp_derive_page_key(const uint8_t work[16], const uint8_t wrapped[16], uint64_t page_index, uint8_t key[16])
{
	const struct ccmode_ecb *ecb = &mc_aes_ecb_encrypt;
	uint8_t page_offset[8], in[48], enc[48], a[16], b[16], c[16], tmp[16];
	uint64_t offset = page_index << 12;
	int rc;

	if (work == NULL || wrapped == NULL || key == NULL) {
		return FP_ERR_ARG;
	}
	fp_put_be64(page_offset, offset);

	memcpy(in, wrapped + 8, 8);
	memcpy(in + 8, page_offset, 8);
	memcpy(in + 16, wrapped, 16);
	memcpy(in + 32, page_offset, 8);
	memcpy(in + 40, wrapped, 8);

	ccecb_ctx_decl(ecb->size, ectx);
	rc = ecb->init(ecb, ectx, 16, work);
	if (rc == 0) {
		rc = ecb->ecb(ectx, 3, in, enc);
	}
	ccecb_ctx_clear(ecb->size, ectx);
	cc_clear(sizeof(in), in);
	if (rc != 0) {
		cc_clear(sizeof(enc), enc);
		return FP_ERR_CRED;
	}

	memcpy(a, enc, 16);
	memcpy(b, enc + 16, 16);
	memcpy(c, enc + 32, 16);
	fp_finish(a, tmp);
	for (size_t i = 0; i < 16; i++) {
		tmp[i] ^= b[i];
	}
	fp_finish(tmp, a);
	for (size_t i = 0; i < 16; i++) {
		a[i] ^= c[i];
	}
	fp_finish(a, key);
	cc_clear(sizeof(enc), enc);
	cc_clear(sizeof(a), a);
	cc_clear(sizeof(b), b);
	cc_clear(sizeof(c), c);
	cc_clear(sizeof(tmp), tmp);
	return FP_OK;
}

/* One encrypted page: record = wrapped[16] || iv[16]; AES-128-CBC decrypt 4096 bytes. */
static inline int
fp_decrypt_page_record(const uint8_t work[16], const uint8_t record[32], uint64_t page_index,
    const void *src, void *dst)
{
	const struct ccmode_cbc *cbc = &mc_aes_cbc_decrypt;
	uint8_t key[16], iv[16];
	int rc;

	if (work == NULL || record == NULL || src == NULL || dst == NULL) {
		return FP_ERR_ARG;
	}
	rc = fp_derive_page_key(work, record, page_index, key);
	if (rc != FP_OK) {
		return rc;
	}
	memcpy(iv, record + 16, 16);

	cccbc_ctx_decl(cbc->size, cctx);
	rc = cbc->init(cbc, cctx, 16, key);
	if (rc == 0) {
		rc = cbc->cbc(cctx, (cccbc_iv *)iv, FP_PAGE_SIZE / 16, src, dst);
	}
	cccbc_ctx_clear(cbc->size, cctx);
	cc_clear(sizeof(key), key);
	cc_clear(sizeof(iv), iv);
	return rc == 0 ? FP_OK : FP_ERR_CRED;
}

/* Read-only page lookup: used by page_decrypt, and by the host test on a loaded state. */
static inline int
fp_state_decrypt_page(const struct fp_state *state, uint64_t page_index, const void *src, void *dst)
{
	if (state == NULL || state->magic != FP_STATE_MAGIC || page_index >= state->count) {
		return FP_ERR_ARG;
	}
	return fp_decrypt_page_record(state->work, state->records + (size_t)page_index * FP_RECORD_SIZE,
	           page_index, src, dst);
}

static inline size_t
fp_state_size(uint32_t count)
{
	if (count == 0 || count > FP_SUPP_MAX_RECORDS) {
		return 0;
	}
	return sizeof(struct fp_state) + (size_t)count * FP_RECORD_SIZE;
}

/*
 * The whole create path on already-read inputs: credentials file image, SINF image, SUPP header +
 * file size, and a callback that fills the page records into the freshly allocated state. Every
 * failure releases what was allocated; the state is only published through *out after the records
 * were read whole.
 */
static inline int
fp_load(const struct fp_allocator *alloc, const uint8_t *creds, size_t creds_len,
    const uint8_t *sinf_blob, size_t sinf_len, const uint8_t *supp_header, size_t supp_header_len,
    uint64_t supp_file_size, fp_read_records_fn read_records, void *read_ctx,
    const char *label, struct fp_state **out, struct fp_load_info *info)
{
	struct fp_sinf sinf;
	struct fp_supp supp;
	struct fp_state *state = NULL;
	uint8_t work[16], fp_md5[16];
	size_t size;
	uint32_t matched = 0;
	int rc;

	if (out != NULL) {
		*out = NULL;
	}
	if (alloc == NULL || alloc->alloc == NULL || alloc->free == NULL || creds == NULL ||
	    sinf_blob == NULL || supp_header == NULL || read_records == NULL || out == NULL ||
	    info == NULL || creds_len == 0 || creds_len % 16 != 0 || creds_len > FP_MAX_CRED_BYTES ||
	    sinf_len == 0 || sinf_len > FP_MAX_SINF_SIZE) {
		return FP_ERR_ARG;
	}
	memset(info, 0, sizeof(*info));

	rc = fp_sinf_parse(sinf_blob, sinf_len, &sinf);
	if (rc != FP_OK) {
		return rc;
	}
	info->user = sinf.user;
	info->key = sinf.key;
	rc = FP_ERR_CRED;
	for (size_t row = 0; row < creds_len / 16; row++) {
		if (fp_derive_work(creds + row * 16, &sinf, work) == FP_OK) {
			matched = (uint32_t)row;
			rc = FP_OK;
			break;
		}
	}
	if (rc != FP_OK) {
		cc_clear(sizeof(work), work);
		return FP_ERR_CRED;
	}

	rc = fp_supp_parse(supp_header, supp_header_len, supp_file_size, &supp);
	if (rc != FP_OK) {
		cc_clear(sizeof(work), work);
		return rc;
	}
	info->pages = supp.count;
	info->variant = supp.variant;
	size = fp_state_size(supp.count);
	if (size == 0) {
		cc_clear(sizeof(work), work);
		return FP_ERR_SUPP;
	}
	state = alloc->alloc(alloc->ctx, size);
	if (state == NULL) {
		cc_clear(sizeof(work), work);
		return FP_ERR_NOMEM;
	}
	memset(state, 0, sizeof(*state));
	state->count = supp.count;
	state->variant = supp.variant;
	memcpy(state->work, work, 16);
	if (label != NULL) {
		size_t n = 0;

		while (n < sizeof(state->name) - 1 && label[n] != 0) {
			state->name[n] = label[n];
			n++;
		}
		state->name[n] = 0;
	}
	cc_clear(sizeof(work), work);

	rc = read_records(read_ctx, supp.records_offset, state->records,
	    (size_t)supp.count * FP_RECORD_SIZE);
	if (rc != 0) {
		cc_clear(size, state);
		alloc->free(alloc->ctx, state, size);
		return FP_ERR_IO;
	}
	state->magic = FP_STATE_MAGIC;

	fp_md5_two(creds + (size_t)matched * 16, 16, NULL, 0, fp_md5);
	info->user = sinf.user;
	info->key = sinf.key;
	info->cred_index = matched;
	memcpy(info->cred_fp, fp_md5, 4);
	info->pages = supp.count;
	info->variant = supp.variant;
	info->state_bytes = size;
	cc_clear(sizeof(fp_md5), fp_md5);
	*out = state;
	return FP_OK;
}

/* Zero and release a state; the kernel's crypt_end and the host test both call this. */
static inline void
fp_state_free(const struct fp_allocator *alloc, struct fp_state *state)
{
	size_t size;

	if (alloc == NULL || alloc->free == NULL || state == NULL || state->magic != FP_STATE_MAGIC) {
		return;
	}
	size = fp_state_size(state->count);
	if (size == 0) {
		return;
	}
	cc_clear(size, state);
	alloc->free(alloc->ctx, state, size);
}

#endif /* _IOKIT_FAIRPLAY_CORE_H */
