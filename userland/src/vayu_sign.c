/*
 * vayu_sign.c: Ad-hoc Mach-O code signer for HackiOS (SHA-256 CodeDirectory +
 * CS_ADHOC + XML CSSLOT_ENTITLEMENTS + CSSLOT_REQUIREMENTS).
 *
 * Ensures third-party .ipa apps, .appex extensions, and embedded frameworks carry
 * a valid XNU code signature so CS_VALID and CS_ADHOC (and thus miniamfi's
 * CS_PLATFORM_BINARY + csops(CS_OPS_ENTITLEMENTS_BLOB)) work for nehelper,
 * nesessionmanager, pkd, and securityd.
 */

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CS_MAGIC_REQUIREMENTS        0xfade0c01u
#define CS_MAGIC_CODEDIRECTORY       0xfade0c02u
#define CS_MAGIC_EMBEDDED_SIGNATURE  0xfade0cc0u
#define CS_MAGIC_EMBEDDED_ENTS       0xfade7171u

#define CS_SLOT_CODEDIRECTORY        0u
#define CS_SLOT_REQUIREMENTS         2u
#define CS_SLOT_ENTITLEMENTS         5u

#define CS_ADHOC_FLAG                0x00000002u
#define CS_EXECSEG_MAIN_BINARY       0x00000001ULL
#define CS_CD_VERSION                0x00020400u
#define CS_CD_HEADER_SIZE            88u
#define CS_PAGE_SHIFT                12u
#define CS_PAGE_SIZE                 (1u << CS_PAGE_SHIFT)
#define CS_HASH_TYPE_SHA256          2u
#define CS_HASH_SIZE_SHA256          32u
#define CS_SPECIAL_SLOTS             5u

static uint32_t
rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
rd_le64(const uint8_t *p)
{
	return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static uint32_t
rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void
wr_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void
wr_le64(uint8_t *p, uint64_t v)
{
	wr_le32(p, (uint32_t)(v & 0xffffffffu));
	wr_le32(p + 4, (uint32_t)(v >> 32));
}

static void
wr_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)((v >> 24) & 0xffu);
	p[1] = (uint8_t)((v >> 16) & 0xffu);
	p[2] = (uint8_t)((v >> 8) & 0xffu);
	p[3] = (uint8_t)(v & 0xffu);
}

static void
wr_be64(uint8_t *p, uint64_t v)
{
	wr_be32(p, (uint32_t)(v >> 32));
	wr_be32(p + 4, (uint32_t)(v & 0xffffffffu));
}

static uint8_t *
read_entire_file(const char *path, size_t *out_len, mode_t *out_mode)
{
	struct stat st;
	int fd;
	uint8_t *buf;
	size_t off = 0;

	if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
		return NULL;
	}
	if (out_mode) {
		*out_mode = st.st_mode & 07777;
	}
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		return NULL;
	}
	buf = malloc((size_t)st.st_size + 1);
	if (!buf) {
		close(fd);
		return NULL;
	}
	while (off < (size_t)st.st_size) {
		ssize_t r = read(fd, buf + off, (size_t)st.st_size - off);
		if (r <= 0) {
			if (r < 0 && errno == EINTR) {
				continue;
			}
			free(buf);
			close(fd);
			return NULL;
		}
		off += (size_t)r;
	}
	close(fd);
	buf[off] = 0;
	*out_len = off;
	return buf;
}

static bool
extract_existing_entitlements(const uint8_t *buf, size_t len, uint32_t cs_off, uint32_t cs_size,
                              uint8_t **out_xml, size_t *out_xml_len)
{
	if (cs_size < 12 || (size_t)cs_off + cs_size > len) {
		return false;
	}
	const uint8_t *sb = buf + cs_off;
	if (rd_be32(sb) != CS_MAGIC_EMBEDDED_SIGNATURE) {
		return false;
	}
	uint32_t sb_len = rd_be32(sb + 4);
	uint32_t cnt = rd_be32(sb + 8);
	if (sb_len > cs_size || cnt > 64 || 12 + cnt * 8u > sb_len) {
		return false;
	}
	for (uint32_t i = 0; i < cnt; i++) {
		uint32_t slot = rd_be32(sb + 12 + i * 8);
		uint32_t off = rd_be32(sb + 12 + i * 8 + 4);
		if (slot != CS_SLOT_ENTITLEMENTS || off + 8 > sb_len) {
			continue;
		}
		uint32_t magic = rd_be32(sb + off);
		uint32_t blen = rd_be32(sb + off + 4);
		if (magic != CS_MAGIC_EMBEDDED_ENTS || blen <= 8 || off + blen > sb_len) {
			continue;
		}
		size_t xlen = blen - 8;
		uint8_t *xml = malloc(xlen);
		if (!xml) {
			return false;
		}
		memcpy(xml, sb + off + 8, xlen);
		*out_xml = xml;
		*out_xml_len = xlen;
		return true;
	}
	return false;
}

static const char *
basename_of(const char *path)
{
	const char *s = strrchr(path, '/');
	return s ? s + 1 : path;
}

static int
sign_macho64(uint8_t *buf, size_t len, const char *out_path, mode_t mode,
             const char *ident, const char *team_id,
             const uint8_t *cli_xml, size_t cli_xml_len)
{
	if (len < sizeof(struct mach_header_64) || rd_le32(buf) != MH_MAGIC_64) {
		fprintf(stderr, "vayu_sign: %s: not a 64-bit Mach-O\n", out_path);
		return -1;
	}

	uint32_t filetype = rd_le32(buf + 12);
	uint32_t ncmds = rd_le32(buf + 16);
	uint32_t sizeofcmds = rd_le32(buf + 20);
	if (sizeof(struct mach_header_64) + sizeofcmds > len) {
		fprintf(stderr, "vayu_sign: %s: truncated load commands\n", out_path);
		return -1;
	}

	uint32_t text_cmd_off = 0, linkedit_cmd_off = 0, cs_cmd_off = 0;
	uint64_t text_fileoff = 0, text_filesize = 0;
	uint64_t linkedit_fileoff = 0, linkedit_filesize = 0;
	uint32_t old_cs_off = 0, old_cs_size = 0;
	uint64_t min_sect_off = UINT64_MAX;

	uint32_t off = sizeof(struct mach_header_64);
	for (uint32_t i = 0; i < ncmds; i++) {
		if (off + 8 > sizeof(struct mach_header_64) + sizeofcmds) {
			fprintf(stderr, "vayu_sign: %s: malformed load command\n", out_path);
			return -1;
		}
		uint32_t cmd = rd_le32(buf + off);
		uint32_t cmdsize = rd_le32(buf + off + 4);
		if (cmdsize < 8 || off + cmdsize > sizeof(struct mach_header_64) + sizeofcmds) {
			fprintf(stderr, "vayu_sign: %s: bad load command size\n", out_path);
			return -1;
		}
		if (cmd == LC_SEGMENT_64 && cmdsize >= sizeof(struct segment_command_64)) {
			char segname[17];
			memcpy(segname, buf + off + 8, 16);
			segname[16] = 0;
			uint64_t fileoff = rd_le64(buf + off + 40);
			uint64_t filesize = rd_le64(buf + off + 48);
			uint32_t nsects = rd_le32(buf + off + 64);
			if (strcmp(segname, "__TEXT") == 0) {
				text_cmd_off = off;
				text_fileoff = fileoff;
				text_filesize = filesize;
			} else if (strcmp(segname, "__LINKEDIT") == 0) {
				linkedit_cmd_off = off;
				linkedit_fileoff = fileoff;
				linkedit_filesize = filesize;
			}
			uint32_t soff = off + sizeof(struct segment_command_64);
			for (uint32_t s = 0; s < nsects && soff + sizeof(struct section_64) <= off + cmdsize; s++) {
				uint64_t ssize = rd_le64(buf + soff + 40);
				uint32_t sect_off = rd_le32(buf + soff + 48);
				if (ssize > 0 && sect_off > 0 && sect_off < min_sect_off) {
					min_sect_off = sect_off;
				}
				soff += sizeof(struct section_64);
			}
		} else if (cmd == LC_CODE_SIGNATURE && cmdsize >= 16) {
			cs_cmd_off = off;
			old_cs_off = rd_le32(buf + off + 8);
			old_cs_size = rd_le32(buf + off + 12);
		}
		off += cmdsize;
	}

	if (linkedit_cmd_off == 0) {
		fprintf(stderr, "vayu_sign: %s: missing __LINKEDIT segment\n", out_path);
		return -1;
	}

	uint8_t *preserved_xml = NULL;
	size_t preserved_xml_len = 0;
	const uint8_t *ent_xml = cli_xml;
	size_t ent_xml_len = cli_xml_len;
	if (!ent_xml && cs_cmd_off != 0) {
		if (extract_existing_entitlements(buf, len, old_cs_off, old_cs_size,
		                                  &preserved_xml, &preserved_xml_len)) {
			ent_xml = preserved_xml;
			ent_xml_len = preserved_xml_len;
		}
	}

	size_t base_len = len;
	if (cs_cmd_off != 0 && old_cs_off >= linkedit_fileoff &&
	    (size_t)old_cs_off + old_cs_size <= len &&
	    (size_t)old_cs_off + old_cs_size + 64 >= len) {
		base_len = old_cs_off;
	}
	size_t cs_off = (base_len + 15u) & ~(size_t)15u;
	if (cs_off < linkedit_fileoff) {
		cs_off = (size_t)linkedit_fileoff;
	}

	bool add_lc = (cs_cmd_off == 0);
	if (add_lc) {
		uint64_t hdr_end = sizeof(struct mach_header_64) + sizeofcmds;
		if (hdr_end + 16u > min_sect_off || hdr_end + 16u > base_len) {
			fprintf(stderr, "vayu_sign: %s: no header padding for LC_CODE_SIGNATURE\n", out_path);
			free(preserved_xml);
			return -1;
		}
	}

	size_t ident_len = strlen(ident) + 1;
	size_t team_len = (team_id && team_id[0]) ? strlen(team_id) + 1 : 0;
	uint32_t n_code_slots = (uint32_t)((cs_off + CS_PAGE_SIZE - 1u) / CS_PAGE_SIZE);
	uint32_t cd_ident_off = CS_CD_HEADER_SIZE;
	uint32_t cd_team_off = team_len ? (uint32_t)(cd_ident_off + ident_len) : 0;
	uint32_t cd_special_off = (uint32_t)(cd_ident_off + ident_len + team_len);
	uint32_t cd_hash_off = cd_special_off + CS_SPECIAL_SLOTS * CS_HASH_SIZE_SHA256;
	uint32_t cd_len = cd_hash_off + n_code_slots * CS_HASH_SIZE_SHA256;

	uint32_t req_len = 12u;
	uint32_t ent_blob_len = ent_xml ? (uint32_t)(8u + ent_xml_len) : 0u;
	uint32_t sb_count = ent_xml ? 3u : 2u;
	uint32_t sb_hdr_len = 12u + sb_count * 8u;
	uint32_t cd_off_in_sb = sb_hdr_len;
	uint32_t req_off_in_sb = cd_off_in_sb + cd_len;
	uint32_t ent_off_in_sb = req_off_in_sb + req_len;
	uint32_t sb_len = sb_hdr_len + cd_len + req_len + ent_blob_len;
	uint32_t cs_alloc_size = (sb_len + 15u) & ~(uint32_t)15u;

	size_t total_len = cs_off + cs_alloc_size;
	uint8_t *out = calloc(1, total_len);
	if (!out) {
		free(preserved_xml);
		return -1;
	}
	memcpy(out, buf, base_len < len ? base_len : len);

	/* Update Mach-O load commands before hashing __TEXT / page 0! */
	uint32_t new_cs_cmd_off = add_lc ? (sizeof(struct mach_header_64) + sizeofcmds) : cs_cmd_off;
	if (add_lc) {
		wr_le32(out + 16, ncmds + 1);
		wr_le32(out + 20, sizeofcmds + 16u);
	}
	wr_le32(out + new_cs_cmd_off, LC_CODE_SIGNATURE);
	wr_le32(out + new_cs_cmd_off + 4, 16u);
	wr_le32(out + new_cs_cmd_off + 8, (uint32_t)cs_off);
	wr_le32(out + new_cs_cmd_off + 12, cs_alloc_size);

	uint64_t new_le_filesize = total_len - linkedit_fileoff;
	uint64_t page_mask = 0x3fffULL;
	uint64_t new_le_vmsize = (new_le_filesize + page_mask) & ~page_mask;
	if (new_le_vmsize == 0) {
		new_le_vmsize = 0x4000ULL;
	}
	uint64_t cur_le_vmsize = rd_le64(out + linkedit_cmd_off + 32);
	if (new_le_vmsize < cur_le_vmsize) {
		new_le_vmsize = cur_le_vmsize;
	}
	wr_le64(out + linkedit_cmd_off + 32, new_le_vmsize);
	wr_le64(out + linkedit_cmd_off + 48, new_le_filesize);
	(void)linkedit_filesize;

	/* Build Requirements blob & Entitlements blob so we can hash their special slots. */
	uint8_t *sb = out + cs_off;
	wr_be32(sb, CS_MAGIC_EMBEDDED_SIGNATURE);
	wr_be32(sb + 4, sb_len);
	wr_be32(sb + 8, sb_count);

	wr_be32(sb + 12, CS_SLOT_CODEDIRECTORY);
	wr_be32(sb + 16, cd_off_in_sb);
	wr_be32(sb + 20, CS_SLOT_REQUIREMENTS);
	wr_be32(sb + 24, req_off_in_sb);
	if (ent_xml) {
		wr_be32(sb + 28, CS_SLOT_ENTITLEMENTS);
		wr_be32(sb + 32, ent_off_in_sb);
	}

	uint8_t *req_blob = sb + req_off_in_sb;
	wr_be32(req_blob, CS_MAGIC_REQUIREMENTS);
	wr_be32(req_blob + 4, req_len);
	wr_be32(req_blob + 8, 0u);

	uint8_t *ent_blob = NULL;
	if (ent_xml) {
		ent_blob = sb + ent_off_in_sb;
		wr_be32(ent_blob, CS_MAGIC_EMBEDDED_ENTS);
		wr_be32(ent_blob + 4, ent_blob_len);
		memcpy(ent_blob + 8, ent_xml, ent_xml_len);
	}

	/* Build CodeDirectory (v0x20400, SHA-256, CS_ADHOC). */
	uint8_t *cd = sb + cd_off_in_sb;
	wr_be32(cd + 0, CS_MAGIC_CODEDIRECTORY);
	wr_be32(cd + 4, cd_len);
	wr_be32(cd + 8, CS_CD_VERSION);
	wr_be32(cd + 12, CS_ADHOC_FLAG);
	wr_be32(cd + 16, cd_hash_off);
	wr_be32(cd + 20, cd_ident_off);
	wr_be32(cd + 24, CS_SPECIAL_SLOTS);
	wr_be32(cd + 28, n_code_slots);
	wr_be32(cd + 32, (uint32_t)cs_off);
	cd[36] = CS_HASH_SIZE_SHA256;
	cd[37] = CS_HASH_TYPE_SHA256;
	cd[38] = 0;
	cd[39] = CS_PAGE_SHIFT;
	wr_be32(cd + 40, 0u);
	wr_be32(cd + 44, 0u);
	wr_be32(cd + 48, cd_team_off);
	wr_be32(cd + 52, 0u);
	wr_be64(cd + 56, 0ULL);
	wr_be64(cd + 64, text_cmd_off ? text_fileoff : 0ULL);
	wr_be64(cd + 72, text_cmd_off ? text_filesize : 0ULL);
	wr_be64(cd + 80, (filetype == MH_EXECUTE) ? CS_EXECSEG_MAIN_BINARY : 0ULL);

	memcpy(cd + cd_ident_off, ident, ident_len);
	if (cd_team_off) {
		memcpy(cd + cd_team_off, team_id, team_len);
	}

	/* Special slots: slot -k is at hashOffset - k * hashSize. */
	CC_SHA256(req_blob, req_len, cd + cd_hash_off - 2 * CS_HASH_SIZE_SHA256);
	if (ent_blob) {
		CC_SHA256(ent_blob, ent_blob_len, cd + cd_hash_off - 5 * CS_HASH_SIZE_SHA256);
	}

	/* Code slots: SHA-256 of each 4096-byte page up to cs_off. */
	for (uint32_t i = 0; i < n_code_slots; i++) {
		size_t page_off = (size_t)i * CS_PAGE_SIZE;
		size_t chunk = cs_off - page_off;
		if (chunk > CS_PAGE_SIZE) {
			chunk = CS_PAGE_SIZE;
		}
		CC_SHA256(out + page_off, (CC_LONG)chunk, cd + cd_hash_off + i * CS_HASH_SIZE_SHA256);
	}

	char tmp_path[PATH_MAX];
	snprintf(tmp_path, sizeof(tmp_path), "%s.vayusign.%d", out_path, (int)getpid());
	int wfd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, mode ? mode : 0755);
	if (wfd < 0) {
		fprintf(stderr, "vayu_sign: open(%s): %s\n", tmp_path, strerror(errno));
		free(out);
		free(preserved_xml);
		return -1;
	}
	size_t written = 0;
	while (written < total_len) {
		ssize_t w = write(wfd, out + written, total_len - written);
		if (w <= 0) {
			if (w < 0 && errno == EINTR) {
				continue;
			}
			fprintf(stderr, "vayu_sign: write(%s): %s\n", tmp_path, strerror(errno));
			close(wfd);
			unlink(tmp_path);
			free(out);
			free(preserved_xml);
			return -1;
		}
		written += (size_t)w;
	}
	close(wfd);
	if (chmod(tmp_path, mode ? mode : 0755) != 0 || rename(tmp_path, out_path) != 0) {
		fprintf(stderr, "vayu_sign: rename(%s -> %s): %s\n", tmp_path, out_path, strerror(errno));
		unlink(tmp_path);
		free(out);
		free(preserved_xml);
		return -1;
	}
	free(out);
	free(preserved_xml);
	return 0;
}

static int
sign_file(const char *path, const char *ident, const char *team_id,
          const uint8_t *xml, size_t xml_len)
{
	size_t len = 0;
	mode_t mode = 0755;
	uint8_t *buf = read_entire_file(path, &len, &mode);
	if (!buf) {
		fprintf(stderr, "vayu_sign: cannot read %s\n", path);
		return -1;
	}
	if (len < 32) {
		free(buf);
		fprintf(stderr, "vayu_sign: %s too small\n", path);
		return -1;
	}

	const char *use_ident = (ident && ident[0]) ? ident : basename_of(path);
	uint32_t magic = rd_le32(buf);
	uint32_t bemagic = rd_be32(buf);
	int rc = -1;
	if (magic == MH_MAGIC_64) {
		rc = sign_macho64(buf, len, path, mode, use_ident, team_id, xml, xml_len);
	} else if (bemagic == FAT_MAGIC) {
		uint32_t nfat = rd_be32(buf + 4);
		uint32_t best_off = 0, best_size = 0;
		for (uint32_t i = 0; i < nfat && 8 + (i + 1) * 20 <= len; i++) {
			const uint8_t *fa = buf + 8 + i * 20;
			uint32_t cputype = rd_be32(fa);
			uint32_t cpusub = rd_be32(fa + 4);
			uint32_t foff = rd_be32(fa + 8);
			uint32_t fsize = rd_be32(fa + 12);
			if (cputype == CPU_TYPE_ARM64 && (size_t)foff + fsize <= len) {
				if (best_off == 0 || (cpusub & 0xffu) != 2u) {
					best_off = foff;
					best_size = fsize;
					if ((cpusub & 0xffu) != 2u) {
						break;
					}
				}
			}
		}
		if (best_off == 0 || best_size < 32) {
			fprintf(stderr, "vayu_sign: %s: no arm64 slice in fat binary\n", path);
		} else {
			rc = sign_macho64(buf + best_off, best_size, path, mode, use_ident, team_id, xml, xml_len);
		}
	} else {
		fprintf(stderr, "vayu_sign: %s: unsupported magic 0x%08x\n", path, magic);
	}
	free(buf);
	return rc;
}

int
main(int argc, char **argv)
{
	const char *ent_path = NULL;
	const char *ident = NULL;
	const char *team_id = NULL;
	int i = 1;

	for (; i < argc; i++) {
		if (strcmp(argv[i], "-S") == 0 && i + 1 < argc) {
			ent_path = argv[++i];
		} else if (strncmp(argv[i], "-S", 2) == 0 && argv[i][2]) {
			ent_path = argv[i] + 2;
		} else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) {
			ident = argv[++i];
		} else if (strncmp(argv[i], "-i", 2) == 0 && argv[i][2]) {
			ident = argv[i] + 2;
		} else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
			team_id = argv[++i];
		} else if (strncmp(argv[i], "-t", 2) == 0 && argv[i][2]) {
			team_id = argv[i] + 2;
		} else if (argv[i][0] == '-') {
			fprintf(stderr, "usage: vayu_sign [-S ent.plist] [-i ident] [-t teamid] <macho>...\n");
			return 2;
		} else {
			break;
		}
	}

	if (i >= argc) {
		fprintf(stderr, "usage: vayu_sign [-S ent.plist] [-i ident] [-t teamid] <macho>...\n");
		return 2;
	}

	uint8_t *xml = NULL;
	size_t xml_len = 0;
	if (ent_path) {
		xml = read_entire_file(ent_path, &xml_len, NULL);
		if (!xml) {
			fprintf(stderr, "vayu_sign: cannot read entitlements %s\n", ent_path);
			return 1;
		}
	}

	int fails = 0;
	for (; i < argc; i++) {
		if (sign_file(argv[i], ident, team_id, xml, xml_len) != 0) {
			fails++;
		}
	}
	free(xml);
	return fails ? 1 : 0;
}
