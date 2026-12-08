/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef SPDK_INTERNAL_IOBUF_LEASE_H
#define SPDK_INTERNAL_IOBUF_LEASE_H

#include <stdint.h>
#include <stdbool.h>
#include <sys/uio.h>

struct spdk_iobuf_lease {
	void *data;
	uint64_t capacity;
	uint32_t refs;
	uint32_t node;
};

/* A single whole, transport-owned iobuf. The bdev may supply a pinned DMA
 * source, or exchange a received WRITE buffer for an equivalent free slot. */
struct spdk_iobuf_exchange {
	struct iovec original;
	struct spdk_iobuf_lease *lease;
	void *dma_source;
	void *replacement;
	/* Optional, per-request READ diagnostics. The transport owns this exchange
	 * until the bdev completion. A NULL path means no wrapper decision observed. */
	bool trace_read;
	const char *read_path;
	const char *read_cache_name;
	uint64_t read_start_tick;
	uint64_t read_elapsed_ticks;
	uint64_t read_fill_id, read_fill_created_ns, read_fill_ready_ns;
	uint64_t read_wait_observed_ns, read_copy_done_ns;
};

uint64_t spdk_iobuf_lease_capacity(uint64_t len);
struct spdk_iobuf_lease *spdk_iobuf_lease_get(uint64_t len, void *same_node_as);
void spdk_iobuf_lease_put(struct spdk_iobuf_lease *lease);

static inline void
spdk_iobuf_lease_ref(struct spdk_iobuf_lease *lease)
{
	__atomic_fetch_add(&lease->refs, 1, __ATOMIC_RELAXED);
}

/* Caller owns both whole slots, of identical size class and NUMA pool.
 * Keep the original iov valid until transport cleanup, which returns the
 * replacement through the normal PG path (including its waiting requests). */
static inline void
spdk_iobuf_exchange_take(struct spdk_iobuf_exchange *x, struct spdk_iobuf_lease *lease)
{
	x->replacement = lease->data;
	lease->data = x->original.iov_base;
	spdk_iobuf_lease_ref(lease);
	x->lease = lease;
}

static inline void
spdk_iobuf_exchange_finish(struct spdk_iobuf_exchange *x, struct iovec *iov)
{
	if (x->replacement) {
		iov->iov_base = x->replacement;
	}
	spdk_iobuf_lease_put(x->lease);
	*x = (struct spdk_iobuf_exchange){0};
}

#endif
