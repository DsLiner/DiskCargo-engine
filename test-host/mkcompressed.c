/*
 * Makes a folder with NTFS compression, as "Compress contents" does in the
 * properties of a folder in Windows: files written to it get compressed. In it
 * a file of more than 4 GB, "large.bin", which is nearly all a hole: only the
 * last LARGE_TAIL bytes are there. For a volume image without a partition table.
 *   usage: mkcompressed IMAGE FOLDER              (a new name in the top folder)
 *
 * Uses the desktop build of libntfs-3g (see make_image.sh), which reads
 * ordinary files; the engine's own copy leaves that part out.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "types.h"
#include "layout.h"
#include "volume.h"
#include "attrib.h"
#include "inode.h"
#include "dir.h"
#include "unistr.h"
#include "security.h"

/* the same in test_main.c */
#define LARGE_SIZE	((4LL << 30) + LARGE_TAIL)
#define LARGE_TAIL	200000

static ntfs_inode *create(ntfs_inode *dir, const char *path, mode_t type)
{
	ntfschar *name = NULL;
	int n = ntfs_mbstoucs(path, &name);
	ntfs_inode *ni = dir && n > 0 ?
		ntfs_create(dir, const_cpu_to_le32(0), name, n, type) : NULL;

	free(name);
	if (!ni)
		perror(path);
	return ni;
}

int main(int argc, char **argv)
{
	ntfs_volume *vol;
	ntfs_inode *top, *dir, *ni;
	ntfs_attr *na;
	u8 *buf = malloc(LARGE_TAIL);
	u32 x = 1, flags;
	s64 done = 0, w;
	int i;

	if (argc != 3)
		return 2;
	vol = ntfs_mount(argv[1], 0);
	if (!vol) {
		perror(argv[1]);
		return 1;
	}
	NVolSetCompression(vol);
	top = ntfs_inode_open(vol, FILE_root);
	dir = create(top, argv[2], S_IFDIR);
	if (!dir)
		return 1;
	flags = le32_to_cpu(dir->flags | FILE_ATTR_COMPRESSED);
	if (ntfs_set_ntfs_attrib(dir, (char *)&flags, sizeof(flags), 0)) {
		perror("compression");
		return 1;
	}
	/* parent folders first: closing a file updates its entry there */
	if (ntfs_inode_close(top)) {
		perror("closing the top folder");
		return 1;
	}
	ni = create(dir, "large.bin", S_IFREG);
	if (!ni)
		return 1;
	if (ntfs_inode_close(dir)) {
		perror("closing the folder");
		return 1;
	}
	na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
	if (!na || !(na->data_flags & ATTR_COMPRESSION_MASK)) {
		fprintf(stderr, "large.bin is not compressed\n");
		return 1;
	}
	for (i = 0; i < LARGE_TAIL; i++) {
		x ^= x << 13; x ^= x >> 17; x ^= x << 5;
		buf[i] = x;
	}
	while (done < LARGE_TAIL) {
		w = ntfs_attr_pwrite(na, LARGE_SIZE - LARGE_TAIL + done,
				LARGE_TAIL - done, buf + done);
		if (w <= 0) {
			perror("large.bin");
			return 1;
		}
		done += w;
	}
	if (ntfs_attr_pclose(na)) {
		perror("closing large.bin");
		return 1;
	}
	ntfs_attr_close(na);
	free(buf);
	if (ntfs_inode_close(ni) || ntfs_umount(vol, FALSE)) {
		perror("closing");
		return 1;
	}
	return 0;
}
