/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef SPDK_INTERNAL_DIAG_ASYNC_H
#define SPDK_INTERNAL_DIAG_ASYNC_H

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef SPDK_DIAG_SCOPE
#define SPDK_DIAG_SCOPE "spdk"
#endif

/* One bounded MPSC journal and output thread per including translation unit.
 * Prime during transport/module setup. Steady-state producers only copy values
 * and use at most eight CAS attempts: no formatting, I/O, allocation, mutex,
 * sleep or wait for the consumer. Full/contention drops are explicit.
 * Tags and field keys MUST be static strings; request-owned string values are
 * copied. No bio, request, qpair or cache lifetime is retained by this journal. */
#define SPDK_DIAG_MAX_FIELDS 64
#define SPDK_DIAG_TEXT 128
struct spdk_diag_field {
	const char *key;
	uint64_t value;
	bool signed_value;
};
struct spdk_diag_record {
	const char *tag, *text_key[2];
	char text[2][SPDK_DIAG_TEXT];
	unsigned int count;
	struct spdk_diag_field fields[SPDK_DIAG_MAX_FIELDS];
};
struct spdk_diag_cell {
	atomic_uint_fast64_t sequence;
	struct spdk_diag_record record;
};
struct spdk_diag_async {
	struct spdk_diag_cell *cells;
	uint64_t capacity;
	atomic_uint_fast64_t enqueue, enqueued, written;
	atomic_uint_fast64_t dropped_full, dropped_contention, dropped_oversize;
	atomic_uint_fast64_t dropped_stopped, init_errors, write_errors, format_errors;
	atomic_bool available, stopping, started;
	pthread_t worker;
};
static struct spdk_diag_async g_spdk_diag;
static pthread_once_t g_spdk_diag_once = PTHREAD_ONCE_INIT;
static FILE *g_spdk_diag_output;
static void spdk_diag_async_shutdown(void);

static bool
spdk_diag_write(const char *line, size_t length)
{
	if (fwrite(line, 1, length, g_spdk_diag_output) != length) {
		atomic_fetch_add_explicit(&g_spdk_diag.write_errors, 1, memory_order_relaxed);
		return false;
	}
	return true;
}

static void
spdk_diag_stats(void)
{
	char line[768];
	int n;
#define DIAG_COUNT(field) (uint64_t)atomic_load_explicit(&g_spdk_diag.field, memory_order_relaxed)
	n = snprintf(line, sizeof(line),
		     "SPDK_DIAG_ASYNC scope=%s cumulative=1 capacity=%" PRIu64 " enqueued=%" PRIu64
		     " written=%" PRIu64 " dropped_full=%" PRIu64 " dropped_contention=%" PRIu64
		     " dropped_oversize=%" PRIu64 " dropped_stopped=%" PRIu64
		     " init_errors=%" PRIu64 " write_errors=%" PRIu64 " format_errors=%" PRIu64
		     "\n",
		     SPDK_DIAG_SCOPE, g_spdk_diag.capacity, DIAG_COUNT(enqueued),
		     DIAG_COUNT(written), DIAG_COUNT(dropped_full), DIAG_COUNT(dropped_contention),
		     DIAG_COUNT(dropped_oversize), DIAG_COUNT(dropped_stopped),
		     DIAG_COUNT(init_errors), DIAG_COUNT(write_errors), DIAG_COUNT(format_errors));
#undef DIAG_COUNT
	if (n > 0 && (size_t)n < sizeof(line))
		spdk_diag_write(line, (size_t)n);
}

static bool
spdk_diag_format(const struct spdk_diag_record *r, char *line, size_t size, size_t *length)
{
	size_t used = 0;
	int n;
#define DIAG_APPEND(...)                                                                           \
	do {                                                                                       \
		n = snprintf(line + used, size - used, __VA_ARGS__);                               \
		if (n < 0 || (size_t)n >= size - used)                                             \
			return false;                                                              \
		used += (size_t)n;                                                                 \
	} while (0)
	DIAG_APPEND("%s", r->tag);
	for (unsigned int i = 0; i < 2; i++) {
		if (r->text_key[i])
			DIAG_APPEND(" %s=%s", r->text_key[i], r->text[i]);
	}
	for (unsigned int i = 0; i < r->count; i++) {
		if (r->fields[i].signed_value) {
			DIAG_APPEND(" %s=%" PRId64, r->fields[i].key, (int64_t)r->fields[i].value);
		} else {
			DIAG_APPEND(" %s=%" PRIu64, r->fields[i].key, r->fields[i].value);
		}
	}
	DIAG_APPEND("\n");
#undef DIAG_APPEND
	*length = used;
	return true;
}

static void *
spdk_diag_worker(void *unused)
{
	uint64_t position = 0, last_second = 0;
	const struct timespec pause = {.tv_nsec = 1000000};
	char line[8192];
	(void)unused;
#ifdef __linux__
	(void)pthread_setname_np(pthread_self(), "spdk-diag-out");
#endif
	for (;;) {
		struct spdk_diag_cell *cell =
		    &g_spdk_diag.cells[position & (g_spdk_diag.capacity - 1)];
		uint64_t seq = atomic_load_explicit(&cell->sequence, memory_order_acquire);
		struct timespec now;
		if (seq == position + 1) {
			size_t length;
			bool ok = spdk_diag_format(&cell->record, line, sizeof(line), &length);
			/* Release the slot before potentially blocking in the sink. */
			atomic_store_explicit(&cell->sequence, position + g_spdk_diag.capacity,
					      memory_order_release);
			position++;
			if (ok) {
				if (spdk_diag_write(line, length)) {
					atomic_fetch_add_explicit(&g_spdk_diag.written, 1,
								  memory_order_relaxed);
				}
			} else {
				atomic_fetch_add_explicit(&g_spdk_diag.format_errors, 1,
							  memory_order_relaxed);
			}
		} else {
			if (atomic_load_explicit(&g_spdk_diag.stopping, memory_order_acquire) &&
			    position ==
				atomic_load_explicit(&g_spdk_diag.enqueue, memory_order_relaxed))
				break;
			nanosleep(&pause, NULL);
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		if ((uint64_t)now.tv_sec != last_second) {
			spdk_diag_stats();
			last_second = (uint64_t)now.tv_sec;
		}
	}
	spdk_diag_stats();
	return NULL;
}

static void
spdk_diag_init_once(void)
{
	const char *setting = getenv("SPDK_DIAG_ASYNC_CAPACITY");
	uint64_t capacity = 8192;
	char *end;
	if (!g_spdk_diag_output)
		g_spdk_diag_output = stderr;
	if (setting) {
		errno = 0;
		capacity = strtoull(setting, &end, 10);
		if (errno || *end || capacity < 64 || capacity > 65536 ||
		    (capacity & (capacity - 1)))
			goto fail;
	}
	g_spdk_diag.capacity = capacity;
	g_spdk_diag.cells = calloc((size_t)capacity, sizeof(*g_spdk_diag.cells));
	if (!g_spdk_diag.cells)
		goto fail;
	for (uint64_t i = 0; i < capacity; i++)
		atomic_init(&g_spdk_diag.cells[i].sequence, i);
	if (pthread_create(&g_spdk_diag.worker, NULL, spdk_diag_worker, NULL) != 0)
		goto fail;
	atomic_store_explicit(&g_spdk_diag.started, true, memory_order_release);
	atomic_store_explicit(&g_spdk_diag.available, true, memory_order_release);
	atexit(spdk_diag_async_shutdown);
	return;
fail:
	atomic_fetch_add_explicit(&g_spdk_diag.init_errors, 1, memory_order_relaxed);
	/* Called during setup; deliberately never fall back to synchronous records. */
	spdk_diag_stats();
}

static void
spdk_diag_async_init(void)
{
	pthread_once(&g_spdk_diag_once, spdk_diag_init_once);
}

static bool
spdk_diag_record(const char *tag, const struct spdk_diag_field *fields, unsigned int count,
		 const char *key0, const char *text0, const char *key1, const char *text1)
{
	struct spdk_diag_cell *cell = NULL;
	uint64_t position;
	size_t len0 = text0 ? strnlen(text0, SPDK_DIAG_TEXT) : 0;
	size_t len1 = text1 ? strnlen(text1, SPDK_DIAG_TEXT) : 0;
	/* Initialization belongs to setup, never the measured request path. */
	if (count > SPDK_DIAG_MAX_FIELDS || len0 == SPDK_DIAG_TEXT || len1 == SPDK_DIAG_TEXT) {
		atomic_fetch_add_explicit(&g_spdk_diag.dropped_oversize, 1, memory_order_relaxed);
		return false;
	}
	if (!atomic_load_explicit(&g_spdk_diag.available, memory_order_acquire)) {
		atomic_fetch_add_explicit(&g_spdk_diag.dropped_stopped, 1, memory_order_relaxed);
		return false;
	}
	position = atomic_load_explicit(&g_spdk_diag.enqueue, memory_order_relaxed);
	for (unsigned int attempt = 0; attempt < 8; attempt++) {
		cell = &g_spdk_diag.cells[position & (g_spdk_diag.capacity - 1)];
		uint64_t seq = atomic_load_explicit(&cell->sequence, memory_order_acquire);
		int64_t diff = (int64_t)(seq - position);
		if (diff < 0) {
			atomic_fetch_add_explicit(&g_spdk_diag.dropped_full, 1,
						  memory_order_relaxed);
			return false;
		}
		if (diff == 0 && atomic_compare_exchange_strong_explicit(
				     &g_spdk_diag.enqueue, &position, position + 1,
				     memory_order_relaxed, memory_order_relaxed))
			goto claimed;
		position = atomic_load_explicit(&g_spdk_diag.enqueue, memory_order_relaxed);
	}
	atomic_fetch_add_explicit(&g_spdk_diag.dropped_contention, 1, memory_order_relaxed);
	return false;
claimed:
	cell->record.tag = tag;
	cell->record.count = count;
	cell->record.text_key[0] = key0;
	cell->record.text_key[1] = key1;
	if (text0)
		memcpy(cell->record.text[0], text0, len0);
	cell->record.text[0][len0] = 0;
	if (text1)
		memcpy(cell->record.text[1], text1, len1);
	cell->record.text[1][len1] = 0;
	if (count) {
		memcpy(cell->record.fields, fields, count * sizeof(*fields));
	}
	atomic_fetch_add_explicit(&g_spdk_diag.enqueued, 1, memory_order_relaxed);
	atomic_store_explicit(&cell->sequence, position + 1, memory_order_release);
	return true;
}

/* Stop producers before explicit shutdown. Process-lifetime storage is retained
 * so a late teardown diagnostic cannot dereference freed ring memory. */
static void
spdk_diag_async_shutdown(void)
{
	if (!atomic_exchange_explicit(&g_spdk_diag.started, false, memory_order_acq_rel))
		return;
	atomic_store_explicit(&g_spdk_diag.available, false, memory_order_release);
	atomic_store_explicit(&g_spdk_diag.stopping, true, memory_order_release);
	pthread_join(g_spdk_diag.worker, NULL);
}
#endif
