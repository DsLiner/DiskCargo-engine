/*
 * Block layer tests: random byte-granular I/O against a shadow copy (both
 * 512 and 4096 byte sectors, with fault injection), a block that cannot be
 * read, and >2 TiB addressing that needs READ CAPACITY(16) / READ(16) /
 * WRITE(16).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "usb_bot.h"
#include "blockdev.h"
#include "mock_usb.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %d: ", __LINE__); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static uint32_t rs = 1;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }

static void fuzz(uint32_t bs, int faults, unsigned max_bulk)
{
	const char *img = "out/fuzz.img";
	const size_t size = 8 << 20;
	uint8_t *shadow = calloc(1, size), *buf = malloc(1 << 20), *disk = malloc(size);
	const usb_ops *ops;
	void *m;
	bot_dev bot;
	blkdev bd;
	uint64_t nb;
	uint32_t got_bs;
	int i, fd;

	fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (ftruncate(fd, size)) perror("ftruncate");
	close(fd);
	m = mock_usb_open(img, bs, faults, &ops);
	bot_init(&bot, ops, m, 0x81, 0x02, 0);
	bot.max_bulk = max_bulk;
	CHECK(scsi_wait_ready(&bot, 0, 5000) == 0, "ready");
	CHECK(scsi_read_capacity(&bot, 0, &nb, &got_bs) == 0 && got_bs == bs, "cap");
	CHECK(bd_init(&bd, &bot, 0, bs, nb, 8) == 0, "init");
	for (i = 0; i < 3000; i++) {
		uint64_t off = rnd() % size;
		uint64_t len = (rnd() % 4 == 0) ? rnd() % (1 << 20) : rnd() % 9000;
		int64_t r;
		uint64_t k;

		if (off + len > size)
			len = size - off;
		if (rnd() & 1) {
			for (k = 0; k < len; k++)
				buf[k] = rnd();
			r = bd_pwrite(&bd, off, len, buf);
			CHECK(r == (int64_t)len, "pwrite %llu+%llu -> %lld", (unsigned long long)off,
				(unsigned long long)len, (long long)r);
			memcpy(shadow + off, buf, len);
		} else {
			r = bd_pread(&bd, off, len, buf);
			CHECK(r == (int64_t)len, "pread %lld", (long long)r);
			CHECK(!memcmp(buf, shadow + off, len), "pread content at %llu+%llu",
				(unsigned long long)off, (unsigned long long)len);
		}
	}
	CHECK(bd_pwrite(&bd, size - 10, 20, buf) == -ENOSPC, "write past end");
	CHECK(bd_pread(&bd, size - 10, 20, buf) == 10, "short read at end");
	CHECK(bd_sync(&bd) == 0, "sync");
	fd = open(img, O_RDONLY);
	CHECK(pread(fd, disk, size, 0) == (ssize_t)size, "read image");
	close(fd);
	CHECK(!memcmp(disk, shadow, size), "image == shadow (bs %u faults %#x)", bs, faults);
	{
		uint64_t c, r16, re, inj;
		mock_usb_counters(m, &c, &r16, &re, &inj);
		fprintf(stderr, "fuzz bs=%u faults=%#x bulk=%u: cmds=%llu resets=%llu injected=%llu hits=%llu misses=%llu\n",
			bs, faults, max_bulk, (unsigned long long)c, (unsigned long long)re,
			(unsigned long long)inj, (unsigned long long)bd.cache_hits,
			(unsigned long long)bd.cache_misses);
	}
	bd_free(&bd);
	mock_usb_close(m);
	unlink(img);
	free(shadow); free(buf); free(disk);
}

/* A write that ends in the middle of a block needs the rest of that block. If
 * it cannot be read, the write must fail before anything has changed. */
static void bad_last_block(uint32_t bs)
{
	const char *img = "out/bad.img";
	const size_t size = 1 << 20, len = 200000;
	const uint64_t off = 3 * bs + 100;
	uint8_t *want = malloc(size), *disk = malloc(size), *buf = malloc(size);
	const usb_ops *ops;
	void *m;
	bot_dev bot;
	blkdev bd;
	int64_t r;
	size_t k;
	int fd;

	for (k = 0; k < size; k++) {
		want[k] = rnd();
		buf[k] = rnd();
	}
	fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0644);
	CHECK(pwrite(fd, want, size, 0) == (ssize_t)size, "prepare image");
	m = mock_usb_open(img, bs, 0, &ops);
	bot_init(&bot, ops, m, 0x81, 0x02, 0);
	CHECK(bd_init(&bd, &bot, 0, bs, size / bs, 8) == 0, "init");

	mock_usb_bad_block(m, (off + len) / bs);
	r = bd_pwrite(&bd, off, len, buf);
	CHECK(r == -EIO, "last block cannot be read (bs %u): %lld", bs, (long long)r);
	CHECK(pread(fd, disk, size, 0) == (ssize_t)size && !memcmp(disk, want, size),
		"a write that failed left the disk as it was (bs %u)", bs);
	/* one that covers the whole block does not need to read it */
	r = bd_pwrite(&bd, (off + len) / bs * bs, bs, buf);
	CHECK(r == bs, "whole block (bs %u): %lld", bs, (long long)r);
	memcpy(want + (off + len) / bs * bs, buf, bs);

	mock_usb_bad_block(m, UINT64_MAX);
	r = bd_pwrite(&bd, off, len, buf);
	CHECK(r == (int64_t)len, "the same write when it can be read (bs %u): %lld", bs, (long long)r);
	memcpy(want + off, buf, len);
	CHECK(pread(fd, disk, size, 0) == (ssize_t)size && !memcmp(disk, want, size),
		"image == what was written (bs %u)", bs);
	close(fd);
	bd_free(&bd);
	mock_usb_close(m);
	unlink(img);
	free(want); free(disk); free(buf);
}

static void big_lba(void)
{
	const char *img = "out/big.img";
	const uint64_t size = 2500ull << 30;	/* 2.5 TiB sparse: > 2^32 sectors */
	const usb_ops *ops;
	void *m;
	bot_dev bot;
	blkdev bd;
	uint64_t nb, c, r16, re, inj;
	uint32_t bs;
	uint8_t *w = malloc(300000), *r = malloc(300000);
	uint64_t offs[3] = { ((1ull << 32) - 10) * 512 - 7, ((1ull << 32) + 1000) * 512 + 123, size - 300000 };
	int fd, i, k;

	fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (ftruncate(fd, size)) perror("ftruncate");
	close(fd);
	m = mock_usb_open(img, 512, 0, &ops);
	bot_init(&bot, ops, m, 0x81, 0x02, 0);
	CHECK(scsi_read_capacity(&bot, 0, &nb, &bs) == 0, "cap16");
	CHECK(nb == size / 512 && bs == 512, "capacity %llu", (unsigned long long)nb);
	CHECK(bd_init(&bd, &bot, 0, bs, nb, 8) == 0, "init");
	for (i = 0; i < 3; i++) {
		for (k = 0; k < 300000; k++)
			w[k] = rnd();
		CHECK(bd_pwrite(&bd, offs[i], 300000, w) == 300000, "big pwrite %d", i);
		bd_invalidate(&bd);
		CHECK(bd_pread(&bd, offs[i], 300000, r) == 300000, "big pread %d", i);
		CHECK(!memcmp(w, r, 300000), "big content %d", i);
		fd = open(img, O_RDONLY);
		CHECK(pread(fd, r, 300000, offs[i]) == 300000 && !memcmp(w, r, 300000), "image content %d", i);
		close(fd);
	}
	mock_usb_counters(m, &c, &r16, &re, &inj);
	CHECK(r16 > 0, "READ/WRITE(16) used");
	fprintf(stderr, "big: capacity=%llu sectors, rw16 commands=%llu of %llu\n",
		(unsigned long long)nb, (unsigned long long)r16, (unsigned long long)c);
	bd_free(&bd);
	mock_usb_close(m);
	unlink(img);
	free(w); free(r);
}

int main(void)
{
	mkdir("out", 0755);	/* a fresh checkout has none yet */
	fuzz(512, 0, 65536);
	fuzz(4096, 0, 65536);
	fuzz(512, 0x1DF, 16384);
	fuzz(4096, 0x1DF, 4096);
	bad_last_block(512);
	bad_last_block(4096);
	big_lba();
	fprintf(stderr, failures ? "RESULT: %d FAILURES\n" : "RESULT: OK\n", failures);
	return failures != 0;
}
