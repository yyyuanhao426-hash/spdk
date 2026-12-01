/* SPDX-License-Identifier: BSD-3-Clause */
#include "spdk_internal/iobuf_lease.h"
#include <stdlib.h>
#include <errno.h>

bool fail_lease;
unsigned int live_leases;

uint64_t
spdk_iobuf_lease_capacity(uint64_t len)
{
	return len;
}

struct spdk_iobuf_lease *
spdk_iobuf_lease_get(uint64_t len, void *hint)
{
	struct spdk_iobuf_lease *lease = malloc(sizeof(*lease));

	if (!lease || fail_lease || posix_memalign(&lease->data, 4096, len)) {
		errno = ENOMEM;
		fail_lease = false;
		free(lease);
		return NULL;
	}
	lease->refs = 1;
	lease->capacity = len;
	__atomic_fetch_add(&live_leases, 1, __ATOMIC_RELAXED);
	return lease;
}

void
spdk_iobuf_lease_put(struct spdk_iobuf_lease *lease)
{
	if (lease && __atomic_sub_fetch(&lease->refs, 1, __ATOMIC_ACQ_REL) == 0) {
		free(lease->data);
		free(lease);
		__atomic_fetch_sub(&live_leases, 1, __ATOMIC_RELAXED);
	}
}
