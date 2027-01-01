/*
 * Is the shared cache of this process the one our addresses are from? system_addresses.h (darwin/tools/system-addresses.py)
 * has the cache's UUID beside them. Two systems with one build number have other caches, and a library can come to run on
 * a system it was not built for (a kernel tried from RAM over another image): what reads or replaces something at a bare
 * address, with no instructions there to compare first, asks this before.
 */
#pragma once
#include <stdbool.h>
#include <string.h>

static inline bool
system_cache_is_ours(const void *cache)
{
	static const unsigned char ours[16] = HAKIOS_CACHE_UUID;

	return cache != NULL && memcmp((const char *)cache + 0x58, ours, sizeof(ours)) == 0;    /* dyld_cache_header.uuid */
}
