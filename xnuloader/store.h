/*
 * What the phone keeps of its own in the `cust` partition, so that it does not need the computer
 * for everything: the stock Android boot image (to go back to Android) and the XNU payload the
 * loader runs (kernel + root.apfs + the kernel's arguments).
 *
 * The partition holds a small table and then the blobs, written by the host once:
 *
 *   header (1 MiB):  "HACIST01", version, count, the table name/offset/size/crc32
 *   data:            the blobs, 1 MiB apart (tools/make-cust.py builds the whole image)
 *
 * Only reads here. The one write is in store_restore(), and it writes a blob into the partition
 * it belongs to (the stock boot image into `boot`), which is what going back to Android means.
 *
 * Why cust: it is the only partition of this phone that is both big enough (1 GiB) and not
 * Android's to keep -- `userdata` is, and nothing here touches it.
 */
#ifndef XNULOADER_STORE_H
#define XNULOADER_STORE_H

#define STORE_MAGIC         "HACIST01"
#define STORE_VERSION       1
#define STORE_ENTRIES       8
#define STORE_NAME          24
#define STORE_CHUNK         (1u << 20)  /* how much is moved between the two partitions at a time */

struct store_entry {
	char name[STORE_NAME];
	uint64_t offset;
	uint64_t size;
	uint32_t crc;
	uint32_t reserved;
} __attribute__((packed));

struct store_header {
	char magic[8];
	uint32_t version;
	uint32_t count;
	uint32_t data_offset;
	uint32_t reserved;
	struct store_entry entries[STORE_ENTRIES];
} __attribute__((packed));

static struct {
	int looked;                     /* the partition has been looked for */
	int present;                    /* a table with our magic is there */
	int tried;
	efi_block_io *bio;
	uint64_t block_size;
	struct store_header header;
	const char *note;
} STORE;

static uint8_t store_read_buf[STORE_CHUNK] __attribute__((aligned(0x1000)));
static uint8_t store_check_buf[STORE_CHUNK] __attribute__((aligned(0x1000)));

/* The partition of the GPT with that name, or NULL. */
static efi_block_io *
find_partition(const char16 *want)
{
	static const efi_guid part_guid = EFI_PARTITION_INFO_GUID;
	static const efi_guid blk_guid = EFI_BLOCK_IO_GUID;
	efi_handle *handles;
	uint64_t count;

	if (EFI_ERROR(BS->locate_handle_buffer(ByProtocol, &part_guid, NULL, &count, &handles))) {
		return NULL;
	}
	for (uint64_t i = 0; i < count; i++) {
		efi_partition_info *info;
		efi_block_io *bio;
		int match = 1;

		if (EFI_ERROR(BS->handle_protocol(handles[i], &part_guid, (void **)&info)) || info->type != 2) {
			continue;
		}
		for (unsigned k = 0; k < 36; k++) {
			if (info->name[k] != want[k]) {
				match = 0;
				break;
			}
			if (want[k] == 0) {
				break;
			}
		}
		if (match && !EFI_ERROR(BS->handle_protocol(handles[i], &blk_guid, (void **)&bio))) {
			return bio;
		}
	}
	return NULL;
}

/* Read the table, if this phone has one. Safe to call often: it looks once. */
static int
store_open(void)
{
	static const char16 cust_name[] = u"cust";
	efi_status rs;

	if (STORE.looked) {
		return STORE.present;
	}
	STORE.looked = 1;
	STORE.bio = find_partition(cust_name);
	if (STORE.bio == NULL) {
		STORE.note = "no cust partition";
		return 0;
	}
	STORE.block_size = STORE.bio->media->block_size;
	if (STORE.block_size == 0 || STORE.block_size > sizeof(store_read_buf)) {
		STORE.note = "odd block size";
		return 0;
	}
	rs = STORE.bio->read_blocks(STORE.bio, STORE.bio->media->media_id, 0, STORE.block_size, store_read_buf);
	if (EFI_ERROR(rs)) {
		STORE.note = "cust cannot be read";
		return 0;
	}
	memcpy(&STORE.header, store_read_buf,
	    sizeof(STORE.header) < STORE.block_size ? sizeof(STORE.header) : (size_t)STORE.block_size);
	if (memcmp(STORE.header.magic, STORE_MAGIC, 8) != 0 || STORE.header.version != STORE_VERSION ||
	    STORE.header.count == 0 || STORE.header.count > STORE_ENTRIES) {
		STORE.note = "nothing stored in cust";
		return 0;
	}
	STORE.present = 1;
	return 1;
}

static const struct store_entry *
store_find(const char *name)
{
	if (!store_open()) {
		return NULL;
	}
	for (uint32_t i = 0; i < STORE.header.count && i < STORE_ENTRIES; i++) {
		const struct store_entry *e = &STORE.header.entries[i];
		int match = 1;

		for (int k = 0; k < STORE_NAME; k++) {
			if (e->name[k] != name[k]) {
				match = 0;
				break;
			}
			if (name[k] == 0) {
				break;
			}
		}
		if (match && e->size != 0) {
			return e;
		}
	}
	return NULL;
}

/* Read `len` bytes of the stored blob, from `offset` in it, into `dest`. 1 on success. */
static int
store_read(const struct store_entry *e, uint64_t offset, uint64_t len, void *dest)
{
	uint64_t bs = STORE.block_size;
	uint64_t start, room;

	if (offset >= e->size) {
		return 0;
	}
	if (offset + len > e->size) {
		len = e->size - offset;
	}
	start = (e->offset + offset) / bs;
	room = ((e->offset + offset) % bs) + len;
	room = (room + bs - 1) / bs * bs;
	if (((e->offset + offset) % bs) != 0 || room > sizeof(store_read_buf)) {
		return 0;       /* every blob in the table is block aligned by the tool that wrote it */
	}
	return !EFI_ERROR(STORE.bio->read_blocks(STORE.bio, STORE.bio->media->media_id, start, room, store_read_buf)) ?
	       (memcpy(dest, store_read_buf, (size_t)len), 1) : 0;
}

/*
 * Copy a stored blob into the partition it belongs to -- the stock boot image into `boot`, which is
 * what makes the phone able to start Android again. Every chunk is read back and compared, and the
 * first difference stops it. Prints what it did; 1 when the whole blob is there.
 */
static int
store_restore(const char *entry_name, const char16 *part_name)
{
	const struct store_entry *e = store_find(entry_name);
	efi_block_io *dst;
	uint64_t bs, done = 0;

	if (e == NULL) {
		print("store: %s is not in cust\n", entry_name);
		return 0;
	}
	dst = find_partition(part_name);
	if (dst == NULL) {
		print("store: no %s partition\n", entry_name);
		return 0;
	}
	bs = dst->media->block_size;
	if (bs == 0 || (bs & (bs - 1)) != 0) {
		print("store: odd block size %x\n", bs);
		return 0;
	}
	/* last_block is the last one, not the count: a 128 MB blob fits a 128 MB partition exactly */
	if (e->size > ((uint64_t)dst->media->last_block + 1) * bs) {
		print("store: %s is bigger than the partition (%x > %x)\n", entry_name, e->size,
		    ((uint64_t)dst->media->last_block + 1) * bs);
		return 0;
	}
	while (done < e->size) {
		uint64_t len = e->size - done > STORE_CHUNK ? STORE_CHUNK : e->size - done;
		uint64_t lba = done / bs;

		if (!store_read(e, done, len, store_read_buf)) {
			print("store: cannot read %s at %x\n", entry_name, done);
			return 0;
		}
		clean_dcache((uint64_t)(uintptr_t)store_read_buf, (uint64_t)(uintptr_t)store_read_buf + len);
		if (EFI_ERROR(dst->write_blocks(dst, dst->media->media_id, lba, len, store_read_buf))) {
			print("store: write failed at %x\n", done);
			return 0;
		}
		done += len;
	}
	dst->flush_blocks(dst);
	/* and read it back: a boot image that was not written is a phone that will not start */
	done = 0;
	while (done < e->size) {
		uint64_t len = e->size - done > STORE_CHUNK ? STORE_CHUNK : e->size - done;
		uint64_t lba = done / bs;

		if (!store_read(e, done, len, store_read_buf) ||
		    EFI_ERROR(dst->read_blocks(dst, dst->media->media_id, lba, len, store_check_buf)) ||
		    memcmp(store_read_buf, store_check_buf, (size_t)len) != 0) {
			print("store: %s differs at %x after writing\n", entry_name, done);
			return 0;
		}
		done += len;
	}
	print("store: %s (%x bytes) written to its partition and read back the same\n", entry_name, e->size);
	return 1;
}

#endif /* XNULOADER_STORE_H */
