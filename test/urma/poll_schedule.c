/* SPDX-License-Identifier: BSD-3-Clause */
/* Exercise the real target scheduler with deterministic provider and clock stubs. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/queue.h>
#ifndef TAILQ_FOREACH_SAFE
#define TAILQ_FOREACH_SAFE(v, h, f, n)                                                             \
	for ((v) = TAILQ_FIRST(h); (v) && ((n) = TAILQ_NEXT(v, f), 1); (v) = (n))
#endif
#define SPDK_CONTAINEROF(p, t, m) ((t *)((char *)(p) - __builtin_offsetof(t, m)))
#define SPDK_COUNTOF(a) (sizeof(a) / sizeof((a)[0]))
#define spdk_max(a, b) ((a) > (b) ? (a) : (b))
#define spdk_min(a, b) ((a) < (b) ? (a) : (b))
#define SPDK_POLLER_IDLE 0
#define SPDK_POLLER_BUSY 1
#define SPDK_URMA_CAPSULE_TRANSPORT_URMA 1
#define SPDK_URMA_CAPSULE_TRANSPORT_TCP 0
#define NVMF_URMA_HS_SEND_RSP 1
#define NVMF_URMA_CAPSULE_BATCH 64
#define NVMF_URMA_CONTROL_QPAIR_BUDGET 64
#define NVMF_URMA_RETRY_QPAIR_BUDGET 8
#define NVMF_URMA_RETRY_REQ_BUDGET 8
#define SPDK_ERRLOG(...) ((void)0)
struct spdk_nvmf_transport {
	int unused;
};
struct spdk_nvmf_transport_poll_group {
	struct spdk_nvmf_transport *transport;
};
struct spdk_nvmf_qpair {
	unsigned qid;
};
struct nvmf_urma_qpair;
struct nvmf_urma_req {
	struct {
		struct spdk_nvmf_qpair *qpair;
	} req;
	int state;
	TAILQ_ENTRY(nvmf_urma_req) link;
};
#define NVMF_URMA_REQ_WAIT_TX 1
#define NVMF_URMA_REQ_EXECUTING 2
struct spdk_urma_lifetime {
	bool closing;
};
struct nvmf_urma_qpair {
	struct spdk_nvmf_qpair qpair;
	struct nvmf_urma_poll_group *group;
	unsigned pending_responses;
	bool group_linked, retry_queued, alive;
	TAILQ_ENTRY(nvmf_urma_qpair) link, retry_link;
	TAILQ_HEAD(, nvmf_urma_req) working_reqs;
	struct spdk_urma_lifetime lifetime;
	int capsule_transport, hs_state, socket_result, handshake_result;
	uint64_t hs_deadline_tsc;
	void *hs_local_data;
};
struct nvmf_urma_poll_group {
	void *recv_probes;
	struct spdk_nvmf_transport_poll_group group;
	TAILQ_HEAD(, nvmf_urma_qpair) qpairs;
	TAILQ_HEAD(, nvmf_urma_qpair) retry_qpairs;
	unsigned worker_index, qpair_count, retry_qpair_count;
};
struct spdk_urma_device {
	unsigned send_jfc_count, recv_jfc_count;
};
struct nvmf_urma_transport {
	struct spdk_nvmf_transport transport;
	struct spdk_urma_device *device;
	unsigned worker_count;
	struct {
		int capsule_transport;
	} urma_opts;
};
struct spdk_urma_completion_timing {
	struct {
		uint64_t start_tick, end_tick, previous_end_tick;
		bool busy;
	} poll;
	unsigned jfc_index, batch_count, poll_pg, poll_core;
	uint64_t poll_thread;
};
struct urma_push_poll_record {
	uint64_t start, end, previous, device, jfc, pg, core, thread;
	int count;
};
typedef struct {
	int value;
} urma_cr_t;
static unsigned socket_checks, retry_attempts, completed, recv_calls, disconnects;
static uint64_t now_ticks;
static bool retry_blocked;
static int send_batch, recv_batch;
static struct nvmf_urma_qpair *nvmf_urma_qpair(struct spdk_nvmf_qpair *q)
{
	return (void *)q;
}
static bool spdk_urma_lifetime_is_closing(struct spdk_urma_lifetime *l)
{
	return l->closing;
}
static bool urma_push_profile_enabled(void)
{
	return false;
}
#define urma_push_profile_poll(...) false
#define urma_push_profile_poll_record(...) ((void)0)
static uint64_t spdk_get_ticks(void)
{
	return now_ticks;
}
static unsigned spdk_env_get_current_core(void)
{
	return 0;
}
static void *spdk_get_thread(void)
{
	return NULL;
}
static uint64_t spdk_thread_get_id(void *t)
{
	return 0;
}
static int poll_crs(int *batch, urma_cr_t *cr)
{
	int n = *batch;
	*batch = 0;
	for (int i = 0; i < n; i++)
		cr[i].value = i;
	return n;
}
static int spdk_urma_device_poll_send_jfc(struct spdk_urma_device *d, unsigned j, int n,
					  urma_cr_t *cr)
{
	return poll_crs(&send_batch, cr);
}
#define spdk_urma_device_poll_send_jfc_timed(d, j, n, cr, t)                                       \
	spdk_urma_device_poll_send_jfc(d, j, n, cr)
static bool nvmf_urma_prepare_recv_cr(urma_cr_t *cr, void *ctx)
{
	return true;
}
static int spdk_urma_device_poll_recv_jfc(struct spdk_urma_device *d, unsigned j, int n,
					  urma_cr_t *cr, bool (*cb)(urma_cr_t *, void *), void *ctx)
{
	recv_calls++;
	return poll_crs(&recv_batch, cr);
}
#define nvmf_urma_record_recv_poll(...) ((void)0)
static int spdk_urma_device_poll_recv_jfc_timed(struct spdk_urma_device *d, unsigned j,
	int n, urma_cr_t *cr, void *cb, void *ctx, void *timing)
{
	return spdk_urma_device_poll_recv_jfc(d, j, n, cr, cb, ctx);
}
struct spdk_urma_jfc_poll_timing { uint64_t start_tick, end_tick; bool busy; };
static int nvmf_urma_process_completion_timed(const urma_cr_t *cr,
					      const struct spdk_urma_completion_timing *t)
{
	completed++;
	return cr->value == 1 ? -EIO : 1;
}
static int nvmf_urma_process_completion(const urma_cr_t *cr)
{
	return nvmf_urma_process_completion_timed(cr, NULL);
}
static int nvmf_urma_handshake_progress(struct nvmf_urma_qpair *q)
{
	return q->handshake_result;
}
static int nvmf_urma_check_lifetime_socket(struct nvmf_urma_qpair *q)
{
	socket_checks++;
	return q->socket_result;
}
static int nvmf_urma_receive_capsule(struct nvmf_urma_qpair *q)
{
	return 0;
}
#ifdef HAVE_FAST_SCHEDULE
static int nvmf_urma_poll_group_remove(struct spdk_nvmf_transport_poll_group *,
				       struct spdk_nvmf_qpair *);
static void nvmf_urma_response_wait_end(struct nvmf_urma_req *);
static int nvmf_urma_send_response(struct nvmf_urma_req *r)
{
	retry_attempts++;
	if (!retry_blocked)
		nvmf_urma_response_wait_end(r);
	return 0;
}
static void nvmf_urma_release_req(struct nvmf_urma_req *r)
{
	nvmf_urma_response_wait_end(r);
}
static void nvmf_urma_disconnect_qpair(struct nvmf_urma_qpair *q)
{
	disconnects++;
	nvmf_urma_poll_group_remove(&q->group->group, &q->qpair);
	q->alive = false;
}
#else
static int nvmf_urma_retry_responses(struct nvmf_urma_qpair *q)
{
	return 0;
}
static void nvmf_urma_disconnect_qpair(struct nvmf_urma_qpair *q)
{
	disconnects++;
}
#endif
/* REAL_FUNCTIONS */
static void add_qpair(struct nvmf_urma_poll_group *g, struct nvmf_urma_qpair *q)
{
	*q = (struct nvmf_urma_qpair){
	    .group = g, .group_linked = true, .alive = true, .capsule_transport = 1};
	TAILQ_INIT(&q->working_reqs);
	TAILQ_INSERT_TAIL(&g->qpairs, q, link);
	g->qpair_count++;
}
int main(void)
{
	struct spdk_urma_device dev = {.send_jfc_count = 1, .recv_jfc_count = 1};
	struct nvmf_urma_transport transport = {
	    .device = &dev, .worker_count = 1, .urma_opts = {.capsule_transport = 1}};
	struct nvmf_urma_poll_group group = {.group = {.transport = &transport.transport}};
	struct nvmf_urma_qpair *qs = calloc(1024, sizeof(*qs));
	assert(qs);
	TAILQ_INIT(&group.qpairs);
	TAILQ_INIT(&group.retry_qpairs);
	for (unsigned i = 0; i < 1024; i++)
		add_qpair(&group, &qs[i]);
	for (unsigned i = 0; i < 10; i++)
		assert(nvmf_urma_poll_group_poll(&group.group) == 0);
	if (socket_checks) {
		fprintf(stderr, "FAIL: idle data polls performed %u lifetime socket checks\n",
			socket_checks);
		return 1;
	}
#ifdef HAVE_FAST_SCHEDULE
	/* Independent bounded control work eventually observes every peer and handles EOF. */
	qs[1000].socket_result = -ECONNRESET;
	for (unsigned i = 0; i < 16; i++)
		nvmf_urma_control_poll(&group);
	assert(socket_checks == 1024 && disconnects == 1 && !qs[1000].alive &&
	       group.qpair_count == 1023);
	/* A partial HELLO response stays pending; timeout/error must still disconnect. */
	qs[0].hs_state = NVMF_URMA_HS_SEND_RSP;
	qs[0].handshake_result = -EAGAIN;
	qs[0].hs_deadline_tsc = 5;
	now_ticks = 10;
	nvmf_urma_control_poll(&group);
	assert(!qs[0].alive);
	/* Only pending qpair retries run, with a bounded and fair per-qpair quota. */
	struct nvmf_urma_req requests[20][10] = {0};
	for (unsigned i = 1; i < 20; i++)
		for (unsigned j = 0; j < 10; j++) {
			struct nvmf_urma_req *r = &requests[i][j];
			r->req.qpair = &qs[i].qpair;
			TAILQ_INSERT_TAIL(&qs[i].working_reqs, r, link);
			nvmf_urma_response_wait_begin(r);
		}
	assert(group.retry_qpair_count == 19);
	retry_blocked = true;
	retry_attempts = 0;
	unsigned checks_before = socket_checks;
	nvmf_urma_poll_group_poll(&group.group);
	assert(retry_attempts == 8 && socket_checks == checks_before);
	retry_blocked = false;
	for (unsigned i = 0; i < 10; i++)
		nvmf_urma_poll_group_poll(&group.group);
	assert(group.retry_qpair_count == 0 && TAILQ_EMPTY(&group.retry_qpairs));
	for (unsigned i = 1; i < 20; i++)
		assert(qs[i].pending_responses == 0);
	/* Detached qpairs retain the buffer-owner group but must never re-enter its worklist. */
	struct nvmf_urma_req late = {.req = {.qpair = &qs[21].qpair}};
	nvmf_urma_response_wait_begin(&late);
	assert(qs[21].retry_queued);
	nvmf_urma_poll_group_remove(&group.group, &qs[21].qpair);
	assert(qs[21].group == &group && !qs[21].group_linked && !qs[21].retry_queued);
	nvmf_urma_response_wait_end(&late);
	nvmf_urma_response_wait_end(&late);
	assert(qs[21].pending_responses == 0 && group.retry_qpair_count == 0);
#endif
	/* Never abandon already-dequeued CRs after a handler error. */
	send_batch = 4;
	recv_batch = 0;
	completed = 0;
	assert(nvmf_urma_poll_group_poll(&group.group) == -EIO && completed == 4);
	recv_batch = 4;
	completed = 0;
	assert(nvmf_urma_poll_group_poll(&group.group) == -EIO && completed == 4);
	free(qs);
	puts("PASS real URMA poll scheduling: idle cost, fair retries, bounded control, detach, CR "
	     "errors");
	return 0;
}
