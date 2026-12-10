/*
 * A file of a FAT12/16/32 volume, read whole: what Android mounts read-only as /vendor/firmware_mnt (the phone's
 * "modem" partition, NON-HLOS.bin), so that a driver takes a DSP's firmware where the phone keeps it rather than
 * from a copy in an image of ours (board/mpss.c: the modem's image and the files it asks for over TFTP). Read only;
 * nothing is ever written. Long names are matched (the modem asks for modem_pr/mcfg/configs/...), case ignored, as
 * Android's vfat matches them.
 *
 * Everything goes through the caller's read(context, offset, buffer, length) -> 0 or an errno, so the same code runs
 * on the phone over a partition (hakios_ufs_read_partition) and on the host over a file (workbench/fatfile_test.c).
 * Memory: fat_alloc()/fat_free() are the caller's (kalloc_data/kfree_data in the kernel).
 *
 *   fat_open(&volume, read, context)            the boot sector and the whole FAT, kept in volume
 *   fat_file(&volume, "image/modem.mdt", max, &data, &size)   the file, in memory of fat_alloc(size); ENOENT, EFBIG
 *   fat_close(&volume)
 */
#ifndef HAKIOS_FATFILE_H
#define HAKIOS_FATFILE_H

typedef int (*fat_read_t)(void *context, uint64_t offset, uint8_t *buffer, uint64_t length);

struct fat_volume {
	fat_read_t read;
	void *context;
	uint32_t bytes_per_sector, sectors_per_cluster, cluster_bytes;
	uint32_t bits;                  /* 12, 16 or 32 */
	uint64_t fat_offset;            /* the first FAT, in bytes from the volume's start */
	uint32_t fat_bytes;
	uint8_t *fat;                   /* the whole first FAT */
	uint64_t root_offset;           /* FAT12/16: the fixed root directory */
	uint32_t root_bytes;
	uint32_t root_cluster;          /* FAT32: the root directory's first cluster */
	uint64_t data_offset;           /* cluster 2 */
	uint32_t clusters;              /* data clusters: valid numbers are 2 .. clusters + 1 */
};

static inline uint16_t
fat_le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static inline uint32_t
fat_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void
fat_close(struct fat_volume *v)
{
	if (v->fat != NULL) {
		fat_free(v->fat, v->fat_bytes);
	}
	memset(v, 0, sizeof(*v));
}

static int
fat_open(struct fat_volume *v, fat_read_t read, void *context)
{
	uint8_t boot[512];
	uint32_t reserved, fats, root_entries, total, fat_sectors, root_sectors, data_sectors;
	int error;

	memset(v, 0, sizeof(*v));
	v->read = read;
	v->context = context;
	if ((error = read(context, 0, boot, sizeof(boot))) != 0) {
		return error;
	}
	if (boot[510] != 0x55 || boot[511] != 0xaa) {
		return EINVAL;
	}
	v->bytes_per_sector = fat_le16(boot + 11);
	v->sectors_per_cluster = boot[13];
	reserved = fat_le16(boot + 14);
	fats = boot[16];
	root_entries = fat_le16(boot + 17);
	total = fat_le16(boot + 19) != 0 ? fat_le16(boot + 19) : fat_le32(boot + 32);
	fat_sectors = fat_le16(boot + 22) != 0 ? fat_le16(boot + 22) : fat_le32(boot + 36);
	if ((v->bytes_per_sector != 512 && v->bytes_per_sector != 1024 && v->bytes_per_sector != 2048 &&
	    v->bytes_per_sector != 4096) || v->sectors_per_cluster == 0 ||
	    (v->sectors_per_cluster & (v->sectors_per_cluster - 1)) != 0 || reserved == 0 || fats == 0 || fat_sectors == 0 ||
	    total == 0) {
		return EINVAL;
	}
	root_sectors = (root_entries * 32 + v->bytes_per_sector - 1) / v->bytes_per_sector;
	if ((uint64_t)reserved + (uint64_t)fats * fat_sectors + root_sectors >= total) {
		return EINVAL;
	}
	data_sectors = total - reserved - fats * fat_sectors - root_sectors;
	v->clusters = data_sectors / v->sectors_per_cluster;
	v->bits = v->clusters < 4085 ? 12 : v->clusters < 65525 ? 16 : 32;
	if ((v->bits == 32) != (root_entries == 0)) {
		return EINVAL;
	}
	v->cluster_bytes = v->bytes_per_sector * v->sectors_per_cluster;
	v->fat_offset = (uint64_t)reserved * v->bytes_per_sector;
	/* (only as much of the FAT as the clusters need: the rest of its sectors is padding) */
	v->fat_bytes = (uint32_t)(((uint64_t)(v->clusters + 2) * v->bits + 7) / 8);
	if (v->fat_bytes > (uint64_t)fat_sectors * v->bytes_per_sector) {
		return EINVAL;
	}
	v->root_offset = v->fat_offset + (uint64_t)fats * fat_sectors * v->bytes_per_sector;
	v->root_bytes = root_sectors * v->bytes_per_sector;
	v->root_cluster = v->bits == 32 ? fat_le32(boot + 44) : 0;
	v->data_offset = v->root_offset + v->root_bytes;
	if ((v->fat = fat_alloc(v->fat_bytes)) == NULL) {
		return ENOMEM;
	}
	if ((error = read(context, v->fat_offset, v->fat, v->fat_bytes)) != 0) {
		fat_close(v);
		return error;
	}
	return 0;
}

/* the cluster after c in its chain; 0 at the end, or for anything that is not a cluster of the volume */
static uint32_t
fat_next(const struct fat_volume *v, uint32_t c)
{
	uint32_t next;

	if (c < 2 || c > v->clusters + 1) {
		return 0;
	}
	if (v->bits == 12) {
		uint32_t at = c + c / 2;

		next = fat_le16(v->fat + at);
		next = (c & 1) ? next >> 4 : next & 0xfff;
	} else if (v->bits == 16) {
		next = fat_le16(v->fat + 2 * c);
	} else {
		next = fat_le32(v->fat + 4 * c) & 0x0fffffff;
	}
	return next >= 2 && next <= v->clusters + 1 ? next : 0;
}

/*
 * Up to `length` bytes of the chain from cluster `first` into `buffer`, runs of consecutive clusters read at once.
 * EIO for a chain that ends first, or loops (it is followed for no more clusters than the volume has).
 */
static int
fat_chain_read(const struct fat_volume *v, uint32_t first, uint8_t *buffer, uint64_t length)
{
	uint32_t c = first, run, steps = 0;
	uint64_t done = 0;
	int error;

	while (done < length) {
		if (c < 2 || c > v->clusters + 1) {
			return EIO;
		}
		/* the run of clusters c, c + 1, ... that follow each other in the chain and on the volume */
		run = 1;
		while ((uint64_t)run * v->cluster_bytes < length - done && fat_next(v, c + run - 1) == c + run) {
			run++;
		}
		steps += run;
		if (steps > v->clusters) {
			return EIO;
		}
		{
			uint64_t bytes = (uint64_t)run * v->cluster_bytes;

			if (bytes > length - done) {
				bytes = length - done;
			}
			error = v->read(v->context, v->data_offset + (uint64_t)(c - 2) * v->cluster_bytes, buffer + done, bytes);
			if (error != 0) {
				return error;
			}
			done += bytes;
		}
		if (done < length) {
			c = fat_next(v, c + run - 1);
		}
	}
	return 0;
}

/* how many bytes a directory's chain holds (the clusters in it, bounded as above) */
static uint64_t
fat_chain_bytes(const struct fat_volume *v, uint32_t first)
{
	uint64_t n = 0;

	for (uint32_t c = first; c >= 2 && c <= v->clusters + 1 && n < v->clusters; c = fat_next(v, c)) {
		n++;
	}
	return n * v->cluster_bytes;
}

static inline char
fat_lower(char c)
{
	return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

/* does the name match component[0..length), case ignored */
static bool
fat_same(const char *name, const char *component, size_t length)
{
	size_t i;

	for (i = 0; i < length; i++) {
		if (name[i] == 0 || fat_lower(name[i]) != fat_lower(component[i])) {
			return false;
		}
	}
	return name[i] == 0;
}

/*
 * The entry named component[0..length) in a directory's bytes: its first cluster, size and attributes. A long name
 * (its entries before the short one, last part first) is taken when its checksum is the short name's; characters
 * beyond ASCII never match (no path here has any). ENOENT if none.
 */
static int
fat_find(const uint8_t *dir, uint64_t bytes, const char *component, size_t length, uint32_t *cluster, uint32_t *size,
    uint8_t *attributes, bool fat32)
{
	char long_name[261];
	int long_parts = -1;            /* -1: no long name being gathered */
	uint8_t long_sum = 0;

	for (uint64_t at = 0; at + 32 <= bytes; at += 32) {
		const uint8_t *e = dir + at;

		if (e[0] == 0) {
			break;
		}
		if (e[0] == 0xe5) {
			long_parts = -1;
			continue;
		}
		if ((e[11] & 0x3f) == 0x0f) {
			static const uint8_t places[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
			unsigned order = e[0] & 0x1f;

			if (order == 0 || order > 20) {
				long_parts = -1;
				continue;
			}
			if (e[0] & 0x40) {
				memset(long_name, 0, sizeof(long_name));
				long_parts = (int)order;
				long_sum = e[13];
			} else if (long_parts < 0 || e[13] != long_sum) {
				long_parts = -1;
				continue;
			}
			for (unsigned i = 0; i < 13; i++) {
				uint16_t ch = fat_le16(e + places[i]);
				unsigned to = (order - 1) * 13 + i;

				if (ch == 0 || ch == 0xffff || to >= sizeof(long_name) - 1) {
					continue;
				}
				long_name[to] = ch < 0x80 ? (char)ch : '\x7f';
			}
			continue;
		}
		if (e[11] & 0x08) {             /* the volume's label */
			long_parts = -1;
			continue;
		}
		{
			char short_name[13];
			unsigned n = 0;
			uint8_t sum = 0;
			bool long_ok;

			for (unsigned i = 0; i < 11; i++) {
				sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + e[i]);
			}
			long_ok = long_parts > 0 && sum == long_sum;
			for (unsigned i = 0; i < 8 && e[i] != ' '; i++) {
				short_name[n++] = (char)(i == 0 && e[0] == 0x05 ? 0xe5 : e[i]);
			}
			if (e[8] != ' ') {
				short_name[n++] = '.';
				for (unsigned i = 8; i < 11 && e[i] != ' '; i++) {
					short_name[n++] = (char)e[i];
				}
			}
			short_name[n] = 0;
			if ((long_ok && fat_same(long_name, component, length)) || fat_same(short_name, component, length)) {
				*cluster = fat_le16(e + 26) | (fat32 ? (uint32_t)fat_le16(e + 20) << 16 : 0);
				*size = fat_le32(e + 28);
				*attributes = e[11];
				return 0;
			}
			long_parts = -1;
		}
	}
	return ENOENT;
}

/*
 * The file at `path` ("image/modem.mdt", '/' between the parts, no leading '/'), whole, in memory of fat_alloc(*size)
 * that is the caller's to give back with fat_free(). ENOENT: no such file (or a part of the path is not a directory);
 * EFBIG: larger than `max`; EIO: the volume's chains are broken.
 */
static int
fat_file(const struct fat_volume *v, const char *path, uint64_t max, uint8_t **data, uint64_t *size)
{
	uint8_t *dir;
	uint64_t dir_bytes;
	uint32_t cluster = 0, file_size = 0;
	uint8_t attributes = 0x10;
	int error;

	*data = NULL;
	*size = 0;
	if (v->fat == NULL) {
		return ENXIO;
	}
	/* the root */
	if (v->bits == 32) {
		dir_bytes = fat_chain_bytes(v, v->root_cluster);
	} else {
		dir_bytes = v->root_bytes;
	}
	if (dir_bytes == 0 || (dir = fat_alloc(dir_bytes)) == NULL) {
		return dir_bytes == 0 ? EIO : ENOMEM;
	}
	error = v->bits == 32 ? fat_chain_read(v, v->root_cluster, dir, dir_bytes) : v->read(v->context, v->root_offset, dir, dir_bytes);
	while (error == 0) {
		const char *slash = strchr(path, '/');
		size_t length = slash != NULL ? (size_t)(slash - path) : strlen(path);

		if (length == 0 || (error = fat_find(dir, dir_bytes, path, length, &cluster, &file_size, &attributes,
		    v->bits == 32)) != 0) {
			error = ENOENT;
			break;
		}
		fat_free(dir, dir_bytes);
		dir = NULL;
		if (slash == NULL) {
			break;
		}
		path = slash + 1;
		if (!(attributes & 0x10) || cluster == 0) {
			error = ENOENT;
			break;
		}
		dir_bytes = fat_chain_bytes(v, cluster);
		if (dir_bytes == 0 || (dir = fat_alloc(dir_bytes)) == NULL) {
			error = dir_bytes == 0 ? EIO : ENOMEM;
			break;
		}
		error = fat_chain_read(v, cluster, dir, dir_bytes);
	}
	if (dir != NULL) {
		fat_free(dir, dir_bytes);
	}
	if (error != 0) {
		return error;
	}
	if (attributes & 0x10) {
		return ENOENT;
	}
	if (file_size > max) {
		return EFBIG;
	}
	/* (an empty file is given as one byte of memory, so the caller always has something to give back) */
	if ((*data = fat_alloc(file_size != 0 ? file_size : 1)) == NULL) {
		return ENOMEM;
	}
	if (file_size != 0 && (error = fat_chain_read(v, cluster, *data, file_size)) != 0) {
		fat_free(*data, file_size);
		*data = NULL;
		return error;
	}
	*size = file_size;
	return 0;
}

#endif
