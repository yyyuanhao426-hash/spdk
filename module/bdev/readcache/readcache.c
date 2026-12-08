/* SPDX-License-Identifier: BSD-3-Clause */
#include "readcache.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define READCACHE_BUCKETS 1024
/* A lookup count of two is enough to tell a fan-out range from a one-hit
 * wonder: the miss leader is not a lookup, and coalesced followers and hits
 * are.  Single-reader traffic never reaches the threshold. */
#define READCACHE_PROMOTE_HITS 2

struct readcache_entry {
	struct readcache_fill_trace fill_trace;
	uint64_t offset, length;
	unsigned int refs;
	unsigned int hits;
	unsigned int waiter_count;
	bool indexed, loading, in_protected;
	struct spdk_iobuf_lease *lease;
	struct readcache_entry *hash_next;
	struct readcache_token *waiters;
	TAILQ_ENTRY(readcache_entry) lru;
	TAILQ_ENTRY(readcache_entry) all;
};

/* Named head type so the two segment lists share one pointer type. */
TAILQ_HEAD(readcache_entry_list, readcache_entry);

struct readcache {
	bool trace_enabled;
	uint64_t next_fill_id;
	struct readcache_profile *profiles;
	struct readcache_profile_stats retired_profile;
	pthread_mutex_t lock;
	struct readcache_entry *buckets[READCACHE_BUCKETS];
	/* Eviction order: probation first, protected only when probation has no
	 * reclaimable entry.  With the LRU policy every entry stays on
	 * probation, so the two lists behave exactly like the original single
	 * LRU and all existing A/B baselines remain comparable. */
	struct readcache_entry_list probation;
	struct readcache_entry_list protected;
	struct readcache_entry_list all;
	atomic_bool reap_pending;
	struct readcache_entry_list retired; /* Unindexed, still in use by DMA. */
	TAILQ_HEAD(, readcache_mutation) mutations;
	struct readcache_stats stats;
	enum readcache_policy policy;
	unsigned int protected_pct;
	uint64_t protected_limit;
	uint64_t protected_bytes;
};

const char *const readcache_profile_stage_names[READCACHE_P_STAGE_COUNT] = {
	"lock_wait", "lock_hold", "lookup", "mutation_scan", "invalidate",
	"allocate", "evict", "free", "fill_copy", "hit_copy", "warm_copy",
	"read_hit", "read_join", "read_outside_base", "write_outside_base", "early_ack",
	"base_read", "base_write", "base_flush", "background_write"
};
static _Thread_local struct readcache_profile *g_profile;

uint64_t
readcache_profile_now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + ts.tv_nsec;
}

static inline uint64_t
profile_now(void)
{
	return g_profile ? readcache_profile_now_ns() : 0;
}

void
readcache_profile_elapsed(struct readcache_profile *profile, enum readcache_profile_stage stage,
			  uint64_t elapsed, uint64_t units)
{
	struct readcache_profile_atomic_metric *m;
	uint64_t old;
	unsigned int i = 0;

	m = &profile->stages[stage];
	atomic_fetch_add_explicit(&m->total_ns, elapsed, memory_order_relaxed);
	atomic_fetch_add_explicit(&m->units, units, memory_order_relaxed);
	old = atomic_load_explicit(&m->max_ns, memory_order_relaxed);
	if (elapsed > old) {
		/* This channel has one writer. RPC only reads these counters. */
		atomic_store_explicit(&m->max_ns, elapsed, memory_order_relaxed);
	}
	while (i < READCACHE_PROFILE_BUCKETS - 1 && elapsed > (UINT64_C(1024) << i)) {
		i++;
	}
	atomic_fetch_add_explicit(&m->histogram[i], 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&m->samples, 1, memory_order_relaxed);
}

static void
profile_record(enum readcache_profile_stage stage, uint64_t start, uint64_t units)
{
	if (g_profile) {
		readcache_profile_elapsed(g_profile, stage, readcache_profile_now_ns() - start, units);
	}
}

static void
profile_merge(struct readcache_profile_stats *s, struct readcache_profile *p)
{
	unsigned int i, j;

	s->sampled_calls += atomic_load_explicit(&p->sampled_calls, memory_order_relaxed);
	for (i = 0; i < READCACHE_P_STAGE_COUNT; i++) {
		struct readcache_profile_metric *m = &s->stages[i];
		struct readcache_profile_atomic_metric *a = &p->stages[i];
		uint64_t max = atomic_load_explicit(&a->max_ns, memory_order_relaxed);
		m->samples += atomic_load_explicit(&a->samples, memory_order_relaxed);
		m->total_ns += atomic_load_explicit(&a->total_ns, memory_order_relaxed);
		m->units += atomic_load_explicit(&a->units, memory_order_relaxed);
		if (max > m->max_ns) {
			m->max_ns = max;
		}
		for (j = 0; j < READCACHE_PROFILE_BUCKETS; j++) {
			m->histogram[j] +=
			    atomic_load_explicit(&a->histogram[j], memory_order_relaxed);
		}
	}
}

void
readcache_profile_init(struct readcache *c, struct readcache_profile *p)
{
	unsigned int i, j;

	memset(p, 0, sizeof(*p));
	p->cache = c;
	p->random_state = ((uintptr_t)p >> 3) ^ UINT64_C(0x9e3779b97f4a7c15);
	if (!p->random_state) {
		p->random_state = 1;
	}
	atomic_init(&p->sampled_calls, 0);
	for (i = 0; i < READCACHE_P_STAGE_COUNT; i++) {
		atomic_init(&p->stages[i].samples, 0);
		atomic_init(&p->stages[i].total_ns, 0);
		atomic_init(&p->stages[i].max_ns, 0);
		atomic_init(&p->stages[i].units, 0);
		for (j = 0; j < READCACHE_PROFILE_BUCKETS; j++) {
			atomic_init(&p->stages[i].histogram[j], 0);
		}
	}
	pthread_mutex_lock(&c->lock);
	p->next = c->profiles;
	c->profiles = p;
	pthread_mutex_unlock(&c->lock);
}

void
readcache_profile_fini(struct readcache_profile *p)
{
	struct readcache *c = p->cache;
	struct readcache_profile **it;

	assert(g_profile != p);
	pthread_mutex_lock(&c->lock);
	for (it = &c->profiles; *it != p; it = &(*it)->next) {
		assert(*it);
	}
	*it = p->next;
	profile_merge(&c->retired_profile, p);
	c->retired_profile.retired_channels++;
	pthread_mutex_unlock(&c->lock);
	p->cache = NULL;
}

bool
readcache_profile_select(struct readcache_profile *p)
{
	uint64_t x = p->random_state;

	/* xorshift avoids phase-locking the sampler to a repeated acquire/fill/
	 * release sequence. No clock read or atomic update on unsampled calls. */
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	p->random_state = x;
	return (x & (READCACHE_PROFILE_INTERVAL - 1)) == 0;
}

void
readcache_profile_begin(struct readcache_profile *p)
{
	assert(!g_profile);
	if (readcache_profile_select(p)) {
		g_profile = p;
		atomic_fetch_add_explicit(&p->sampled_calls, 1, memory_order_relaxed);
	}
}

void
readcache_profile_end(void)
{
	g_profile = NULL;
}

static void
cache_lock(struct readcache *c)
{
	uint64_t start = profile_now();

	pthread_mutex_lock(&c->lock);
	profile_record(READCACHE_P_LOCK_WAIT, start, 0);
	if (g_profile) {
		g_profile->lock_start = profile_now();
	}
}

static void
cache_unlock(struct readcache *c)
{
	if (g_profile) {
		profile_record(READCACHE_P_LOCK_HOLD, g_profile->lock_start, 0);
	}
	pthread_mutex_unlock(&c->lock);
}

/* Profiling storage is diagnostic/channel overhead, outside the CLEAN data
 * quota, so enabling observation preserves the existing cache admission budget. */
static uint64_t
cache_fixed_charge(void)
{
	return sizeof(struct readcache) - sizeof(struct readcache_profile_stats) * 2 -
	       sizeof(struct readcache_profile *);
}

static uint64_t
charge(struct readcache_entry *e)
{
	return sizeof(*e) + sizeof(*e->lease) + e->lease->capacity;
}

/* Integer-only percentage; capacity is a byte budget, rounding is harmless. */
static uint64_t
protected_limit(uint64_t capacity_bytes, unsigned int pct)
{
	return capacity_bytes / 100 * pct;
}

static unsigned int
size_hist_bucket(uint64_t length)
{
	unsigned int i;

	for (i = 0; i < READCACHE_SIZE_HIST_BUCKETS - 1; i++) {
		if (length <= (UINT64_C(4096) << i)) {
			return i;
		}
	}
	return READCACHE_SIZE_HIST_BUCKETS - 1;
}

static bool
overlap(uint64_t a, uint64_t alen, uint64_t b, uint64_t blen)
{
	/* Subtraction avoids overflowing end addresses, including full-device reset. */
	return alen && blen && (a <= b ? b - a < alen : a - b < blen);
}

static unsigned int
bucket(struct readcache *c, uint64_t offset)
{
	return (offset / c->stats.max_io_bytes) % READCACHE_BUCKETS;
}

static bool
mutating(struct readcache *c, uint64_t offset, uint64_t length)
{
	struct readcache_mutation *m;
	uint64_t start = profile_now(), examined = 0;

	TAILQ_FOREACH (m, &c->mutations, link) {
		examined++;
		if (overlap(offset, length, m->offset, m->length)) {
			profile_record(READCACHE_P_MUTATION_SCAN, start, examined);
			return true;
		}
	}
	profile_record(READCACHE_P_MUTATION_SCAN, start, examined);
	return false;
}

static void
free_entry(struct readcache *c, struct readcache_entry *e)
{
	uint64_t start, bytes;

	assert(!e->indexed && !e->refs && !e->waiters && !e->in_protected);
	c->stats.allocated_bytes -= charge(e);
	c->stats.entries--;
	TAILQ_REMOVE(&c->all, e, all);
	start = profile_now();
	bytes = e->length;
	spdk_iobuf_lease_put(e->lease);
	free(e);
	profile_record(READCACHE_P_FREE, start, bytes);
}

static bool
entry_reclaimable(struct readcache_entry *e)
{
	return e->refs == 0 && __atomic_load_n(&e->lease->refs, __ATOMIC_RELAXED) == 1;
}

/* Once unindexed, new readers cannot acquire a reference. A transport may
 * finish on another thread or even after this namespace has been destroyed. */
static void
retire_entry(struct readcache *c, struct readcache_entry *e)
{
	if (entry_reclaimable(e)) {
		free_entry(c, e);
	} else {
		TAILQ_INSERT_TAIL(&c->retired, e, lru);
		atomic_store_explicit(&c->reap_pending, true, memory_order_relaxed);
	}
}

static void
reap_retired(struct readcache *c)
{
	struct readcache_entry *e, *next;

	for (e = TAILQ_FIRST(&c->retired); e; e = next) {
		next = TAILQ_NEXT(e, lru);
		if (entry_reclaimable(e)) {
			TAILQ_REMOVE(&c->retired, e, lru);
			free_entry(c, e);
		}
	}
	atomic_store_explicit(&c->reap_pending, !TAILQ_EMPTY(&c->retired), memory_order_relaxed);
}

void
readcache_reap_dma(struct readcache *c)
{
	if (atomic_load_explicit(&c->reap_pending, memory_order_relaxed)) {
		cache_lock(c);
		reap_retired(c);
		cache_unlock(c);
	}
}

static void
unindex(struct readcache *c, struct readcache_entry *e)
{
	struct readcache_entry **p;

	if (!e->indexed) {
		return;
	}
	p = &c->buckets[bucket(c, e->offset)];
	while (*p != e) {
		assert(*p != NULL);
		p = &(*p)->hash_next;
	}
	*p = e->hash_next;
	TAILQ_REMOVE(e->in_protected ? &c->protected : &c->probation, e, lru);
	if (e->in_protected) {
		assert(c->protected_bytes >= charge(e));
		c->protected_bytes -= charge(e);
		e->in_protected = false;
	}
	e->indexed = false;
	if (e->refs == 0) {
		retire_entry(c, e);
	}
}

/* Move the oldest reclaimable protected entry back to probation.  Pinned or
 * loading entries cannot be demoted; the caller tolerates a temporarily over
 * budget protected segment rather than evicting a live fan-out. */
static bool
demote_one(struct readcache *c)
{
	struct readcache_entry *e;

	TAILQ_FOREACH (e, &c->protected, lru) {
		if (e->refs == 0) {
			break;
		}
	}
	if (e == NULL) {
		return false;
	}
	TAILQ_REMOVE(&c->protected, e, lru);
	TAILQ_INSERT_TAIL(&c->probation, e, lru);
	e->in_protected = false;
	assert(c->protected_bytes >= charge(e));
	c->protected_bytes -= charge(e);
	c->stats.demotions++;
	return true;
}

static void
trim_protected(struct readcache *c)
{
	while (c->protected_bytes > c->protected_limit && demote_one(c)) {
	}
}

static void
touch(struct readcache *c, struct readcache_entry *e)
{
	if (c->policy == READCACHE_POLICY_SLRU && !e->in_protected &&
	    e->hits >= READCACHE_PROMOTE_HITS) {
		TAILQ_REMOVE(&c->probation, e, lru);
		TAILQ_INSERT_TAIL(&c->protected, e, lru);
		e->in_protected = true;
		c->protected_bytes += charge(e);
		c->stats.promotions++;
		trim_protected(c);
		return;
	}
	if (e->in_protected) {
		TAILQ_REMOVE(&c->protected, e, lru);
		TAILQ_INSERT_TAIL(&c->protected, e, lru);
	} else {
		TAILQ_REMOVE(&c->probation, e, lru);
		TAILQ_INSERT_TAIL(&c->probation, e, lru);
	}
}

static struct readcache_entry *
evict_victim(struct readcache *c, uint64_t slot_size)
{
	struct readcache_entry *e;

	TAILQ_FOREACH (e, &c->probation, lru) {
		if (entry_reclaimable(e) && (!slot_size || e->lease->capacity == slot_size)) {
			return e;
		}
	}
	TAILQ_FOREACH (e, &c->protected, lru) {
		if (entry_reclaimable(e) && (!slot_size || e->lease->capacity == slot_size)) {
			return e;
		}
	}
	return NULL;
}

/* One bounded reclamation attempt on physical pool pressure. Dirty admission
 * uses the same rule so a full CLEAN cache cannot permanently crowd it out. */
static struct spdk_iobuf_lease *
get_slot(struct readcache *c, uint64_t length, void *hint)
{
	struct spdk_iobuf_lease *lease = spdk_iobuf_lease_get(length, hint);
	struct readcache_entry *victim;

	if (!lease && errno == EAGAIN && !TAILQ_EMPTY(&c->retired)) {
		reap_retired(c);
		lease = spdk_iobuf_lease_get(length, hint);
	}
	if (!lease && errno == EAGAIN) {
		victim = evict_victim(c, spdk_iobuf_lease_capacity(length));
		if (victim) {
			unindex(c, victim);
			c->stats.evictions++;
			lease = spdk_iobuf_lease_get(length, hint);
		}
	}
	return lease;
}

struct spdk_iobuf_lease *
readcache_dirty_slot(struct readcache *c, uint64_t length, void *hint)
{
	struct spdk_iobuf_lease *lease;

	cache_lock(c);
	lease = get_slot(c, length, hint);
	cache_unlock(c);
	return lease;
}

static struct readcache_entry *
allocate_entry(struct readcache *c, uint64_t offset, uint64_t length, bool *allocation_failed,
	       struct spdk_iobuf_exchange *exchange, struct spdk_iobuf_lease *committed)
{
	struct readcache_entry *e, *victim;
	uint64_t capacity = spdk_iobuf_lease_capacity(length);
	uint64_t need = sizeof(*e) + sizeof(*e->lease) + capacity;
	unsigned int b;
	uint64_t start;

	*allocation_failed = false;

	if (!capacity || need > c->stats.capacity_bytes - cache_fixed_charge()) {
		return NULL;
	}
	if (need > c->stats.capacity_bytes - c->stats.allocated_bytes) {
		reap_retired(c);
	}
	while (need > c->stats.capacity_bytes - c->stats.allocated_bytes) {
		start = profile_now();
		victim = evict_victim(c, 0);
		if (victim == NULL) {
			return NULL;
		}
		c->stats.evictions++;
		unindex(c, victim);
		profile_record(READCACHE_P_EVICT, start, 1);
	}
	start = profile_now();
	e = calloc(1, sizeof(*e));
	if (e == NULL) {
		*allocation_failed = true;
		profile_record(READCACHE_P_ALLOCATE, start, length);
		return NULL;
	}
	if (committed) {
		spdk_iobuf_lease_ref(committed);
		e->lease = committed;
	} else {
		void *hint = exchange ? exchange->original.iov_base : NULL;

		e->lease = get_slot(c, length, hint);
	}
	if (e->lease == NULL) {
		*allocation_failed = true;
		free(e);
		profile_record(READCACHE_P_ALLOCATE, start, length);
		return NULL;
	}
	profile_record(READCACHE_P_ALLOCATE, start, length);
	e->offset = offset;
	e->length = length;
	e->loading = true;
	e->indexed = true;
	e->in_protected = false;
	e->hits = 0;
	e->waiter_count = 0;
	b = bucket(c, offset);
	e->hash_next = c->buckets[b];
	c->buckets[b] = e;
	TAILQ_INSERT_TAIL(&c->probation, e, lru);
	TAILQ_INSERT_TAIL(&c->all, e, all);
	c->stats.allocated_bytes += charge(e);
	if (c->stats.allocated_bytes > c->stats.peak_bytes) {
		c->stats.peak_bytes = c->stats.allocated_bytes;
	}
	c->stats.entries++;
	return e;
}

struct readcache *
readcache_create(uint64_t capacity_bytes, uint64_t max_io_bytes)
{
	struct readcache *c;

	if (max_io_bytes == 0 || max_io_bytes > SIZE_MAX - sizeof(struct readcache_entry) ||
	    capacity_bytes < cache_fixed_charge() + sizeof(struct readcache_entry) + 1) {
		return NULL;
	}
	c = calloc(1, sizeof(*c));
	if (c == NULL) {
		return NULL;
	}
	if (pthread_mutex_init(&c->lock, NULL) != 0) {
		free(c);
		return NULL;
	}
	TAILQ_INIT(&c->probation);
	TAILQ_INIT(&c->protected);
	TAILQ_INIT(&c->all);
	TAILQ_INIT(&c->retired);
	atomic_init(&c->reap_pending, false);
	TAILQ_INIT(&c->mutations);
	c->policy = READCACHE_POLICY_LRU;
	c->protected_pct = 50;
	c->stats.capacity_bytes = capacity_bytes;
	c->stats.enabled = true;
	c->stats.generation = 1;
	c->stats.stats_epoch = 1;
	c->stats.max_io_bytes = max_io_bytes;
	c->stats.allocated_bytes = c->stats.peak_bytes = cache_fixed_charge();
	c->protected_limit = protected_limit(capacity_bytes, c->protected_pct);
	return c;
}

int
readcache_destroy(struct readcache *c)
{
	struct readcache_entry *e;

	cache_lock(c);
	if (c->profiles || !TAILQ_EMPTY(&c->mutations)) {
		cache_unlock(c);
		return -EBUSY;
	}
	/* Iterate all entries, not just an LRU list: invalidated entries pinned
	 * by readers are still live and must keep the cache alive. */
	TAILQ_FOREACH (e, &c->all, all) {
		if (e->refs != 0) {
			cache_unlock(c);
			return -EBUSY;
		}
	}
	while ((e = TAILQ_FIRST(&c->all)) != NULL) {
		if (e->indexed) {
			unindex(c, e);
		} else {
			TAILQ_REMOVE(&c->retired, e, lru);
			free_entry(c, e);
		}
	}
	cache_unlock(c);
	pthread_mutex_destroy(&c->lock);
	free(c);
	return 0;
}

void
readcache_trace_enable(struct readcache *c, bool enabled)
{
	/* Construction-time option, never toggled while readers are active. */
	c->trace_enabled = enabled;
}

enum readcache_result
readcache_acquire(struct readcache *c, uint64_t offset, uint64_t length, struct readcache_token *t)
{
	return readcache_acquire_iobuf(c, offset, length, t, NULL);
}

enum readcache_result
readcache_acquire_iobuf(struct readcache *c, uint64_t offset, uint64_t length,
			struct readcache_token *t, struct spdk_iobuf_exchange *exchange)
{
	struct readcache_entry *e;
	enum readcache_result result;
	unsigned int i, b;
	uint64_t start, examined = 0;
	bool allocation_failed;

	t->entry = NULL;
	memset(&t->fill_trace, 0, sizeof(t->fill_trace));
	t->next = NULL;
	t->success = false;
	t->shared = false;
	t->data_offset = 0;
	t->length = length;
	atomic_init(&t->ready, false);
	cache_lock(c);
	c->stats.read_requests++;
	c->stats.read_bytes += length;
	c->stats.size_hist[size_hist_bucket(length)]++;
	if (length == 0 || length - 1 > UINT64_MAX - offset) {
		c->stats.bypass_invalid++;
		goto bypass;
	}
	if (!c->stats.enabled) {
		c->stats.bypass_disabled++;
		goto bypass;
	}
	if (length > c->stats.max_io_bytes) {
		c->stats.bypass_oversize++;
		goto bypass;
	}
	if (mutating(c, offset, length)) {
		c->stats.bypass_mutation++;
		goto bypass;
	}
	/* Any containing entry has at most max_io_bytes and starts in this address
	 * bucket or the preceding one. This also merges subreads of a loading read. */
	start = profile_now();
	for (i = 0; i < 2; i++) {
		b = (bucket(c, offset) + READCACHE_BUCKETS - i) % READCACHE_BUCKETS;
		for (e = c->buckets[b]; e != NULL; e = e->hash_next) {
			examined++;
			if (e->offset <= offset && offset - e->offset <= e->length &&
			    length <= e->length - (offset - e->offset)) {
				profile_record(READCACHE_P_LOOKUP, start, examined);
				e->refs++;
				e->hits++;
				t->entry = e;
				t->fill_trace = e->fill_trace;
				t->data_offset = offset - e->offset;
				touch(c, e);
				if (e->loading) {
					t->next = e->waiters;
					e->waiters = t;
					e->waiter_count++;
					if (e->waiter_count > c->stats.max_waiters) {
						c->stats.max_waiters = e->waiter_count;
					}
					c->stats.coalesced++;
					c->stats.coalesced_bytes += length;
					result = READCACHE_WAIT;
				} else {
					t->success = true;
					atomic_store_explicit(&t->ready, true,
							      memory_order_release);
					c->stats.hits++;
					c->stats.hit_bytes += length;
					result = READCACHE_HIT;
				}
				cache_unlock(c);
				return result;
			}
		}
	}
	profile_record(READCACHE_P_LOOKUP, start, examined);
	e = allocate_entry(c, offset, length, &allocation_failed, exchange, NULL);
	if (e == NULL) {
		if (allocation_failed) {
			c->stats.bypass_alloc++;
		} else {
			c->stats.bypass_budget++;
		}
		goto bypass;
	}
	e->refs = 1;
	if (c->trace_enabled) {
		e->fill_trace = (struct readcache_fill_trace){
			.id = ++c->next_fill_id, .offset = offset, .length = length,
			.created_ns = readcache_profile_now_ns(),
		};
	}
	t->entry = e;
	t->fill_trace = e->fill_trace;
	c->stats.miss_leaders++;
	c->stats.miss_bytes += length;
	cache_unlock(c);
	return READCACHE_MISS;
bypass:
	c->stats.bypasses++;
	c->stats.bypass_bytes += length;
	cache_unlock(c);
	return READCACHE_BYPASS;
}

bool
readcache_token_ready(struct readcache_token *t)
{
	return atomic_load_explicit(&t->ready, memory_order_acquire);
}

static bool
copy_iov(void *data, uint64_t length, const struct iovec *iov, int iovcnt, bool to_iov)
{
	uint64_t copied = 0;
	int i;

	for (i = 0; i < iovcnt && copied < length; i++) {
		size_t n = iov[i].iov_len < length - copied ? iov[i].iov_len : length - copied;

		if (n != 0 && iov[i].iov_base == NULL) {
			return false;
		}
		if (n != 0) {
			if (to_iov) {
				memcpy(iov[i].iov_base, (char *)data + copied, n);
			} else {
				memcpy((char *)data + copied, iov[i].iov_base, n);
			}
		}
		copied += n;
	}
	return copied == length;
}

bool
readcache_copy(struct readcache_token *t, struct iovec *iov, int iovcnt)
{
	uint64_t start = profile_now();
	bool ok = readcache_token_ready(t) && t->success &&
		  copy_iov((char *)t->entry->lease->data + t->data_offset, t->length, iov, iovcnt, true);
	profile_record(READCACHE_P_HIT_COPY, start, t->length);
	return ok;
}

bool
readcache_share(struct readcache_token *t, struct spdk_iobuf_exchange *x)
{
	if (!x || !readcache_token_ready(t) || !t->success) {
		return false;
	}
	spdk_iobuf_lease_ref(t->entry->lease);
	x->lease = t->entry->lease;
	x->dma_source = (char *)x->lease->data + t->data_offset;
	t->shared = true;
	return true;
}

void
readcache_fill(struct readcache *c, struct readcache_token *leader, const struct iovec *iov,
	       int iovcnt, bool success)
{
	readcache_fill_iobuf(c, leader, iov, iovcnt, success, NULL);
}

void
readcache_fill_iobuf(struct readcache *c, struct readcache_token *leader, const struct iovec *iov,
		     int iovcnt, bool success, struct spdk_iobuf_exchange *exchange)
{
	struct readcache_entry *e = leader->entry;
	struct readcache_token *t, *next;

	/* Only the miss leader writes this storage. It is pinned and not visible to
	 * cache hits until publication; invalidation cannot free a pinned entry. */
	if (success && exchange) {
		spdk_iobuf_exchange_take(exchange, e->lease);
	} else if (success) {
		uint64_t start = profile_now();
		success = copy_iov(e->lease->data, e->length, iov, iovcnt, false);
		profile_record(READCACHE_P_FILL_COPY, start, e->length);
	}
	cache_lock(c);
	assert(e->loading);
	e->loading = false;
	if (e->fill_trace.id) {
		e->fill_trace.ready_ns = readcache_profile_now_ns();
	}
	e->fill_trace.waiters = e->waiter_count;
	e->waiter_count = 0;
	if (success) {
		c->stats.read_fills++;
		c->stats.direct_fills += exchange != NULL;
	} else {
		c->stats.fill_errors++;
		unindex(c, e);
	}
	t = e->waiters;
	e->waiters = NULL;
	for (; t != NULL; t = next) {
		next = t->next;
		t->next = NULL;
		t->success = success;
		t->fill_trace = e->fill_trace;
		atomic_store_explicit(&t->ready, true, memory_order_release);
	}
	leader->fill_trace = e->fill_trace;
	leader->success = success;
	atomic_store_explicit(&leader->ready, true, memory_order_release);
	cache_unlock(c);
}

void
readcache_release(struct readcache *c, struct readcache_token *t)
{
	struct readcache_entry *e = t->entry;

	if (e == NULL) {
		return;
	}
	cache_lock(c);
	assert(e->refs != 0 && readcache_token_ready(t));
	e->refs--;
	c->stats.direct_hits += t->shared;
	t->entry = NULL;
	if (e->refs == 0 && !e->indexed) {
		retire_entry(c, e);
	}
	cache_unlock(c);
}

static void
invalidate(struct readcache *c, uint64_t offset, uint64_t length)
{
	struct readcache_entry *e, *next;
	uint64_t first, last, span;
	unsigned int b, i;
	uint64_t start = profile_now(), examined = 0;

	if (length == 0) {
		return;
	}
	first = offset / c->stats.max_io_bytes;
	if (first != 0) {
		first--; /* A cached request may start in the preceding bucket. */
	}
	last = (length - 1 > UINT64_MAX - offset ? UINT64_MAX : offset + length - 1) /
	       c->stats.max_io_bytes;
	span = last - first + 1;
	if (span > READCACHE_BUCKETS) {
		span = READCACHE_BUCKETS;
	}
	for (i = 0; i < span; i++) {
		b = (first + i) % READCACHE_BUCKETS;
		for (e = c->buckets[b]; e != NULL; e = next) {
			next = e->hash_next;
			examined++;
			if (overlap(offset, length, e->offset, e->length)) {
				c->stats.invalidations++;
				unindex(c, e);
			}
		}
	}
	profile_record(READCACHE_P_INVALIDATE, start, examined);
}

void
readcache_begin_mutation(struct readcache *c, uint64_t offset, uint64_t length,
			 struct readcache_mutation *m)
{
	struct readcache_mutation *other;
	uint64_t start, examined = 0;

	m->offset = offset;
	m->length = length;
	m->conflicted = false;
	cache_lock(c);
	m->generation = c->stats.generation;
	invalidate(c, offset, length);
	start = profile_now();
	TAILQ_FOREACH (other, &c->mutations, link) {
		examined++;
		if (overlap(offset, length, other->offset, other->length)) {
			other->conflicted = m->conflicted = true;
		}
	}
	profile_record(READCACHE_P_MUTATION_SCAN, start, examined);
	TAILQ_INSERT_TAIL(&c->mutations, m, link);
	c->stats.active_mutations++;
	cache_unlock(c);
}

void
readcache_end_mutation(struct readcache *c, struct readcache_mutation *m, const struct iovec *iov,
		       int iovcnt, bool warm)
{
	readcache_end_mutation_iobuf(c, m, iov, iovcnt, warm, NULL, NULL);
}

void
readcache_end_mutation_iobuf(struct readcache *c, struct readcache_mutation *m,
			     const struct iovec *iov, int iovcnt, bool warm,
			     struct spdk_iobuf_exchange *exchange, struct spdk_iobuf_lease *committed)
{
	struct readcache_entry *e;
	bool allocation_failed;

	cache_lock(c);
	TAILQ_REMOVE(&c->mutations, m, link);
	c->stats.active_mutations--;
	/* Overlapping writes may complete out of media order. Never infer the
	 * winning value from completion order, even after the other write finished. */
	if (warm && c->stats.enabled && m->generation == c->stats.generation && !m->conflicted &&
	    m->length != 0 && m->length <= c->stats.max_io_bytes) {
		e = allocate_entry(c, m->offset, m->length, &allocation_failed, exchange, committed);
		if (e != NULL) {
			uint64_t start = profile_now();
			bool copied = true;

			if (exchange) {
				spdk_iobuf_exchange_take(exchange, e->lease);
			} else if (!committed) {
				copied = copy_iov(e->lease->data, e->length, iov, iovcnt, false);
				profile_record(READCACHE_P_WARM_COPY, start, e->length);
			}
			c->stats.direct_warms += exchange != NULL || committed != NULL;
			if (copied) {
				e->loading = false;
				c->stats.write_fills++;
			} else {
				unindex(c, e);
			}
		}
	}
	cache_unlock(c);
}

void
readcache_get_stats(struct readcache *c, struct readcache_stats *stats)
{
	struct readcache_entry *e;
	struct readcache_profile *p;

	cache_lock(c);
	reap_retired(c);
	*stats = c->stats;
	stats->profiling = c->retired_profile;
	for (p = c->profiles; p; p = p->next) {
		stats->profiling.active_channels++;
		profile_merge(&stats->profiling, p);
	}
	stats->policy = (uint8_t)c->policy;
	stats->protected_pct = (uint8_t)c->protected_pct;
	stats->protected_bytes = c->protected_bytes;
	TAILQ_FOREACH (e, &c->all, all) {
		if (!entry_reclaimable(e)) {
			stats->pinned_bytes += charge(e);
			stats->pinned_entries++;
		}
		if (e->loading) {
			stats->loading_entries++;
			stats->inflight_bytes += charge(e);
		}
		stats->ready_entries += e->indexed && !e->loading;
		if (e->indexed) {
			stats->protected_entries += e->in_protected;
			stats->probation_entries += !e->in_protected;
		}
	}
	cache_unlock(c);
}

int
readcache_configure(struct readcache *c, const struct readcache_options *options)
{
	struct readcache_entry *e;
	uint64_t evictable = 0;

	cache_lock(c);
	/* Validate everything before mutating state: a mixed request must be
	 * all-or-nothing, including the new policy fields. */
	if ((options->has_policy && options->policy != READCACHE_POLICY_LRU &&
	     options->policy != READCACHE_POLICY_SLRU) ||
	    (options->has_protected_pct && options->protected_pct > 100)) {
		cache_unlock(c);
		return -EINVAL;
	}
	if (options->has_capacity) {
		reap_retired(c);
		if (options->capacity_bytes < cache_fixed_charge() + sizeof(*e) + 1) {
			cache_unlock(c);
			return -EINVAL;
		}
		TAILQ_FOREACH (e, &c->all, all) {
			if (e->indexed && entry_reclaimable(e)) {
				evictable += charge(e);
			}
		}
		if (c->stats.allocated_bytes - evictable > options->capacity_bytes) {
			cache_unlock(c);
			return -EBUSY;
		}
	}
	if (options->clear || (options->has_enabled && !options->enabled)) {
		invalidate(c, 0, UINT64_MAX);
	}
	if (options->clear || (options->has_enabled && options->enabled != c->stats.enabled)) {
		c->stats.generation++;
	}
	if (options->has_enabled) {
		c->stats.enabled = options->enabled;
	}
	if (options->has_capacity) {
		while (c->stats.allocated_bytes > options->capacity_bytes) {
			e = evict_victim(c, 0);
			assert(e != NULL);
			c->stats.evictions++;
			unindex(c, e);
		}
		c->stats.capacity_bytes = options->capacity_bytes;
	}
	if (options->has_policy) {
		if (options->policy == READCACHE_POLICY_LRU) {
			/* Collapse the two segments into one LRU, newest last. */
			while ((e = TAILQ_FIRST(&c->protected)) != NULL) {
				TAILQ_REMOVE(&c->protected, e, lru);
				TAILQ_INSERT_TAIL(&c->probation, e, lru);
				e->in_protected = false;
			}
			c->protected_bytes = 0;
		}
		c->policy = options->policy;
	}
	if (options->has_protected_pct) {
		c->protected_pct = options->protected_pct;
	}
	if (options->has_capacity || options->has_policy || options->has_protected_pct) {
		c->protected_limit = protected_limit(c->stats.capacity_bytes, c->protected_pct);
		if (c->policy == READCACHE_POLICY_SLRU) {
			trim_protected(c);
		}
	}
	if (options->reset_stats) {
		struct readcache_stats old = c->stats;

		memset(&c->stats, 0, sizeof(c->stats));
		c->stats.allocated_bytes = c->stats.peak_bytes = old.allocated_bytes;
		c->stats.entries = old.entries;
		c->stats.active_mutations = old.active_mutations;
		c->stats.capacity_bytes = old.capacity_bytes;
		c->stats.max_io_bytes = old.max_io_bytes;
		c->stats.enabled = old.enabled;
		c->stats.generation = old.generation;
		c->stats.stats_epoch = old.stats_epoch + 1;
	}
	cache_unlock(c);
	return 0;
}

void
readcache_record_external_bypass(struct readcache *c, uint64_t length)
{
	cache_lock(c);
	c->stats.read_requests++;
	c->stats.read_bytes += length;
	c->stats.size_hist[size_hist_bucket(length)]++;
	c->stats.bypasses++;
	c->stats.bypass_bytes += length;
	c->stats.bypass_external++;
	cache_unlock(c);
}

void
readcache_record_io_error(struct readcache *c)
{
	cache_lock(c);
	c->stats.io_errors++;
	cache_unlock(c);
}
