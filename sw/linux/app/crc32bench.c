/*
 * crc32bench.c -- PS (software table) vs PL (AXI DMA + CRC32 IP) benchmark
 *
 *   crc32bench -g [dir]            generate test_1KB.bin / test_1MB.bin / test_50MB.bin
 *   crc32bench [opts] file...      measure every file, print a Markdown table
 *     -n iters   repetitions per file (default 10, 50MB files use min(iters,3))
 *     -f mhz     PL clock (FCLK_CLK0) for the hw_cycles -> time conversion (default 50, SAMBA_CRC32_PL)
 *     -q         only print "file SW=0x... PL=0x... MATCH/MISMATCH"
 *   crc32bench -t                  self-test: "123456789" -> 0xCBF43926 on SW and PL
 *
 * Times exclude reading the file from storage (data is loaded into RAM first),
 * so they show the CRC computation itself. CPU usage = process CPU time /
 * wall time during the measurement.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include "pl_crc32.h"

static double now_s(clockid_t c)
{
	struct timespec ts;
	clock_gettime(c, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int gen_file(const char *dir, const char *name, size_t size)
{
	char path[512];
	uint32_t x = 0x12345678u;
	size_t bs = 1u << 20;
	uint8_t *b = malloc(bs);
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	f = fopen(path, "wb");
	if (!f || !b) { perror(path); free(b); return -1; }
	for (size_t done = 0; done < size; ) {
		size_t n = size - done < bs ? size - done : bs;
		for (size_t i = 0; i < n; i++) {
			x ^= x << 13; x ^= x >> 17; x ^= x << 5;     /* xorshift32 */
			b[i] = (uint8_t)x;
		}
		fwrite(b, 1, n, f);
		done += n;
	}
	fclose(f);
	free(b);
	printf("generated %s (%zu bytes)\n", path, size);
	return 0;
}

static uint8_t *load(const char *path, size_t *len)
{
	struct stat st;
	FILE *f = fopen(path, "rb");
	uint8_t *b;

	if (!f || fstat(fileno(f), &st) < 0) { perror(path); if (f) fclose(f); return NULL; }
	*len = (size_t)st.st_size;
	b = malloc(*len ? *len : 1);
	if (!b || fread(b, 1, *len, f) != *len) { fprintf(stderr, "%s: read failed\n", path); fclose(f); free(b); return NULL; }
	fclose(f);
	return b;
}

static void fmt_size(size_t n, char *s, size_t sl)
{
	if (n >= (1u << 20)) snprintf(s, sl, "%.0f MB", n / 1048576.0);
	else if (n >= 1024)  snprintf(s, sl, "%.0f KB", n / 1024.0);
	else                 snprintf(s, sl, "%zu B", n);
}

static int self_test(void)
{
	const char *t = "123456789";
	uint32_t sw = sw_crc32(t, 9), hw = 0;
	int r = pl_crc32_buf(t, 9, &hw);

	printf("SW  crc32(\"123456789\") = 0x%08X %s\n", sw, sw == 0xCBF43926u ? "OK" : "WRONG");
	if (r) { perror("PL " PL_CRC32_DEV); return 1; }
	printf("PL  crc32(\"123456789\") = 0x%08X %s\n", hw, hw == 0xCBF43926u ? "OK" : "WRONG");
	return (sw == 0xCBF43926u && hw == 0xCBF43926u) ? 0 : 1;
}

int main(int argc, char **argv)
{
	int iters = 10, quiet = 0, opt, rc = 0;
	double mhz = 50.0;                 /* FCLK_CLK0 of SAMBA_CRC32_PL */

	while ((opt = getopt(argc, argv, "gn:f:qt")) != -1) {
		switch (opt) {
		case 'g': {
			const char *dir = (optind < argc) ? argv[optind] : "/tmp";
			return gen_file(dir, "test_1KB.bin", 1024) || gen_file(dir, "test_1MB.bin", 1u << 20) ||
			       gen_file(dir, "test_50MB.bin", 50u << 20);
		}
		case 'n': iters = atoi(optarg) > 0 ? atoi(optarg) : 1; break;
		case 'f': mhz = atof(optarg); break;
		case 'q': quiet = 1; break;
		case 't': return self_test();
		default:
			fprintf(stderr, "usage: %s [-g [dir]] [-t] [-n iters] [-f mhz] [-q] file...\n", argv[0]);
			return 1;
		}
	}
	if (optind >= argc) {
		fprintf(stderr, "no input files (try: %s -g /tmp && %s /tmp/test_*.bin)\n", argv[0], argv[0]);
		return 1;
	}

	if (!quiet) {
		printf("| File | Size | SW time | SW MB/s | SW CPU %% | PL time (end-to-end) | PL MB/s | PL CPU %% "
		       "| PL hw-only time | Speed-up | CRC32 | Match |\n");
		printf("|---|---|---|---|---|---|---|---|---|---|---|---|\n");
	}
	for (int a = optind; a < argc; a++) {
		size_t len;
		uint8_t *buf = load(argv[a], &len);
		uint32_t sw = 0, hw = 0;
		struct crc32pl_result r;
		double w0, c0, sw_wall, sw_cpu, hw_wall, hw_cpu;
		int n = (len >= (32u << 20) && iters > 3) ? 3 : iters, fd;
		char sz[32];

		if (!buf) { rc = 1; continue; }

		/* ---- PS software ---- */
		sw_crc32_init();
		w0 = now_s(CLOCK_MONOTONIC); c0 = now_s(CLOCK_PROCESS_CPUTIME_ID);
		for (int i = 0; i < n; i++)
			sw = sw_crc32(buf, len);
		sw_wall = (now_s(CLOCK_MONOTONIC) - w0) / n;
		sw_cpu  = (now_s(CLOCK_PROCESS_CPUTIME_ID) - c0) / n;

		/* ---- PL hardware ---- */
		fd = open(PL_CRC32_DEV, O_RDWR);
		if (fd < 0) { perror(PL_CRC32_DEV); free(buf); return 1; }
		memset(&r, 0, sizeof(r));
		w0 = now_s(CLOCK_MONOTONIC); c0 = now_s(CLOCK_PROCESS_CPUTIME_ID);
		for (int i = 0; i < n; i++) {
			const uint8_t *p = buf;
			size_t left = len;
			ioctl(fd, CRC32PL_IOC_CLEAR);
			while (left) {
				ssize_t w = write(fd, p, left);
				if (w <= 0) { perror("write"); close(fd); free(buf); return 1; }
				p += w; left -= (size_t)w;
			}
			if (ioctl(fd, CRC32PL_IOC_GET, &r) < 0) { perror("CRC32PL_IOC_GET"); close(fd); free(buf); return 1; }
		}
		hw_wall = (now_s(CLOCK_MONOTONIC) - w0) / n;
		hw_cpu  = (now_s(CLOCK_PROCESS_CPUTIME_ID) - c0) / n;
		close(fd);
		hw = r.crc;

		if (hw != sw) rc = 2;
		if (quiet) {
			printf("%s SW=0x%08X PL=0x%08X %s\n", argv[a], sw, hw, hw == sw ? "MATCH" : "MISMATCH");
		} else {
			double hw_only = r.hw_cycles / mhz * 1e-6;
			fmt_size(len, sz, sizeof(sz));
			printf("| %s | %s | %.3f ms | %.1f | %.0f | %.3f ms | %.1f | %.0f | %.3f ms | %.2fx | 0x%08X | %s |\n",
			       argv[a], sz, sw_wall * 1e3, len / sw_wall / 1e6, 100 * sw_cpu / sw_wall,
			       hw_wall * 1e3, len / hw_wall / 1e6, 100 * hw_cpu / hw_wall,
			       hw_only * 1e3, sw_wall / hw_wall, hw, hw == sw ? "✅" : "❌");
		}
		free(buf);
	}
	if (!quiet)
		printf("\n(iterations per file: %d, 50 MB files: min(%d,3); PL clock %.0f MHz; "
		       "SW = PS Cortex-A9 256-entry table)\n", iters, iters, mhz);
	return rc;
}
