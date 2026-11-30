/* SPDX-License-Identifier: BSD-3-Clause */
#include "readcache.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define READCACHE_BUCKETS 1024
/* A lookup count of two is enough to tell a fan-out range from a one-hit
 * wonder: the miss leader is not a lookup, and coalesced followers and hits
 * are.  Single-reader traffic never reaches the threshold. */
#define READCACHE_PROMOTE_HITS 2

struct readcache_entry {
	uint64_t offset, length;
	unsigned int refs;
	unsigned int hits;
	unsigned int waiter_count;
	bool indexed, loading, in_protected;
	void *data;
	struct readcache_entry *hash_next;
	struct readcache_token *waiters;
	TAILQ_ENTRY(readcache_entry) lru;
	TAILQ_ENTRY(readcache_entry) all;
};

/* Named head type so the two segment lists share one pointer type. */
TAILQ_HEAD(readcache_entry_list, readcache_entry);

struct readcache {
	pthread_mutex_t lock;
	struct readcache_entry *buckets[READCACHE_BUCKETS];
	/* Eviction order: probation first, protected only when probation has no
	 * reclaimable entry.  With the LRU policy every entry stays on
	 * probation, so the two lists behave exactly like the original single
	 * LRU and all existing A/B baselines remain comparable. */
	struct readcache_entry_list probation;
	struct readcache_entry_list protected;
	struct readcache_entry_list all;
	TAILQ_HEAD(, readcache_mutation) mutations;
	struct readcache_stats stats;
	enum readcache_policy policy;
	unsigned int protected_pct;
	uint64_t protected_limit;
	uint64_t protected_bytes;
};

static uint64_t
charge(struct readcache_entry *e)
{
	return sizeof(*e) + e->length;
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

	TAILQ_FOREACH (m, &c->mutations, link) {
		if (overlap(offset, length, m->offset, m->length)) {
			return true;
		}
	}
	return false;
}

static void
free_entry(struct readcache *c, struct readcache_entry *e)
{
	assert(!e->indexed && !e->refs && !e->waiters && !e->in_protected);
	c->stats.allocated_bytes -= charge(e);
	c->stats.entries--;
	TAILQ_REMOVE(&c->all, e, all);
	free(e->data);
	free(e);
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
		free_entry(c, e);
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
evict_victim(struct readcache *c)
{
	struct readcache_entry *e;

	TAILQ_FOREACH (e, &c->probation, lru) {
		if (e->refs == 0) {
			return e;
		}
	}
	TAILQ_FOREACH (e, &c->protected, lru) {
		if (e->refs == 0) {
			return e;
		}
	}
	return NULL;
}

static struct readcache_entry *
allocate_entry(struct readcache *c, uint64_t offset, uint64_t length, bool *allocation_failed)
{
	struct readcache_entry *e, *victim;
	uint64_t need = sizeof(*e) + length;
	unsigned int b;

	*allocation_failed = false;

	if (need > c->stats.capacity_bytes - sizeof(*c)) {
		return NULL;
	}
	while (need > c->stats.capacity_bytes - c->stats.allocated_bytes) {
		victim = evict_victim(c);
		if (victim == NULL) {
			return NULL;
		}
		c->stats.evictions++;
		unindex(c, victim);
	}
	e = calloc(1, sizeof(*e));
	if (e == NULL) {
		*allocation_failed = true;
		return NULL;
	}
	e->data = malloc(length);
	if (e->data == NULL) {
		*allocation_failed = true;
		free(e);
		return NULL;
	}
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
	    capacity_bytes < sizeof(*c) + sizeof(struct readcache_entry) + 1) {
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
	TAILQ_INIT(&c->mutations);
	c->policy = READCACHE_POLICY_LRU;
	c->protected_pct = 50;
	c->stats.capacity_bytes = capacity_bytes;
	c->stats.enabled = true;
	c->stats.generation = 1;
	c->stats.stats_epoch = 1;
	c->stats.max_io_bytes = max_io_bytes;
	c->stats.allocated_bytes = c->stats.peak_bytes = sizeof(*c);
	c->protected_limit = protected_limit(capacity_bytes, c->protected_pct);
	return c;
}

int
readcache_destroy(struct readcache *c)
{
	struct readcache_entry *e;

	pthread_mutex_lock(&c->lock);
	if (!TAILQ_EMPTY(&c->mutations)) {
		pthread_mutex_unlock(&c->lock);
		return -EBUSY;
	}
	/* Iterate all entries, not just an LRU list: invalidated entries pinned
	 * by readers are still live and must keep the cache alive. */
	TAILQ_FOREACH (e, &c->all, all) {
		if (e->refs != 0) {
			pthread_mutex_unlock(&c->lock);
			return -EBUSY;
		}
	}
	while ((e = TAILQ_FIRST(&c->all)) != NULL) {
		assert(e->indexed);
		unindex(c, e);
	}
	pthread_mutex_unlock(&c->lock);
	pthread_mutex_destroy(&c->lock);
	free(c);
	return 0;
}

enum readcache_result
readcache_acquire(struct readcache *c, uint64_t offset, uint64_t length, struct readcache_token *t)
{
	struct readcache_entry *e;
	enum readcache_result result;
	unsigned int i, b;
	bool allocation_failed;

	t->entry = NULL;
	t->next = NULL;
	t->success = false;
	t->data_offset = 0;
	t->length = length;
	atomic_init(&t->ready, false);
	pthread_mutex_lock(&c->lock);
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
	for (i = 0; i < 2; i++) {
		b = (bucket(c, offset) + READCACHE_BUCKETS - i) % READCACHE_BUCKETS;
		for (e = c->buckets[b]; e != NULL; e = e->hash_next) {
			if (e->offset <= offset && offset - e->offset <= e->length &&
			    length <= e->length - (offset - e->offset)) {
				e->refs++;
				e->hits++;
				t->entry = e;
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
				pthread_mutex_unlock(&c->lock);
				return result;
			}
		}
	}
	e = allocate_entry(c, offset, length, &allocation_failed);
	if (e == NULL) {
		if (allocation_failed) {
			c->stats.bypass_alloc++;
		} else {
			c->stats.bypass_budget++;
		}
		goto bypass;
	}
	e->refs = 1;
	t->entry = e;
	c->stats.miss_leaders++;
	c->stats.miss_bytes += length;
	pthread_mutex_unlock(&c->lock);
	return READCACHE_MISS;
bypass:
	c->stats.bypasses++;
	c->stats.bypass_bytes += length;
	pthread_mutex_unlock(&c->lock);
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
	return readcache_token_ready(t) && t->success &&
	       copy_iov((char *)t->entry->data + t->data_offset, t->length, iov, iovcnt, true);
}

void
readcache_fill(struct readcache *c, struct readcache_token *leader, const struct iovec *iov,
	       int iovcnt, bool success)
{
	struct readcache_entry *e = leader->entry;
	struct readcache_token *t, *next;

	/* Only the miss leader writes this storage. It is pinned and not visible to
	 * cache hits until publication; invalidation cannot free a pinned entry. */
	if (success) {
		success = copy_iov(e->data, e->length, iov, iovcnt, false);
	}
	pthread_mutex_lock(&c->lock);
	assert(e->loading);
	e->loading = false;
	e->waiter_count = 0;
	if (success) {
		c->stats.read_fills++;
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
		atomic_store_explicit(&t->ready, true, memory_order_release);
	}
	leader->success = success;
	atomic_store_explicit(&leader->ready, true, memory_order_release);
	pthread_mutex_unlock(&c->lock);
}

void
readcache_release(struct readcache *c, struct readcache_token *t)
{
	struct readcache_entry *e = t->entry;

	if (e == NULL) {
		return;
	}
	pthread_mutex_lock(&c->lock);
	assert(e->refs != 0 && readcache_token_ready(t));
	e->refs--;
	t->entry = NULL;
	if (e->refs == 0 && !e->indexed) {
		free_entry(c, e);
	}
	pthread_mutex_unlock(&c->lock);
}

static void
invalidate(struct readcache *c, uint64_t offset, uint64_t length)
{
	struct readcache_entry *e, *next;
	uint64_t first, last, span;
	unsigned int b, i;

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
			if (overlap(offset, length, e->offset, e->length)) {
				c->stats.invalidations++;
				unindex(c, e);
			}
		}
	}
}

void
readcache_begin_mutation(struct readcache *c, uint64_t offset, uint64_t length,
			 struct readcache_mutation *m)
{
	struct readcache_mutation *other;

	m->offset = offset;
	m->length = length;
	m->conflicted = false;
	pthread_mutex_lock(&c->lock);
	m->generation = c->stats.generation;
	invalidate(c, offset, length);
	TAILQ_FOREACH (other, &c->mutations, link) {
		if (overlap(offset, length, other->offset, other->length)) {
			other->conflicted = m->conflicted = true;
		}
	}
	TAILQ_INSERT_TAIL(&c->mutations, m, link);
	c->stats.active_mutations++;
	pthread_mutex_unlock(&c->lock);
}

void
readcache_end_mutation(struct readcache *c, struct readcache_mutation *m, const struct iovec *iov,
		       int iovcnt, bool warm)
{
	struct readcache_entry *e;
	bool allocation_failed;

	pthread_mutex_lock(&c->lock);
	TAILQ_REMOVE(&c->mutations, m, link);
	c->stats.active_mutations--;
	/* Overlapping writes may complete out of media order. Never infer the
	 * winning value from completion order, even after the other write finished. */
	if (warm && c->stats.enabled && m->generation == c->stats.generation && !m->conflicted &&
	    m->length != 0 && m->length <= c->stats.max_io_bytes) {
		e = allocate_entry(c, m->offset, m->length, &allocation_failed);
		if (e != NULL) {
			if (copy_iov(e->data, e->length, iov, iovcnt, false)) {
				e->loading = false;
				c->stats.write_fills++;
			} else {
				unindex(c, e);
			}
		}
	}
	pthread_mutex_unlock(&c->lock);
}

void
readcache_get_stats(struct readcache *c, struct readcache_stats *stats)
{
	struct readcache_entry *e;

	pthread_mutex_lock(&c->lock);
	*stats = c->stats;
	stats->policy = (uint8_t)c->policy;
	stats->protected_pct = (uint8_t)c->protected_pct;
	stats->protected_bytes = c->protected_bytes;
	TAILQ_FOREACH (e, &c->all, all) {
		if (e->refs != 0) {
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
	pthread_mutex_unlock(&c->lock);
}

int
readcache_configure(struct readcache *c, const struct readcache_options *options)
{
	struct readcache_entry *e;
	uint64_t evictable = 0;

	pthread_mutex_lock(&c->lock);
	/* Validate everything before mutating state: a mixed request must be
	 * all-or-nothing, including the new policy fields. */
	if ((options->has_policy && options->policy != READCACHE_POLICY_LRU &&
	     options->policy != READCACHE_POLICY_SLRU) ||
	    (options->has_protected_pct && options->protected_pct > 100)) {
		pthread_mutex_unlock(&c->lock);
		return -EINVAL;
	}
	if (options->has_capacity) {
		if (options->capacity_bytes < sizeof(*c) + sizeof(*e) + 1) {
			pthread_mutex_unlock(&c->lock);
			return -EINVAL;
		}
		TAILQ_FOREACH (e, &c->all, all) {
			if (e->refs == 0) {
				evictable += charge(e);
			}
		}
		if (c->stats.allocated_bytes - evictable > options->capacity_bytes) {
			pthread_mutex_unlock(&c->lock);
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
			e = evict_victim(c);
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
	pthread_mutex_unlock(&c->lock);
	return 0;
}

void
readcache_record_external_bypass(struct readcache *c, uint64_t length)
{
	pthread_mutex_lock(&c->lock);
	c->stats.read_requests++;
	c->stats.read_bytes += length;
	c->stats.size_hist[size_hist_bucket(length)]++;
	c->stats.bypasses++;
	c->stats.bypass_bytes += length;
	c->stats.bypass_external++;
	pthread_mutex_unlock(&c->lock);
}

void
readcache_record_io_error(struct readcache *c)
{
	pthread_mutex_lock(&c->lock);
	c->stats.io_errors++;
	pthread_mutex_unlock(&c->lock);
}
