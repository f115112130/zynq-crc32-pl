/*
 * pl_crc32.h -- drop-in helpers for the PS side (crc32_guard_fsm)
 *
 *   uint32_t crc;
 *   if (pl_crc32_file("/mnt/usb/report.pdf", &crc) == 0) ...   // PL (hardware)
 *   crc = sw_crc32(buf, len);                                   // PS (table, reference)
 *
 * Both use IEEE 802.3 CRC-32 (poly 0xEDB88320 reflected, init/xorout
 * 0xFFFFFFFF), so "123456789" -> 0xCBF43926 for either one.
 */
#ifndef PL_CRC32_H
#define PL_CRC32_H

#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "crc32_pl_ioctl.h"

#define PL_CRC32_DEV "/dev/crc32pl"

/* ---------------- software reference (256-entry table) ---------------- */
static uint32_t sw_crc32_table[256];

static inline void sw_crc32_init(void)
{
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;
		for (int k = 0; k < 8; k++)
			c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : (c >> 1);
		sw_crc32_table[i] = c;
	}
}

/* incremental form: crc = sw_crc32_update(0xFFFFFFFF, ...); result = crc ^ 0xFFFFFFFF */
static inline uint32_t sw_crc32_update(uint32_t crc, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	if (!sw_crc32_table[1])
		sw_crc32_init();
	while (len--)
		crc = sw_crc32_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
	return crc;
}

static inline uint32_t sw_crc32(const void *buf, size_t len)
{
	return sw_crc32_update(0xFFFFFFFFu, buf, len) ^ 0xFFFFFFFFu;
}

/* ---------------- hardware (PL) ---------------- */
/* CRC of a memory buffer; returns 0 on success, -1 on error */
static inline int pl_crc32_buf(const void *buf, size_t len, uint32_t *crc)
{
	struct crc32pl_result r;
	const uint8_t *p = (const uint8_t *)buf;
	int fd = open(PL_CRC32_DEV, O_RDWR);
	if (fd < 0)
		return -1;
	if (ioctl(fd, CRC32PL_IOC_CLEAR) < 0)
		goto fail;
	while (len) {
		ssize_t n = write(fd, p, len);
		if (n <= 0)
			goto fail;
		p += n;
		len -= (size_t)n;
	}
	if (ioctl(fd, CRC32PL_IOC_GET, &r) < 0)
		goto fail;
	*crc = r.crc;
	close(fd);
	return 0;
fail:
	close(fd);
	return -1;
}

/* CRC of a whole file, streamed in 1 MB pieces (works for files > RAM buffer) */
static inline int pl_crc32_file(const char *path, uint32_t *crc)
{
	struct crc32pl_result r;
	size_t bs = 1u << 20;
	char *buf = (char *)malloc(bs);
	int in = open(path, O_RDONLY), fd = -1, ret = -1;
	ssize_t n;

	if (!buf || in < 0)
		goto out;
	fd = open(PL_CRC32_DEV, O_RDWR);
	if (fd < 0 || ioctl(fd, CRC32PL_IOC_CLEAR) < 0)
		goto out;
	while ((n = read(in, buf, bs)) > 0) {
		char *p = buf;
		while (n > 0) {
			ssize_t w = write(fd, p, (size_t)n);
			if (w <= 0)
				goto out;
			p += w;
			n -= w;
		}
	}
	if (n < 0 || ioctl(fd, CRC32PL_IOC_GET, &r) < 0)
		goto out;
	*crc = r.crc;
	ret = 0;
out:
	if (fd >= 0) close(fd);
	if (in >= 0) close(in);
	free(buf);
	return ret;
}

#endif
