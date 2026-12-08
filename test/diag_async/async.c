/* SPDX-License-Identifier: BSD-3-Clause */
#define SPDK_DIAG_SCOPE "test"
#include "spdk_internal/diag_async.h"
#include <assert.h>

struct sink {
	pthread_mutex_t lock;
	pthread_cond_t cv;
	bool entered, release;
	char data[65536];
	size_t used;
	pthread_t producer;
};
static ssize_t
blocked_write(void *arg, const char *buf, size_t len)
{
	struct sink *s = arg;
	assert(!pthread_equal(pthread_self(), s->producer));
	pthread_mutex_lock(&s->lock);
	s->entered = true;
	pthread_cond_broadcast(&s->cv);
	while (!s->release)
		pthread_cond_wait(&s->cv, &s->lock);
	assert(s->used + len < sizeof(s->data));
	memcpy(s->data + s->used, buf, len);
	s->used += len;
	s->data[s->used] = 0;
	pthread_mutex_unlock(&s->lock);
	return len;
}
static void *
produce(void *arg)
{
	uint64_t lane = (uintptr_t)arg;
	for (uint64_t i = 0; i < 2000; i++) {
		uint64_t seq = (lane << 56) | i;
		const struct spdk_diag_field fields[] = {{"seq", seq, false},
							 {"inverse", ~seq, false}};
		spdk_diag_record("CONCURRENT", fields, 2, NULL, NULL, NULL, NULL);
	}
	return NULL;
}
static int
stress(void)
{
	pthread_t threads[8];
	static bool seen[8][2000];
	FILE *out = tmpfile();
	char line[8192];
	uint64_t count = 0;
	assert(out);
	setenv("SPDK_DIAG_ASYNC_CAPACITY", "32768", 1);
	g_spdk_diag_output = out;
	spdk_diag_async_init();
	for (uintptr_t i = 0; i < 8; i++)
		assert(pthread_create(&threads[i], NULL, produce, (void *)i) == 0);
	for (unsigned i = 0; i < 8; i++)
		pthread_join(threads[i], NULL);
	spdk_diag_async_shutdown();
	rewind(out);
	while (fgets(line, sizeof(line), out)) {
		uint64_t seq, inverse;
		if (strncmp(line, "CONCURRENT ", 11))
			continue;
		assert(sscanf(line, "CONCURRENT seq=%" SCNu64 " inverse=%" SCNu64, &seq,
			      &inverse) == 2);
		assert(inverse == ~seq);
		uint64_t lane = seq >> 56, i = seq & ((UINT64_C(1) << 56) - 1);
		assert(lane < 8 && i < 2000 && !seen[lane][i]);
		seen[lane][i] = true;
		count++;
	}
	assert(count == atomic_load(&g_spdk_diag.enqueued));
	assert(count == atomic_load(&g_spdk_diag.written));
	assert(count + atomic_load(&g_spdk_diag.dropped_full) +
		   atomic_load(&g_spdk_diag.dropped_contention) ==
	       16000);
	assert(!atomic_load(&g_spdk_diag.write_errors) && !atomic_load(&g_spdk_diag.format_errors));
	fclose(out);
	puts("PASS eight producers: untorn records, exact 64-bit IDs, no duplicate publication and "
	     "complete loss accounting");
	return 0;
}
int
main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "stress"))
		return stress();

	struct sink sink = {.lock = PTHREAD_MUTEX_INITIALIZER,
			    .cv = PTHREAD_COND_INITIALIZER,
			    .producer = pthread_self()};
	cookie_io_functions_t io = {.write = blocked_write};
	FILE *out = fopencookie(&sink, "w", io);
	assert(out);
	setvbuf(out, NULL, _IONBF, 0);
	setenv("SPDK_DIAG_ASYNC_CAPACITY", "64", 1);
	g_spdk_diag_output = out;
	spdk_diag_async_init();
	struct spdk_diag_field f[] = {{"id", 7, false}};
	char cache[] = "CacheOriginal";
	assert(spdk_diag_record("TEST_EVENT", f, 1, "cache", cache, NULL, NULL));
	memset(cache, 'x', strlen(cache));
	pthread_mutex_lock(&sink.lock);
	while (!sink.entered)
		pthread_cond_wait(&sink.cv, &sink.lock);
	pthread_mutex_unlock(&sink.lock);
	/* The sink is blocked for this entire loop. A synchronous implementation hangs. */
	for (uint64_t i = 0; i < 10000; i++) {
		f[0].value = i;
		spdk_diag_record("TEST_EVENT", f, 1, NULL, NULL, NULL, NULL);
	}
	assert(atomic_load(&g_spdk_diag.dropped_full) > 0);
	assert(atomic_load(&g_spdk_diag.enqueued) <= 65);
	char oversized[SPDK_DIAG_TEXT + 1];
	memset(oversized, 'x', sizeof(oversized) - 1);
	oversized[sizeof(oversized) - 1] = 0;
	assert(!spdk_diag_record("TEST_EVENT", f, 1, "cache", oversized, NULL, NULL));
	assert(atomic_load(&g_spdk_diag.dropped_oversize) == 1);
	pthread_mutex_lock(&sink.lock);
	sink.release = true;
	pthread_cond_broadcast(&sink.cv);
	pthread_mutex_unlock(&sink.lock);
	spdk_diag_async_shutdown();
	assert(strstr(sink.data, "TEST_EVENT cache=CacheOriginal id=7\n"));
	assert(strstr(sink.data, "SPDK_DIAG_ASYNC scope=test"));
	assert(atomic_load(&g_spdk_diag.written) == atomic_load(&g_spdk_diag.enqueued));
	fclose(out);
	puts("PASS blocked log sink never blocks producer; bounded queue, copied identity, loss "
	     "accounting and shutdown drain");
	return 0;
}
