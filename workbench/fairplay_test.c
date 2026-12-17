/*
 * Host tests of the FairPlay crypter's pure core (drivers/iokit/fairplay_core.h): SINF atom parsing,
 * credential unwrapping, SUPP header validation, page-key derivation and page decryption, and the
 * whole load path with an instrumented allocator and record reader (allocation failure, short read,
 * malformed inputs: nothing allocated or left allocated, nothing published on failure).
 *
 * The AES and MD5 implementations are the kernel's own minicrypto, built here as minicrypto_test
 * builds them. Expected work/page keys are independent vectors computed with Python's hashlib and
 * cryptography (the same derivation as core.py / ipadecrypt).
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "iokit/Kernel/fairplay_core.h"
#include "minicrypto.h"

static int failures, checks;

#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

static void
be32_put(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static size_t
put_atom(uint8_t *dst, const char tag[4], const uint8_t *body, size_t body_len)
{
	be32_put(dst, (uint32_t)(body_len + 8));
	memcpy(dst + 4, tag, 4);
	if (body_len != 0) {
		memcpy(dst + 8, body, body_len);
	}
	return body_len + 8;
}

static void
aes_cbc_encrypt_ref(const uint8_t key[16], const uint8_t iv[16], const uint8_t *in, uint8_t *out, size_t len)
{
	const struct ccmode_cbc *cbc = &mc_aes_cbc_encrypt;
	uint8_t chain[16];

	memcpy(chain, iv, 16);
	cccbc_ctx_decl(cbc->size, ctx);
	CHECK(cbc->init(cbc, ctx, 16, key) == 0, "cbc encrypt init");
	CHECK(cbc->cbc(ctx, (cccbc_iv *)chain, len / 16, in, out) == 0, "cbc encrypt update");
	cccbc_ctx_clear(cbc->size, ctx);
}

/* Synthetic vector: credential, name, iviv, work key and clear priv record. */
static const uint8_t vec_cred[16] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
	                              0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f };
static const uint8_t vec_iviv[16] = { 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
	                              0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f };
static const uint8_t vec_work[16] = { 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
	                              0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f };
static const uint8_t vec_iv[16] = { 0x59, 0x3a, 0xff, 0x6d, 0xe7, 0xb3, 0xbc, 0x81,
	                            0x8c, 0x16, 0xba, 0x82, 0x60, 0x6f, 0x1d, 0x6f };
static const char vec_name[] = "com.example.fairplay.test";

static size_t
build_sinf(uint8_t *out, const uint8_t cred[16], const uint8_t work[16], size_t priv_len)
{
	uint8_t clear[448], priv[448], key[16];
	uint8_t name_body[256], iviv_atom[24], user_atom[12], key_atom[12], priv_atom[448 + 8];
	uint8_t righ_body[80], zero[136];
	uint8_t schi_body[1536], sinf_body[1536];
	size_t off, schi_len, sinf_len;

	CHECK(priv_len == 440 || priv_len == 448, "priv_len %zu", priv_len);
	memset(clear, 0, sizeof(clear));
	memcpy(clear, "itun", 4);
	memcpy(clear + 20, "key ", 4);
	memcpy(clear + 24, work, 16);
	memcpy(clear + 44, "iviv", 4);
	for (size_t i = 0; i < 16; i++) {
		key[i] = cred[i] ^ 0x30;
	}
	aes_cbc_encrypt_ref(key, vec_iv, clear, priv, priv_len == 440 ? 432 : 448);
	if (priv_len == 440) {
		memset(priv + 432, 0, 8);
	}

	memset(name_body, 0, sizeof(name_body));
	memcpy(name_body, vec_name, sizeof(vec_name) - 1);
	memset(righ_body, 0, sizeof(righ_body));
	memset(zero, 0, sizeof(zero));

	be32_put(user_atom, 12);
	memcpy(user_atom + 4, "user", 4);
	user_atom[8] = 0x0d; user_atom[9] = 0x2c; user_atom[10] = 0xac; user_atom[11] = 0x34;

	be32_put(key_atom, 12);
	memcpy(key_atom + 4, "key ", 4);
	key_atom[8] = 0x00; key_atom[9] = 0x00; key_atom[10] = 0x00; key_atom[11] = 0x2f;

	be32_put(iviv_atom, 24);
	memcpy(iviv_atom + 4, "iviv", 4);
	memcpy(iviv_atom + 8, vec_iviv, 16);

	memcpy(priv_atom, priv, priv_len);
	memset(priv_atom + priv_len, 0, 8);     /* (room for a bad trailer to be set later) */

	off = 0;
	schi_len = put_atom(schi_body + off, "user", user_atom + 8, 4);
	off += schi_len;
	schi_len = put_atom(schi_body + off, "key ", key_atom + 8, 4);
	off += schi_len;
	schi_len = put_atom(schi_body + off, "iviv", iviv_atom + 8, 16);
	off += schi_len;
	schi_len = put_atom(schi_body + off, "righ", righ_body, sizeof(righ_body));
	off += schi_len;
	schi_len = put_atom(schi_body + off, "name", name_body, sizeof(name_body));
	off += schi_len;
	schi_len = put_atom(schi_body + off, "priv", priv_atom, priv_len);
	off += schi_len;
	schi_len = off;

	off = 0;
	sinf_len = put_atom(sinf_body + off, "frma", zero, 4);
	off += sinf_len;
	sinf_len = put_atom(sinf_body + off, "schm", zero, 12);
	off += sinf_len;
	sinf_len = put_atom(sinf_body + off, "schi", schi_body, schi_len);
	off += sinf_len;
	sinf_len = put_atom(sinf_body + off, "sign", zero, 128);
	off += sinf_len;
	sinf_len = off;

	CHECK(put_atom(out, "sinf", sinf_body, sinf_len) == sinf_len + 8, "sinf build");
	return sinf_len + 8;
}

static void
test_sinf_and_work(void)
{
	uint8_t sinf[2048], md5[16], work[16], bad_cred[16];
	struct fp_sinf parsed;
	size_t len;

	len = build_sinf(sinf, vec_cred, vec_work, 440);
	CHECK(len == 1032, "synthetic SINF is 1032 bytes: %zu", len);
	fp_md5_two((const uint8_t *)vec_name, sizeof(vec_name) - 1, vec_iviv, 16, md5);
	CHECK(memcmp(md5, vec_iv, 16) == 0, "MD5(name || iviv)");

	CHECK(fp_sinf_parse(sinf, len, &parsed) == FP_OK, "parse 440");
	CHECK(parsed.user == 0x0d2cac34u && parsed.key == 0x0000002fu, "selector %08x:%08x", parsed.user, parsed.key);
	CHECK(parsed.name_len == sizeof(vec_name) - 1 && memcmp(parsed.name, vec_name, parsed.name_len) == 0, "name trimmed");
	CHECK(parsed.priv_len == 440 && parsed.iviv != NULL, "priv 440");

	memset(work, 0, sizeof(work));
	CHECK(fp_derive_work(vec_cred, &parsed, work) == FP_OK, "derive 440");
	CHECK(memcmp(work, vec_work, 16) == 0, "work key from independent vector");

	memset(bad_cred, 0x55, sizeof(bad_cred));
	CHECK(fp_derive_work(bad_cred, &parsed, work) != FP_OK, "wrong credential refused");

	/* A 448-byte priv record decrypts whole (with the zero tail encrypted). */
	len = build_sinf(sinf, vec_cred, vec_work, 448);
	CHECK(fp_sinf_parse(sinf, len, &parsed) == FP_OK, "parse 448");
	CHECK(parsed.priv_len == 448, "priv 448");
	CHECK(fp_derive_work(vec_cred, &parsed, work) == FP_OK && memcmp(work, vec_work, 16) == 0, "derive 448");

	/* 440 with a non-zero trailer is rejected at parse and in derive. */
	len = build_sinf(sinf, vec_cred, vec_work, 440);
	{
		size_t at = len - 1032;     /* not used; find the priv atom's final byte */
		(void) at;
		/* The priv atom is the last child of schi; its last byte is at the end of the 1032 layout
		 * before righ/name ordering: locate it by walking from the start. */
		uint8_t *priv_tail = NULL;
		for (size_t i = 8; i + 8 <= len; i++) {
			if (memcmp(sinf + i, "priv", 4) == 0 && i >= 4) {
				uint32_t asz = fp_be32(sinf + i - 4);
				if (asz == 448) {
					priv_tail = sinf + i - 4 + asz - 1;
					break;
				}
			}
		}
		CHECK(priv_tail != NULL, "found priv atom");
		if (priv_tail != NULL) {
			uint8_t saved = *priv_tail;

			*priv_tail = 1;
			CHECK(fp_sinf_parse(sinf, len, &parsed) != FP_OK, "440 non-zero trailer rejected");
			*priv_tail = saved;
		}
	}
}

static void
test_sinf_malformed(void)
{
	uint8_t good[2048], bad[2048];
	struct fp_sinf parsed;
	size_t len = build_sinf(good, vec_cred, vec_work, 440);
	uint8_t work[16];
	size_t cuts[] = { 0, 1, 4, 7, 8, 9, 100, 400, 600, len / 2, len - 8, len - 1 };

	for (size_t i = 0; i < sizeof(cuts) / sizeof(cuts[0]); i++) {
		CHECK(fp_sinf_parse(good, cuts[i], &parsed) != FP_OK, "cut at %zu", cuts[i]);
	}

	memcpy(bad, good, len);
	bad[4] = 'x';
	CHECK(fp_sinf_parse(bad, len, &parsed) != FP_OK, "bad root tag");

	memcpy(bad, good, len);
	bad[7] = 0;     /* root size 0x408 -> 0x400 (too short? then trailing parsed) */
	CHECK(fp_sinf_parse(bad, len, &parsed) != FP_OK, "root size short");

	memcpy(bad, good, len);
	be32_put(bad, 4);
	CHECK(fp_sinf_parse(bad, len, &parsed) != FP_OK, "atom size below header");

	memcpy(bad, good, len);
	be32_put(bad, 0xffffffffu);
	CHECK(fp_sinf_parse(bad, len, &parsed) != FP_OK, "atom size overflow");

	memcpy(bad, good, len);
	{
		/* The righ atom (80-byte body) re-tagged and shrunk to a second 4-byte user atom. */
		uint8_t *p = NULL;
		for (size_t i = 8; i + 4 <= len; i++) {
			if (memcmp(good + i, "righ", 4) == 0) {
				p = bad + i - 4;
				break;
			}
		}
		CHECK(p != NULL, "righ atom present");
		if (p != NULL) {
			be32_put(p, 12);
			memcpy(p + 4, "user", 4);
		}
	}
	CHECK(fp_sinf_parse(bad, len, &parsed) != FP_OK, "duplicate user field");

	memcpy(bad, good, len);
	{
		/* Turn the trailing sign sibling into a second schi. */
		size_t sign_at = len - 136 + 4;
		CHECK(memcmp(bad + sign_at, "sign", 4) == 0, "sign where expected");
		memcpy(bad + sign_at, "schi", 4);
	}
	CHECK(fp_sinf_parse(bad, len, &parsed) != FP_OK, "duplicate schi");

	memcpy(bad, good, len);
	{
		uint8_t *p = NULL;
		for (size_t i = 8; i + 8 <= len; i++) {
			if (memcmp(good + i, "priv", 4) == 0 && fp_be32(good + i - 4) == 448) {
				p = bad + i - 4;
				break;
			}
		}
		CHECK(p != NULL, "priv atom present");
		if (p != NULL) {
			be32_put(p, 8 + 400);
		}
	}
	CHECK(fp_sinf_parse(bad, len, &parsed) != FP_OK, "priv wrong length");

	memcpy(bad, good, len);
	{
		uint8_t *p = NULL;
		for (size_t i = 8; i + 8 <= len; i++) {
			if (memcmp(good + i, "priv", 4) == 0 && fp_be32(good + i - 4) == 448) {
				p = bad + i - 4;
				break;
			}
		}
		if (p != NULL) {
			memcpy(p + 4, "xxxx", 4);
		}
	}
	CHECK(fp_sinf_parse(bad, len, &parsed) != FP_OK, "missing priv");

	/* derive_work input checks */
	CHECK(fp_derive_work(NULL, &parsed, work) != FP_OK, "null credential");
	CHECK(fp_sinf_parse(good, len, &parsed) == FP_OK && fp_derive_work(vec_cred, NULL, work) != FP_OK,
	    "null sinf");
}

static void
test_supp_parse(void)
{
	uint8_t v1[28], v4[8];
	struct fp_supp s;

	memset(v1, 0, sizeof(v1));
	v1[0] = 1;
	v1[1] = '6'; v1[2] = '1'; v1[3] = '2';
	for (int i = 0; i < 20; i++) {
		v1[4 + i] = (uint8_t)(0x80 + i);
	}
	be32_put(v1 + 24, 996);
	CHECK(fp_supp_parse(v1, sizeof(v1), 28 + 996u * 32u, &s) == FP_OK, "v1 ok");
	CHECK(s.variant == 1 && s.count == 996 && s.records_offset == 28, "v1 fields");
	CHECK(fp_supp_parse(v1, sizeof(v1), 28 + 996u * 32u - 1, &s) != FP_OK, "v1 short file");
	CHECK(fp_supp_parse(v1, 27, 28 + 996u * 32u, &s) != FP_OK, "v1 short header");
	CHECK(fp_supp_parse(v1, 8, 28 + 996u * 32u, &s) != FP_OK, "v1 header_len 8");

	memcpy(v4, v1, 4);
	v4[0] = 4;
	be32_put(v4 + 4, 100);
	CHECK(fp_supp_parse(v4, sizeof(v4), 8 + 100u * 32u, &s) == FP_OK, "v4 ok");
	CHECK(s.variant == 4 && s.count == 100 && s.records_offset == 8, "v4 fields");
	CHECK(fp_supp_parse(v4, sizeof(v4), 8 + 100u * 32u - 1, &s) != FP_OK, "v4 short file");
	CHECK(fp_supp_parse(v4, 7, 8 + 100u * 32u, &s) != FP_OK, "v4 short header");
	CHECK(fp_supp_parse(v4, sizeof(v4), UINT64_MAX, &s) == FP_OK, "v4 huge file size ok");

	/* version byte */
	v4[0] = 2;
	CHECK(fp_supp_parse(v4, sizeof(v4), 8 + 100u * 32u, &s) != FP_OK, "bad variant 2");
	v4[0] = 0;
	CHECK(fp_supp_parse(v4, sizeof(v4), 8 + 100u * 32u, &s) != FP_OK, "bad variant 0");

	/* counts: zero, one too large, 32-bit overflow, the cap itself */
	v4[0] = 4;      /* (restore the header after the bad-version cases) */
	be32_put(v4 + 4, 0);
	CHECK(fp_supp_parse(v4, sizeof(v4), UINT64_MAX, &s) != FP_OK, "count zero");
	be32_put(v4 + 4, 0xffffffffu);
	CHECK(fp_supp_parse(v4, sizeof(v4), UINT64_MAX, &s) != FP_OK, "count 0xffffffff");
	be32_put(v4 + 4, FP_SUPP_MAX_RECORDS + 1);
	CHECK(fp_supp_parse(v4, sizeof(v4), UINT64_MAX, &s) != FP_OK, "count over cap");
	be32_put(v4 + 4, FP_SUPP_MAX_RECORDS);
	CHECK(fp_supp_parse(v4, sizeof(v4), UINT64_MAX, &s) == FP_OK, "count at cap");
	CHECK(fp_supp_parse(v4, sizeof(v4), 8u + (uint64_t)FP_SUPP_MAX_RECORDS * 32u, &s) == FP_OK,
	    "count at cap, exact file");
	CHECK(fp_supp_parse(v4, sizeof(v4), 8u + (uint64_t)FP_SUPP_MAX_RECORDS * 32u - 1, &s) != FP_OK,
	    "count at cap, one byte short");

	/* Real phone header: ChatGPT.framework/ChatGPT.supp (v1, count 50996, 1632740 bytes). */
	{
		static const uint8_t real_v1[28] = {
			0x01, 0x36, 0x31, 0x32, 0x3b, 0xf0, 0x68, 0x1b, 0xd4, 0xe7, 0x27, 0xbe,
			0xe6, 0x67, 0x92, 0x01, 0xc4, 0x03, 0xde, 0x97, 0xc8, 0x6a, 0x80, 0x35,
			0x00, 0x00, 0xc7, 0x34,
		};
		uint8_t real_v4[8];

		CHECK(fp_supp_parse(real_v1, sizeof(real_v1), 1632740, &s) == FP_OK, "real v1 header");
		CHECK(s.variant == 1 && s.count == 50996 && s.records_offset == 28, "real v1: %u pages @ %u",
		    s.count, s.records_offset);
		memcpy(real_v4, real_v1, 4);
		real_v4[0] = 4;
		memcpy(real_v4 + 4, real_v1 + 24, 4);
		CHECK(fp_supp_parse(real_v4, sizeof(real_v4), 1632720, &s) == FP_OK, "real v4 header");
		CHECK(s.variant == 4 && s.count == 50996 && s.records_offset == 8, "real v4: %u pages @ %u",
		    s.count, s.records_offset);
	}
}

static void
test_page_keys(void)
{
	struct {
		uint64_t page;
		const char *hex;
	} vectors[] = {
		{ 0, "ab49036bcc15f18e3272742bf50fc204" },
		{ 17, "6464e6b38a045781e20a71d822144e12" },
		{ 50996, "8ad4ec5876995139d0d6868a174099e4" },
	};
	uint8_t wrapped[16], key[16];

	for (int i = 0; i < 16; i++) {
		wrapped[i] = (uint8_t)(0xa0 + i);
	}
	for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
		uint8_t expect[16];
		char got[33];

		for (int j = 0; j < 16; j++) {
			unsigned v;
			sscanf(vectors[i].hex + 2 * j, "%2x", &v);
			expect[j] = (uint8_t)v;
		}
		CHECK(fp_derive_page_key(vec_work, wrapped, vectors[i].page, key) == FP_OK, "page key derive");
		for (int j = 0; j < 16; j++) {
			snprintf(got + 2 * j, 3, "%02x", key[j]);
		}
		CHECK(memcmp(key, expect, 16) == 0, "page key page %llu: got %s want %s",
		    (unsigned long long)vectors[i].page, got, vectors[i].hex);
	}
	CHECK(fp_derive_page_key(NULL, wrapped, 0, key) != FP_OK, "null work");
	CHECK(fp_derive_page_key(vec_work, NULL, 0, key) != FP_OK, "null wrapped");
}

struct test_alloc {
	int alloc_attempts;
	int fail_at;            /* 0-based allocation attempt to fail; negative: never */
	int free_calls;
	int live_blocks;
	size_t live_bytes;
	int bad_free;
	int bad_size;
	int not_zeroed;
	void *ptrs[8];
	size_t sizes[8];
};

static void *
test_alloc(void *ctx, size_t size)
{
	struct test_alloc *a = ctx;
	int attempt = a->alloc_attempts++;
	void *p;

	if (a->fail_at >= 0 && attempt == a->fail_at) {
		return NULL;
	}
	p = calloc(1, size);
	if (p == NULL) {
		return NULL;
	}
	if (a->live_blocks >= 8) {
		free(p);
		return NULL;
	}
	a->ptrs[a->live_blocks] = p;
	a->sizes[a->live_blocks] = size;
	a->live_blocks++;
	a->live_bytes += size;
	return p;
}

static void
test_free(void *ctx, void *ptr, size_t size)
{
	struct test_alloc *a = ctx;
	int found = -1;

	a->free_calls++;
	for (int i = 0; i < a->live_blocks; i++) {
		if (a->ptrs[i] == ptr) {
			found = i;
			break;
		}
	}
	if (found < 0) {
		a->bad_free++;
		return;
	}
	if (a->sizes[found] != size) {
		a->bad_size++;
	}
	for (size_t i = 0; i < 4 && i < size; i++) {
		if (((const uint8_t *)ptr)[i] != 0) {
			a->not_zeroed++;
			break;
		}
	}
	a->live_bytes -= a->sizes[found];
	if (found != a->live_blocks - 1) {
		a->ptrs[found] = a->ptrs[a->live_blocks - 1];
		a->sizes[found] = a->sizes[a->live_blocks - 1];
	}
	a->live_blocks--;
	free(ptr);
}

struct test_read {
	const uint8_t *image;
	size_t image_len;
	int calls;
	uint32_t got_offset;
	size_t got_len;
	int fail_mode;          /* 0 ok, 1 fail before writing, 2 write half then fail */
};

static int
test_read_records(void *ctx, uint32_t records_offset, void *dst, size_t len)
{
	struct test_read *r = ctx;
	size_t n = len;

	r->calls++;
	r->got_offset = records_offset;
	r->got_len = len;
	if (r->fail_mode == 1) {
		return -1;
	}
	if (r->fail_mode == 2) {
		n = len / 2;
	}
	if (records_offset > r->image_len) {
		n = 0;
	} else if (n > r->image_len - records_offset) {
		n = r->image_len - records_offset;
	}
	memcpy(dst, r->image + records_offset, n);
	if (r->fail_mode == 2 || n != len) {
		return -1;
	}
	return 0;
}

static void
build_supp_image(uint8_t *img, size_t count, uint8_t variant, const uint8_t *records)
{
	size_t hdr = variant == 1 ? 28 : 8;
	size_t rec = count * 32u;
	size_t total = hdr + rec + 840;     /* (the real assets carry a 840-byte certificate envelope) */

	memset(img, 0, total);
	img[0] = variant;
	img[1] = '6'; img[2] = '1'; img[3] = '2';
	if (variant == 1) {
		for (int i = 0; i < 20; i++) {
			img[4 + i] = (uint8_t)(0x30 + i);
		}
	}
	be32_put(img + hdr - 4, (uint32_t)count);
	memcpy(img + hdr, records, rec);
}

static void
test_load_and_decrypt(void)
{
	static const uint8_t wrong_cred[16] = {
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	};
	uint8_t creds[32], sinf[2048], records[18 * 32], img[2048], ct[4096], plain[4096], out[4096];
	uint8_t wrapped[16], iv[16], page_key[16];
	char got[33];
	struct fp_sinf parsed;
	struct fp_allocator alloc;
	struct fp_state *state = NULL;
	struct fp_load_info info;
	struct test_alloc ta;
	struct test_read tr;
	size_t sinf_len, img_len;

	memcpy(creds, wrong_cred, 16);
	memcpy(creds + 16, vec_cred, 16);
	sinf_len = build_sinf(sinf, vec_cred, vec_work, 440);
	CHECK(fp_sinf_parse(sinf, sinf_len, &parsed) == FP_OK, "parse synthetic sinf");
	memset(records, 0, sizeof(records));
	for (int i = 0; i < 16; i++) {
		wrapped[i] = (uint8_t)(0xa0 + i);
		iv[i] = (uint8_t)(0xb0 + i);
	}
	memcpy(records + 17 * 32, wrapped, 16);
	memcpy(records + 17 * 32 + 16, iv, 16);
	build_supp_image(img, 18, 1, records);
	img_len = 28 + sizeof(records) + 840;
	CHECK(img_len <= sizeof(img), "supp image fits");

	memset(&ta, 0, sizeof(ta));
	ta.fail_at = -1;
	alloc.alloc = test_alloc;
	alloc.free = test_free;
	alloc.ctx = &ta;
	memset(&tr, 0, sizeof(tr));
	tr.image = img;
	tr.image_len = img_len;

	CHECK(fp_load(&alloc, creds, sizeof(creds), sinf, sinf_len, img, 28, img_len,
	    test_read_records, &tr, "ChatGPT", &state, &info) == FP_OK, "load ok");
	CHECK(state != NULL && state->magic == FP_STATE_MAGIC, "state published");
	CHECK(info.user == 0x0d2cac34u && info.key == 0x0000002fu, "selector");
	CHECK(info.cred_index == 1, "second row matched: %u", info.cred_index);
	CHECK(info.cred_fp[0] == 0x1a && info.cred_fp[1] == 0xc1 && info.cred_fp[2] == 0xef &&
	    info.cred_fp[3] == 0x01, "credential fingerprint %02x%02x%02x%02x",
	    info.cred_fp[0], info.cred_fp[1], info.cred_fp[2], info.cred_fp[3]);
	CHECK(info.pages == 18 && info.variant == 1, "pages/variant");
	CHECK(info.state_bytes == sizeof(struct fp_state) + 18u * 32u, "state bytes %zu", info.state_bytes);
	CHECK(ta.alloc_attempts == 1 && ta.live_blocks == 1 && ta.live_bytes == info.state_bytes, "allocated once");
	CHECK(tr.calls == 1 && tr.got_offset == 28 && tr.got_len == 18u * 32u, "records read offset/len");
	CHECK(state != NULL && memcmp(state->work, vec_work, 16) == 0, "state work key");
	CHECK(state != NULL && strcmp(state->name, "ChatGPT") == 0, "state label");
	CHECK(state != NULL && memcmp(state->records + 17 * 32, wrapped, 16) == 0 &&
	    memcmp(state->records + 17 * 32 + 16, iv, 16) == 0, "record 17");
	if (state == NULL) {
		return;
	}

	/* Page 17 decrypted with the independently computed page key. */
	{
		const char *pk_hex = "6464e6b38a045781e20a71d822144e12";

		for (int j = 0; j < 16; j++) {
			unsigned v;
			sscanf(pk_hex + 2 * j, "%2x", &v);
			page_key[j] = (uint8_t)v;
		}
		for (size_t i = 0; i < sizeof(plain); i++) {
			plain[i] = (uint8_t)((i * 7 + 3) & 0xff);
		}
		aes_cbc_encrypt_ref(page_key, iv, plain, ct, sizeof(ct));
		memset(out, 0, sizeof(out));
		CHECK(fp_state_decrypt_page(state, 17, ct, out) == FP_OK, "decrypt page 17");
		CHECK(memcmp(out, plain, sizeof(plain)) == 0, "page 17 plaintext");
		for (int j = 0; j < 16; j++) {
			snprintf(got + 2 * j, 3, "%02x", state->work[j]);
		}
		CHECK(strcmp(got, "202122232425262728292a2b2c2d2e2f") == 0, "work hex");
	}

	/* Out-of-range pages fail before touching the output. */
	memset(out, 0xcc, sizeof(out));
	CHECK(fp_state_decrypt_page(state, 18, ct, out) != FP_OK, "page == count refused");
	CHECK(out[0] == 0xcc && out[4095] == 0xcc, "output untouched on bad page");
	CHECK(fp_state_decrypt_page(state, UINT64_MAX, ct, out) != FP_OK, "page UINT64_MAX refused");
	CHECK(fp_state_decrypt_page(NULL, 0, ct, out) != FP_OK, "null state refused");

	fp_state_free(&alloc, state);
	CHECK(ta.free_calls == 1 && ta.live_blocks == 0 && ta.live_bytes == 0, "freed after use");
	CHECK(ta.bad_free == 0 && ta.bad_size == 0 && ta.not_zeroed == 0, "clean free");
	if (ta.live_blocks == 0) {
		state = NULL;
	}

	/* Allocation failure at the state allocation. */
	memset(&ta, 0, sizeof(ta));
	ta.fail_at = 0;
	alloc.ctx = &ta;
	memset(&tr, 0, sizeof(tr));
	tr.image = img;
	tr.image_len = img_len;
	state = (struct fp_state *)0x1;
	CHECK(fp_load(&alloc, creds, sizeof(creds), sinf, sinf_len, img, 28, img_len,
	    test_read_records, &tr, "ChatGPT", &state, &info) == FP_ERR_NOMEM, "alloc failure reported");
	CHECK(state == NULL, "nothing published on alloc failure");
	CHECK(ta.alloc_attempts == 1 && ta.live_blocks == 0 && ta.live_bytes == 0, "no leak on alloc failure");
	CHECK(tr.calls == 0, "no records read after failed alloc");

	/* Read failure: partial write then error; state freed and wiped, nothing published. */
	memset(&ta, 0, sizeof(ta));
	ta.fail_at = -1;
	alloc.ctx = &ta;
	memset(&tr, 0, sizeof(tr));
	tr.image = img;
	tr.image_len = img_len;
	tr.fail_mode = 2;
	state = (struct fp_state *)0x1;
	CHECK(fp_load(&alloc, creds, sizeof(creds), sinf, sinf_len, img, 28, img_len,
	    test_read_records, &tr, "ChatGPT", &state, &info) == FP_ERR_IO, "read failure reported");
	CHECK(state == NULL, "nothing published on read failure");
	CHECK(ta.alloc_attempts == 1 && ta.free_calls == 1 && ta.live_blocks == 0 && ta.live_bytes == 0,
	    "state freed on read failure");
	CHECK(ta.bad_free == 0 && ta.bad_size == 0 && ta.not_zeroed == 0, "read-failure cleanup clean");
	CHECK(tr.calls == 1, "read attempted once");

	/* Failure before allocation: no allocator call at all. */
	{
		struct {
			const char *what;
			const uint8_t *c;
			size_t clen;
			const uint8_t *s;
			size_t slen;
			const uint8_t *h;
			size_t hlen;
			uint64_t fsize;
			int want;
		} cases[] = {
			{ "wrong credential", wrong_cred, 16, sinf, sinf_len, img, 28, img_len, FP_ERR_CRED },
			{ "truncated SINF", creds, 32, sinf, sinf_len - 1, img, 28, img_len, FP_ERR_SINF },
			{ "bad SUPP header", creds, 32, sinf, sinf_len, img, 28, 28 + 100, FP_ERR_SUPP },
			{ "zero credentials", creds, 0, sinf, sinf_len, img, 28, img_len, FP_ERR_ARG },
			{ "odd credentials", creds, 17, sinf, sinf_len, img, 28, img_len, FP_ERR_ARG },
			{ "oversized credentials", creds, FP_MAX_CRED_BYTES + 16, sinf, sinf_len, img, 28, img_len,
			  FP_ERR_ARG },
		};

		for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
			memset(&ta, 0, sizeof(ta));
			ta.fail_at = -1;
			alloc.ctx = &ta;
			memset(&tr, 0, sizeof(tr));
			tr.image = img;
			tr.image_len = img_len;
			state = (struct fp_state *)0x1;
			CHECK(fp_load(&alloc, cases[i].c, cases[i].clen, cases[i].s, cases[i].slen, cases[i].h,
			    cases[i].hlen, cases[i].fsize, test_read_records, &tr, "x", &state, &info) ==
			    cases[i].want, "%s -> %d", cases[i].what, cases[i].want);
			CHECK(state == NULL, "%s: nothing published", cases[i].what);
			CHECK(ta.alloc_attempts == 0 && ta.live_blocks == 0, "%s: no allocation", cases[i].what);
			CHECK(tr.calls == 0, "%s: no records read", cases[i].what);
		}
	}

	/* v4 table (records at offset 8) and a 448-byte priv record. */
	{
		uint8_t records4[18 * 32];

		memset(records4, 0, sizeof(records4));
		memcpy(records4 + 17 * 32, wrapped, 16);
		memcpy(records4 + 17 * 32 + 16, iv, 16);
		build_supp_image(img, 18, 4, records4);
		img_len = 8 + sizeof(records4) + 840;
		sinf_len = build_sinf(sinf, vec_cred, vec_work, 448);
		memset(&ta, 0, sizeof(ta));
		ta.fail_at = -1;
		alloc.ctx = &ta;
		memset(&tr, 0, sizeof(tr));
		tr.image = img;
		tr.image_len = img_len;
		state = NULL;
		CHECK(fp_load(&alloc, creds, sizeof(creds), sinf, sinf_len, img, 8, img_len,
		    test_read_records, &tr, "v4", &state, &info) == FP_OK, "v4 load ok");
		CHECK(state != NULL && info.variant == 4 && info.pages == 18 && tr.got_offset == 8 &&
		    tr.got_len == 18u * 32u, "v4 fields and records offset");
		if (state != NULL) {
			memset(out, 0, sizeof(out));
			CHECK(fp_state_decrypt_page(state, 17, ct, out) == FP_OK &&
			    memcmp(out, plain, sizeof(plain)) == 0, "v4 page 17 decrypts");
			fp_state_free(&alloc, state);
		}
		CHECK(ta.live_blocks == 0 && ta.live_bytes == 0 && ta.free_calls == 1, "v4 freed");
	}
}

int
main(void)
{
	test_sinf_and_work();
	test_sinf_malformed();
	test_supp_parse();
	test_page_keys();
	test_load_and_decrypt();

	printf("fairplay_test: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
