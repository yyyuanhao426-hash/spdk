/*
 * p339_disk_probe.c — 裸盘 4KB 单在途读时延探针（用户态 O_DIRECT 只读，绕开 SPDK/nvmf/URMA）
 *
 * 用途：P3-39 长尾分层——判断 p99.99 毫秒级长尾是否来自 SSD / 内核块层本身。
 * 做法：O_RDONLY|O_DIRECT 打开块设备（绝不可写），单线程单在途 pread，
 *       与 urma_perf 读方向一致从 start-lba 顺序读、读满整盘回绕，
 *       每个完成用 CLOCK_MONOTONIC 计时，最后打印 avg/min/p50/p99/p99.9/p99.99/max（µs）
 *       以及 >500us/>1ms/>4ms/>10ms/>50ms 计数与离群点清单（含相对起跑时刻，便于看周期性）。
 *
 * 编译（node3，无额外依赖）：
 *   gcc -O2 -o /tmp/p339_disk_probe /tmp/p339_disk_probe.c
 * 运行（需对 /dev/nvme0n1 有读权限；建议先停 target，单独测盘）：
 *   /tmp/p339_disk_probe --dev /dev/nvme0n1 --size 4096 --start-lba 0 --seconds 10
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a;
	uint64_t y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

static double pct(const uint64_t *sorted, uint64_t n, double p)
{
	uint64_t idx;

	if (n == 0)
		return 0.0;
	idx = (uint64_t)(p * (double)(n - 1));
	if (idx >= n)
		idx = n - 1;
	return (double)sorted[idx] / 1000.0; /* us */
}

struct outlier {
	uint64_t idx;
	double t_s;
	double lat_us;
};

int main(int argc, char **argv)
{
	const char *dev = "/dev/nvme0n1";
	uint64_t size = 4096;
	uint64_t start_lba = 0;
	double seconds = 10.0;
	uint64_t max_iters = 0; /* 0 = 不限 */
	int i, fd;
	void *buf = NULL;
	uint64_t dev_bytes = 0, offset, n = 0, cap = 1 << 20;
	uint64_t *lat;
	uint64_t cnt_500us = 0, cnt_1ms = 0, cnt_4ms = 0, cnt_10ms = 0, cnt_50ms = 0;
	struct outlier outs[64];
	int n_outs = 0;
	uint64_t t_start, t_now;
	uint64_t sum_ns = 0, mn_ns = UINT64_MAX, mx_ns = 0;
	uint64_t errors = 0;
	double elapsed;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--dev") && i + 1 < argc) {
			dev = argv[++i];
		} else if (!strcmp(argv[i], "--size") && i + 1 < argc) {
			size = strtoull(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--start-lba") && i + 1 < argc) {
			start_lba = strtoull(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
			seconds = strtod(argv[++i], NULL);
		} else if (!strcmp(argv[i], "--max-iters") && i + 1 < argc) {
			max_iters = strtoull(argv[++i], NULL, 0);
		} else {
			fprintf(stderr,
				"usage: %s [--dev /dev/nvme0n1] [--size 4096] [--start-lba 0] [--seconds 10] [--max-iters N]\n",
				argv[0]);
			return 2;
		}
	}
	if (size == 0 || (size % 4096) != 0) {
		fprintf(stderr, "size must be a non-zero multiple of 4096\n");
		return 2;
	}
	fd = open(dev, O_RDONLY | O_DIRECT);
	if (fd < 0) {
		fprintf(stderr, "open %s O_RDONLY|O_DIRECT failed: %s\n", dev, strerror(errno));
		return 1;
	}
	if (ioctl(fd, BLKGETSIZE64, &dev_bytes) != 0 || dev_bytes == 0) {
		fprintf(stderr, "BLKGETSIZE64 failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	if (posix_memalign(&buf, 4096, (size_t)size) != 0) {
		fprintf(stderr, "posix_memalign failed\n");
		close(fd);
		return 1;
	}
	memset(buf, 0, (size_t)size);
	lat = malloc(cap * sizeof(*lat));
	if (lat == NULL) {
		fprintf(stderr, "malloc lat failed\n");
		return 1;
	}
	offset = start_lba * 512ull;
	if (offset + size > dev_bytes)
		offset = 0;
	t_start = now_ns();
	for (;;) {
		uint64_t t0, t1, d;
		ssize_t rc;

		t_now = now_ns();
		elapsed = (double)(t_now - t_start) / 1e9;
		if (elapsed >= seconds)
			break;
		if (max_iters != 0 && n >= max_iters)
			break;
		t0 = now_ns();
		rc = pread(fd, buf, (size_t)size, (off_t)offset);
		t1 = now_ns();
		if (rc != (ssize_t)size) {
			errors++;
			if (errors <= 5) {
				fprintf(stderr, "pread offset=%" PRIu64 " rc=%zd errno=%s\n",
					offset, rc, rc < 0 ? strerror(errno) : "short");
			}
			offset += size;
			continue;
		}
		d = t1 - t0;
		if (n == cap) {
			cap *= 2;
			lat = realloc(lat, cap * sizeof(*lat));
			if (lat == NULL) {
				fprintf(stderr, "realloc lat failed\n");
				return 1;
			}
		}
		lat[n] = d;
		sum_ns += d;
		if (d < mn_ns)
			mn_ns = d;
		if (d > mx_ns)
			mx_ns = d;
		if (d > 500000) {
			cnt_500us++;
			if (d > 1000000)
				cnt_1ms++;
			if (d > 4000000)
				cnt_4ms++;
			if (d > 10000000)
				cnt_10ms++;
			if (d > 50000000)
				cnt_50ms++;
			if (n_outs < 64) {
				outs[n_outs].idx = n;
				outs[n_outs].t_s = (double)(t0 - t_start) / 1e9;
				outs[n_outs].lat_us = (double)d / 1000.0;
				n_outs++;
			}
		}
		n++;
		offset += size;
		if (offset + size > dev_bytes)
			offset = start_lba * 512ull;
	}
	elapsed = (double)(now_ns() - t_start) / 1e9;
	close(fd);
	if (n == 0) {
		fprintf(stderr, "no completed I/O (errors=%" PRIu64 ")\n", errors);
		return 1;
	}
	qsort(lat, (size_t)n, sizeof(*lat), cmp_u64);
	printf("DISK read dev=%s size=%" PRIu64 " iters=%" PRIu64 " elapsed=%.3f s errors=%" PRIu64 " usec"
	       " avg=%.3f min=%.3f p50=%.3f p99=%.3f p99.9=%.3f p99.99=%.3f max=%.3f\n",
	       dev, size, n, elapsed, errors,
	       (double)sum_ns / (double)n / 1000.0, (double)mn_ns / 1000.0,
	       pct(lat, n, 0.50), pct(lat, n, 0.99), pct(lat, n, 0.999),
	       pct(lat, n, 0.9999), (double)mx_ns / 1000.0);
	printf("OUTLIER_COUNTS gt_500us=%" PRIu64 " gt_1ms=%" PRIu64 " gt_4ms=%" PRIu64
	       " gt_10ms=%" PRIu64 " gt_50ms=%" PRIu64 " listed=%d\n",
	       cnt_500us, cnt_1ms, cnt_4ms, cnt_10ms, cnt_50ms, n_outs);
	for (i = 0; i < n_outs; i++) {
		printf("OUTLIER idx=%" PRIu64 " t=%.3fs lat=%.3fus\n",
		       outs[i].idx, outs[i].t_s, outs[i].lat_us);
	}
	return 0;
}
