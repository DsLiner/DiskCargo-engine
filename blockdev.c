/*
 * Byte-addressable block device with a write-through read cache.
 *
 * Reads smaller than a cache line go through 64 KiB aligned lines, which
 * gives read-ahead for MFT records, index blocks and bitmaps. Large aligned
 * reads and all writes go straight to the device; writes also update any
 * cached copy, so the cache never holds data the disk does not.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "blockdev.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct bd_line {
	uint64_t idx;		/* line number (offset / BD_LINE_SIZE) */
	uint64_t lru;
	uint32_t valid_bytes;
	int valid;
	uint8_t *data;
};

int bd_init(blkdev *bd, bot_dev *bot, uint8_t lun, uint32_t bs,
		uint64_t nblocks, int nlines)
{
	int i;

	memset(bd, 0, sizeof(*bd));
	if (!bs || (BD_LINE_SIZE % bs) || (BD_MAX_CMD % bs))
		return -EINVAL;
	bd->bot = bot;
	bd->lun = lun;
	bd->bs = bs;
	bd->nblocks = nblocks;
	bd->size = nblocks * bs;
	bd->bounce = malloc(2 * (size_t)bs);
	if (!bd->bounce)
		return -ENOMEM;
	if (nlines < 4)
		nlines = 4;
	bd->lines = calloc(nlines, sizeof(*bd->lines));
	if (!bd->lines) {
		free(bd->bounce);
		bd->bounce = NULL;
		return -ENOMEM;
	}
	for (i = 0; i < nlines; i++) {
		bd->lines[i].data = malloc(BD_LINE_SIZE);
		if (!bd->lines[i].data)
			break;
	}
	bd->nlines = i;
	if (bd->nlines < 2) {
		bd_free(bd);
		return -ENOMEM;
	}
	return 0;
}

void bd_free(blkdev *bd)
{
	int i;

	if (bd->lines) {
		for (i = 0; i < bd->nlines; i++)
			free(bd->lines[i].data);
		free(bd->lines);
	}
	free(bd->bounce);
	bd->lines = NULL;
	bd->bounce = NULL;
	bd->nlines = 0;
}

void bd_invalidate(blkdev *bd)
{
	int i;

	for (i = 0; i < bd->nlines; i++)
		bd->lines[i].valid = 0;
}

static void cache_apply(blkdev *bd, uint64_t off, uint64_t len,
		const uint8_t *src, int invalidate)
{
	int i;

	for (i = 0; i < bd->nlines; i++) {
		struct bd_line *l = &bd->lines[i];
		uint64_t ls, le, os, oe;

		if (!l->valid)
			continue;
		ls = l->idx * BD_LINE_SIZE;
		le = ls + l->valid_bytes;
		os = off > ls ? off : ls;
		oe = (off + len) < le ? (off + len) : le;
		if (os >= oe)
			continue;
		if (invalidate)
			l->valid = 0;
		else
			memcpy(l->data + (os - ls), src + (os - off), oe - os);
	}
}

int bd_read_blocks(blkdev *bd, uint64_t lba, uint64_t n, void *buf)
{
	uint32_t max = BD_MAX_CMD / bd->bs;
	uint8_t *p = buf;
	int r;

	if (lba > bd->nblocks || n > bd->nblocks - lba)
		return -EINVAL;
	while (n) {
		uint32_t c = n > max ? max : (uint32_t)n;

		r = scsi_read(bd->bot, bd->lun, lba, c, bd->bs, p);
		if (r)
			return r;
		bd->cmd_reads++;
		bd->bytes_read += (uint64_t)c * bd->bs;
		lba += c;
		n -= c;
		p += (uint64_t)c * bd->bs;
	}
	return 0;
}

int bd_write_blocks(blkdev *bd, uint64_t lba, uint64_t n, const void *buf)
{
	uint32_t max = BD_MAX_CMD / bd->bs;
	const uint8_t *p = buf;
	int r;

	if (bd->write_protect)
		return -EROFS;
	if (lba > bd->nblocks || n > bd->nblocks - lba)
		return -EINVAL;
	while (n) {
		uint32_t c = n > max ? max : (uint32_t)n;
		uint64_t bytes = (uint64_t)c * bd->bs;

		r = scsi_write(bd->bot, bd->lun, lba, c, bd->bs, p);
		if (r) {
			/* the device content of this range is now unknown */
			cache_apply(bd, lba * bd->bs, n * bd->bs, NULL, 1);
			if (r == -EROFS)
				bd->write_protect = 1;
			return r;
		}
		cache_apply(bd, lba * bd->bs, bytes, p, 0);
		bd->cmd_writes++;
		bd->bytes_written += bytes;
		lba += c;
		n -= c;
		p += bytes;
	}
	return 0;
}

static int fetch_line(blkdev *bd, uint64_t idx, struct bd_line **out)
{
	struct bd_line *l, *victim = NULL;
	uint64_t start, n;
	int i, r;

	for (i = 0; i < bd->nlines; i++) {
		l = &bd->lines[i];
		if (l->valid && l->idx == idx) {
			l->lru = ++bd->tick;
			bd->cache_hits++;
			*out = l;
			return 0;
		}
		if (!victim || (!l->valid && victim->valid) ||
				(l->valid == victim->valid && l->lru < victim->lru))
			victim = l;
	}
	bd->cache_misses++;
	start = idx * BD_LINE_SIZE;
	if (start >= bd->size)
		return -EINVAL;
	n = BD_LINE_SIZE;
	if (n > bd->size - start)
		n = bd->size - start;
	victim->valid = 0;
	r = bd_read_blocks(bd, start / bd->bs, n / bd->bs, victim->data);
	if (r)
		return r;
	if (n < BD_LINE_SIZE)
		memset(victim->data + n, 0, BD_LINE_SIZE - n);
	victim->idx = idx;
	victim->valid_bytes = (uint32_t)n;
	victim->valid = 1;
	victim->lru = ++bd->tick;
	*out = victim;
	return 0;
}

int64_t bd_pread(blkdev *bd, uint64_t off, uint64_t len, void *buf)
{
	uint8_t *dst = buf;
	uint64_t done = 0;
	int r;

	if (off >= bd->size)
		return 0;
	if (len > bd->size - off)
		len = bd->size - off;
	while (done < len) {
		uint64_t pos = off + done, rem = len - done;
		uint64_t in = pos % BD_LINE_SIZE, n;
		struct bd_line *l;

		if (in == 0 && rem >= BD_LINE_SIZE) {
			/* whole lines: read directly, keep the cache for metadata */
			uint64_t full = rem - rem % BD_LINE_SIZE;

			r = bd_read_blocks(bd, pos / bd->bs, full / bd->bs,
					dst + done);
			if (r)
				return done ? (int64_t)done : r;
			done += full;
			continue;
		}
		r = fetch_line(bd, pos / BD_LINE_SIZE, &l);
		if (r)
			return done ? (int64_t)done : r;
		n = BD_LINE_SIZE - in;
		if (n > rem)
			n = rem;
		memcpy(dst + done, l->data + in, n);
		done += n;
	}
	return (int64_t)done;
}

int64_t bd_pwrite(blkdev *bd, uint64_t off, uint64_t len, const void *buf)
{
	const uint8_t *src = buf;
	uint32_t bs = bd->bs;
	uint8_t *first = bd->bounce, *last = bd->bounce + bs;
	uint64_t in = off % bs, head, tail, full;
	int64_t rr;
	int r;

	if (bd->write_protect)
		return -EROFS;
	if (off > bd->size || len > bd->size - off)
		return -ENOSPC;

	/* what goes into a part of the first and of the last block; all of it
	 * may be in one block, then there is no tail */
	head = in ? bs - in : 0;
	if (head > len)
		head = len;
	tail = (len - head) % bs;
	full = len - head - tail;

	/* These two blocks hold other data as well. Read both before anything
	 * is written: a block that cannot be read must not leave half a write. */
	if (head) {
		rr = bd_pread(bd, off - in, bs, first);
		if (rr != bs)
			return rr < 0 ? rr : -EIO;
		memcpy(first + in, src, head);
	}
	if (tail) {
		rr = bd_pread(bd, off + head + full, bs, last);
		if (rr != bs)
			return rr < 0 ? rr : -EIO;
		memcpy(last, src + head + full, tail);
	}
	if (head) {
		r = bd_write_blocks(bd, off / bs, 1, first);
		if (r)
			return r;
	}
	if (full) {
		r = bd_write_blocks(bd, (off + head) / bs, full / bs,
				src + head);
		if (r)
			return r;
	}
	if (tail) {
		r = bd_write_blocks(bd, (off + head + full) / bs, 1, last);
		if (r)
			return r;
	}
	return (int64_t)len;
}

int bd_sync(blkdev *bd)
{
	return scsi_sync_cache(bd->bot, bd->lun);
}
