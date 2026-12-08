/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef SPDK_READCACHE_CORE_H
#define SPDK_READCACHE_CORE_H

#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <sys/uio.h>
#include <sys/queue.h>
#include "writeback.h"
#include "spdk_internal/iobuf_lease.h"

struct readcache;
struct readcache_entry;

/* IDs are monotonic within a cache lifetime. Published with token.ready;
 * a waiter reads these fields only after an acquire load observes ready. */
struct readcache_fill_trace {
	uint64_t id, offset, length, created_ns, ready_ns;
	unsigned int waiters;
};

/* Tokens belong to the caller until release. A WAIT token may only be consumed
 * after ready is observed with acquire ordering. No callbacks run under a lock. */
struct readcache_token {
	struct readcache_entry *entry;
	struct readcache_fill_trace fill_trace;
	struct readcache_token *next;
	uint64_t data_offset, length;
	atomic_bool ready;
	bool success, shared;
};

/* Owner-thread sampled profiling. Channels register embedded storage; RPC reads
 * atomics, so sampling adds no shared counter lock. Lifetime counters deliberately
 * survive CLEAN reset_stats. Durations are monotonic wall time (including stalls).
 * Histogram bucket i <= 1024ns << i, with bucket 15 as overflow. */
#define READCACHE_PROFILE_INTERVAL 1024
#define READCACHE_PROFILE_BUCKETS 16
enum readcache_profile_stage {
	READCACHE_P_LOCK_WAIT, READCACHE_P_LOCK_HOLD, READCACHE_P_LOOKUP,
	READCACHE_P_MUTATION_SCAN, READCACHE_P_INVALIDATE, READCACHE_P_ALLOCATE,
	READCACHE_P_EVICT, READCACHE_P_FREE, READCACHE_P_FILL_COPY,
	READCACHE_P_HIT_COPY, READCACHE_P_WARM_COPY,
	READCACHE_P_READ_HIT, READCACHE_P_READ_JOIN, READCACHE_P_READ_OUTSIDE_BASE,
	READCACHE_P_WRITE_OUTSIDE_BASE, READCACHE_P_EARLY_ACK, READCACHE_P_BASE_READ,
	READCACHE_P_BASE_WRITE, READCACHE_P_BASE_FLUSH, READCACHE_P_BG_WRITE,
	READCACHE_P_STAGE_COUNT
};
struct readcache_profile_metric {
	uint64_t samples, total_ns, max_ns, units;
	uint64_t histogram[READCACHE_PROFILE_BUCKETS];
};
struct readcache_profile_stats {
	uint64_t sampled_calls, active_channels, retired_channels;
	struct readcache_profile_metric stages[READCACHE_P_STAGE_COUNT];
};
struct readcache_profile_atomic_metric {
	atomic_uint_fast64_t samples, total_ns, max_ns, units;
	atomic_uint_fast64_t histogram[READCACHE_PROFILE_BUCKETS];
};
struct readcache_profile {
	struct readcache_profile *next;
	struct readcache *cache;
	uint64_t random_state, lock_start;
	atomic_uint_fast64_t sampled_calls;
	struct readcache_profile_atomic_metric stages[READCACHE_P_STAGE_COUNT];
};
void readcache_profile_init(struct readcache *cache, struct readcache_profile *profile);
void readcache_profile_fini(struct readcache_profile *profile);
/* A scope brackets one synchronous core call, never an async I/O lifetime.
 * Scopes cannot nest; call end even when this scope was not sampled. */
void readcache_profile_begin(struct readcache_profile *profile);
void readcache_profile_end(void);
/* An independent sampling decision at wrapper submission. A selected request
 * carries its timestamps across callbacks on its owning channel. */
bool readcache_profile_select(struct readcache_profile *profile);
uint64_t readcache_profile_now_ns(void);
void readcache_profile_elapsed(struct readcache_profile *profile, enum readcache_profile_stage stage,
			       uint64_t elapsed, uint64_t units);
extern const char *const readcache_profile_stage_names[READCACHE_P_STAGE_COUNT];

struct readcache_mutation {
	uint64_t offset;
	uint64_t length;
	bool conflicted;
	uint64_t generation;
	TAILQ_ENTRY(readcache_mutation) link;
};

enum readcache_result {
	READCACHE_BYPASS,
	READCACHE_HIT,
	READCACHE_MISS,
	READCACHE_WAIT,
};

/* LRU is the baseline policy. SLRU (segmented LRU) puts new entries on a
 * probation list and promotes an entry to the protected list only after a
 * second lookup.  In a one-write/ten-read fan-out the duplicated ranges are
 * promoted immediately, while one-hit-wonder traffic (single-reader recall,
 * probes, scans) stays evictable first.  Eviction always drains probation
 * before protected.  Both policies are online-switchable for A/B runs. */
enum readcache_policy {
	READCACHE_POLICY_LRU = 0,
	READCACHE_POLICY_SLRU = 1,
};

/* Request lengths <= (4 KiB << i) land in bucket i; the last bucket is the
 * overflow.  Lets an operator choose max_io_bytes and capacity from one run
 * instead of guessing the deployed strip / iobuf / NVMe split. */
#define READCACHE_SIZE_HIST_BUCKETS 16

struct readcache_stats {
	struct readcache_profile_stats profiling;
	struct writeback_stats writeback;
	uint64_t read_requests, hits, miss_leaders, coalesced, bypasses;
	uint64_t read_fills, write_fills, fill_errors, evictions, invalidations;
	uint64_t allocated_bytes, peak_bytes, entries, active_mutations;
	uint64_t capacity_bytes, max_io_bytes;
	uint64_t read_bytes, hit_bytes, coalesced_bytes, miss_bytes, bypass_bytes;
	uint64_t bypass_disabled, bypass_oversize, bypass_mutation, bypass_budget;
	uint64_t bypass_alloc, bypass_invalid, bypass_external;
	uint64_t pinned_bytes, pinned_entries, loading_entries, ready_entries;
	uint64_t generation, stats_epoch;
	uint64_t io_errors;
	uint64_t direct_fills, direct_hits, direct_warms;
	/* SLRU / inflight observability. */
	uint64_t promotions, demotions, max_waiters, inflight_bytes;
	uint64_t protected_bytes, protected_entries, probation_entries;
	uint64_t size_hist[READCACHE_SIZE_HIST_BUCKETS];
	uint8_t policy, protected_pct;
	bool enabled;
	bool populate_on_write;
};

struct readcache_options {
	bool has_enabled, enabled;
	bool has_capacity;
	uint64_t capacity_bytes;
	bool has_populate_on_write, populate_on_write;
	bool has_policy;
	enum readcache_policy policy;
	bool has_protected_pct;
	unsigned int protected_pct;
	bool clear, reset_stats;
};

/* Capacity includes allocated entry metadata and retained data, including
 * invalidated entries still pinned by readers. The fixed index is also charged.
 * Allocation failure degrades to bypass; it never fails the storage request.
 * max_io_bytes == 0 is rejected here; the bdev adapter resolves it from the
 * base device's split boundary before calling. */
struct readcache *readcache_create(uint64_t capacity_bytes, uint64_t max_io_bytes);
int readcache_destroy(struct readcache *cache);
/* Set before submitting any I/O; independent of parent/client sampling. */
void readcache_trace_enable(struct readcache *cache, bool enabled);
enum readcache_result readcache_acquire(struct readcache *cache, uint64_t offset, uint64_t length,
					struct readcache_token *token);
bool readcache_token_ready(struct readcache_token *token);
bool readcache_copy(struct readcache_token *token, struct iovec *iov, int iovcnt);
void readcache_fill(struct readcache *cache, struct readcache_token *leader,
		    const struct iovec *iov, int iovcnt, bool success);
void readcache_release(struct readcache *cache, struct readcache_token *token);
void readcache_begin_mutation(struct readcache *cache, uint64_t offset, uint64_t length,
			      struct readcache_mutation *mutation);
/* All writes go to the backend. Optional warming is allowed only after backend
 * success and if no overlapping mutation existed throughout this operation. */
void readcache_end_mutation(struct readcache *cache, struct readcache_mutation *mutation,
			    const struct iovec *iov, int iovcnt, bool warm);
void readcache_get_stats(struct readcache *cache, struct readcache_stats *stats);
int readcache_configure(struct readcache *cache, const struct readcache_options *options);
void readcache_record_external_bypass(struct readcache *cache, uint64_t length);
void readcache_record_io_error(struct readcache *cache);

void readcache_reap_dma(struct readcache *cache);
struct spdk_iobuf_lease *readcache_dirty_slot(struct readcache *cache, uint64_t length, void *hint);
enum readcache_result readcache_acquire_iobuf(struct readcache *c, uint64_t offset,
		uint64_t length, struct readcache_token *t, struct spdk_iobuf_exchange *exchange);
bool readcache_share(struct readcache_token *t, struct spdk_iobuf_exchange *exchange);
void readcache_fill_iobuf(struct readcache *c, struct readcache_token *leader,
		const struct iovec *iov, int iovcnt, bool success, struct spdk_iobuf_exchange *exchange);
void readcache_end_mutation_iobuf(struct readcache *c, struct readcache_mutation *mutation,
		const struct iovec *iov, int iovcnt, bool warm, struct spdk_iobuf_exchange *exchange,
		struct spdk_iobuf_lease *committed);

#endif
