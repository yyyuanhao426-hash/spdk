/* SPDX-License-Identifier: BSD-3-Clause */
/* Run the production lease allocator with two independent MP/MC ring fixtures. */
#include "../../lib/thread/iobuf.c"

struct spdk_ring {
	void *slots[16];
	size_t count;
};

size_t
spdk_ring_count(struct spdk_ring *ring)
{
	return ring->count;
}

size_t
spdk_ring_dequeue(struct spdk_ring *ring, void **objs, size_t count)
{
	assert(count == 1);
	if (!ring->count) {
		return 0;
	}
	*objs = ring->slots[--ring->count];
	return 1;
}

size_t
spdk_ring_enqueue(struct spdk_ring *ring, void **objs, size_t count, size_t *unused)
{
	assert(count == 1 && ring->count < SPDK_COUNTOF(ring->slots));
	ring->slots[ring->count++] = *objs;
	return 1;
}

int32_t
spdk_env_get_first_numa_id(void)
{
	return 0;
}

int32_t
spdk_mem_get_numa_id(const void *p, uint64_t *size)
{
	return p ? 0 : -1;
}

int
main(void)
{
	struct spdk_ring small = {}, large = {};
	struct spdk_iobuf_lease *leases[4], *tiny;
	char addr[32];
	struct spdk_iobuf_exchange x = {};
	struct iovec original;

	for (size_t i = 0; i < 16; i++) {
		small.slots[small.count++] = &addr[i];
		large.slots[large.count++] = &addr[16 + i];
	}
	g_iobuf.opts.small_pool_count = g_iobuf.opts.large_pool_count = 16;
	g_iobuf.node[0].small_pool = &small;
	g_iobuf.node[0].large_pool = &large;
	g_iobuf.opts.enable_numa = true;
	g_iobuf_is_initialized = true;

	assert(!spdk_iobuf_lease_get(0, NULL));
	assert(!spdk_iobuf_lease_get(g_iobuf.opts.large_bufsize + 1, NULL));
	uint64_t len = g_iobuf.opts.small_bufsize + 1;
	for (size_t i = 0; i < 4; i++) {
		leases[i] = spdk_iobuf_lease_get(len, NULL);
		assert(leases[i] && leases[i]->capacity == g_iobuf.opts.large_bufsize);
	}
	assert(!spdk_iobuf_lease_get(len, NULL) && large.count == 12);
	tiny = spdk_iobuf_lease_get(1, NULL);
	assert(tiny && tiny->capacity == g_iobuf.opts.small_bufsize && small.count == 15);
	assert(spdk_ring_dequeue(&large, &original.iov_base, 1));
	original.iov_len = len;
	x.original = original;
	spdk_iobuf_exchange_take(&x, leases[0]);
	assert(leases[0]->data == original.iov_base);
	spdk_iobuf_exchange_finish(&x, &original);
	assert(original.iov_base != leases[0]->data);
	assert(spdk_ring_enqueue(&large, &original.iov_base, 1, NULL));
	for (size_t i = 0; i < 4; i++) {
		spdk_iobuf_lease_put(leases[i]);
	}
	spdk_iobuf_lease_put(tiny);
	assert(small.count == 16 && large.count == 16);
	assert(!g_iobuf.node[0].leased[0] && !g_iobuf.node[0].leased[1]);
	puts("PASS real iobuf lease allocation, per-class reserve, whole-slot exchange and final return");
	return 0;
}
