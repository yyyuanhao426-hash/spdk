/* SPDX-License-Identifier: BSD-3-Clause */
#include "readcache.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static void sample(struct readcache_profile *p)
{
	/* Force a selected xorshift sample for deterministic instrumentation tests. */
	p->random_state = 0;
	readcache_profile_begin(p);
}

static void check_metrics(const struct readcache_profile_stats *s)
{
	unsigned int i, j;
	for (i = 0; i < READCACHE_P_STAGE_COUNT; i++) {
		uint64_t sum = 0;
		for (j = 0; j < READCACHE_PROFILE_BUCKETS; j++) {
			sum += s->stages[i].histogram[j];
		}
		assert(sum == s->stages[i].samples);
		assert(s->stages[i].total_ns >= s->stages[i].max_ns);
	}
}

struct worker {
	struct readcache *c;
};
static void *reader(void *arg)
{
	struct readcache *c = ((struct worker *)arg)->c;
	struct readcache_profile p;
	struct readcache_token t;
	char data[4096];
	struct iovec iov = {data, sizeof(data)};
	readcache_profile_init(c, &p);
	for (int i = 0; i < 1000; i++) {
		sample(&p);
		assert(readcache_acquire(c, 0, sizeof(data), &t) == READCACHE_HIT);
		assert(readcache_copy(&t, &iov, 1));
		readcache_release(c, &t);
		readcache_profile_end();
		assert(data[0] == 42 && data[4095] == 42);
	}
	readcache_profile_fini(&p);
	return NULL;
}

int main(void)
{
	struct readcache *c = readcache_create(32768, 4096);
	struct readcache_profile p;
	struct readcache_token t;
	struct readcache_mutation m;
	struct readcache_stats before, after;
	struct readcache_options reset = {.reset_stats = true};
	char data[4096];
	struct iovec iov = {data, sizeof(data)};
	pthread_t threads[2];
	struct worker w = {c};
	assert(c);
	memset(data, 42, sizeof(data));
	readcache_profile_init(c, &p);
	assert(readcache_destroy(c) != 0); /* Live profiling storage belongs to channel. */
	for (int i = 0; i < 12; i++) {
		sample(&p);
		assert(readcache_acquire(c, i * sizeof(data), sizeof(data), &t) == READCACHE_MISS);
		readcache_fill(c, &t, &iov, 1, true);
		readcache_release(c, &t);
		readcache_profile_end();
	}
	sample(&p);
	readcache_begin_mutation(c, 0, sizeof(data), &m);
	readcache_end_mutation(c, &m, &iov, 1, true);
	readcache_profile_end();
	readcache_get_stats(c, &before);
	check_metrics(&before.profiling);
	assert(before.profiling.sampled_calls == 13);
	assert(before.profiling.stages[READCACHE_P_EVICT].samples > 0);
	assert(before.profiling.stages[READCACHE_P_FREE].units > 0);
	assert(before.profiling.stages[READCACHE_P_ALLOCATE].units == 13 * sizeof(data));
	assert(before.profiling.stages[READCACHE_P_FILL_COPY].units == 12 * sizeof(data));
	assert(before.profiling.stages[READCACHE_P_WARM_COPY].units == sizeof(data));
	readcache_profile_fini(&p);
	for (int i = 0; i < 2; i++) {
		assert(pthread_create(&threads[i], NULL, reader, &w) == 0);
	}
	for (int i = 0; i < 2; i++) {
		assert(pthread_join(threads[i], NULL) == 0);
	}
	readcache_get_stats(c, &before);
	check_metrics(&before.profiling);
	assert(before.profiling.sampled_calls == 2013);
	assert(before.profiling.active_channels == 0 && before.profiling.retired_channels == 3);
	assert(before.profiling.stages[READCACHE_P_HIT_COPY].units == 2000 * sizeof(data));
	assert(readcache_configure(c, &reset) == 0);
	readcache_get_stats(c, &after);
	assert(!memcmp(&before.profiling, &after.profiling, sizeof(before.profiling)));
	assert(readcache_destroy(c) == 0);
	puts("PASS profiling: sampled stages/bytes/histograms, independent owners, retired-channel "
	     "merge and CLEAN reset isolation");
	return 0;
}
