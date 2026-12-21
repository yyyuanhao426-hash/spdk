/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Huawei Technologies Co., Ltd.
 */

/* Experimental independent NVMe/URMA initiator transport.  TCP is always used
 * for bootstrap. NVMe capsules use TCP or URMA SEND/RECV, while payload bytes
 * move through URMA READ/WRITE. */

#define SPDK_DIAG_SCOPE "urma_initiator"
#include "spdk_internal/diag_async.h"

#include "nvme_internal.h"
#include "nvme_urma_internal.h"

#include "spdk/dma.h"
#include "spdk/env.h"
#include "spdk/nvmf.h"
#include "spdk_internal/urma_lifetime.h"
#ifdef SPDK_CONFIG_URMA_RELIABILITY
#include "spdk_internal/urma_rel.h"
#endif

#include <netdb.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#define URMA_STAGE_SIDE 1
#include "spdk_internal/urma_stage_buffer.h"

/* Modified By Yida: rdtsc-style per-phase timing for performance diagnosis */
struct nvme_urma_timing {
	uint64_t reg_ticks;      /* register_memory (cache miss only) */
	uint64_t reg_count;
	uint64_t cache_hit_count;
	uint64_t send_ticks;     /* capsule submit (TCP write or inline URMA SEND) */
	uint64_t send_count;
	uint64_t compl_ticks;    /* response polling and delivery */
	uint64_t compl_count;
	uint64_t release_ticks;  /* cache_release or unregister (cache release is near-zero) */
	uint64_t release_count;
	uint64_t total_ticks;    /* submit + completion round-trip */
	uint64_t total_count;
	uint64_t host_copy_in_ticks, host_copy_out_ticks, host_copy_bytes;
};

static struct nvme_urma_timing g_timing;

/* Modified By Yida(v4): per-I/O send trace for cross-machine correlation with
 * the target's per-I/O rx trace (lib/nvmf/urma.c g_rx_trace), joined by
 * (qid, cid). send_end means the TCP write or inline URMA SEND post returned;
 * it does not mean that the peer received the frame. Comparing it with the
 * target receive tick requires clock sync across hosts. */
struct nvme_urma_tx_trace {
	uint64_t submit_tick;
	uint64_t send_end_tick;
	uint32_t length;
	uint16_t qid;
	uint16_t cid;
	uint8_t opcode;
	uint8_t xfer;
};

#define NVME_URMA_TX_TRACE_SIZE 8192
static struct nvme_urma_tx_trace g_tx_trace[NVME_URMA_TX_TRACE_SIZE];
static uint64_t g_tx_trace_idx;
static uint64_t g_stage_trace_seq;
static pthread_once_t g_stage_trace_once = PTHREAD_ONCE_INIT;
static uint64_t g_stage_trace_threshold_ticks;

/* Modified By Yida(v6): per-I/O tx trace CSV 默认关闭（每轮最多 8192 行，刷屏）；
 * SPDK_URMA_TRACE=1 时才采集并 dump，聚合 breakdown 不受影响。 */
static int
nvme_urma_trace_enabled(void)
{
	static int enabled = -1;

	if (enabled == -1) {
		const char *v = getenv("SPDK_URMA_TRACE");

		enabled = (v != NULL && v[0] == '1');
	}
	return enabled;
}

static void
nvme_urma_stage_trace_init(void)
{
	const char *value = getenv("SPDK_URMA_STAGE_TRACE_US");
	char *end = NULL;
	unsigned long long threshold_us;
	uint64_t hz;
	__uint128_t ticks;

	if (value == NULL || value[0] == '\0') {
		return;
	}
	if (value[0] < '0' || value[0] > '9') {
		SPDK_WARNLOG("invalid SPDK_URMA_STAGE_TRACE_US='%s'; stage trace disabled\n",
			     value);
		return;
	}
	errno = 0;
	threshold_us = strtoull(value, &end, 10);
	if (errno == ERANGE || end == value || *end != '\0' || threshold_us == 0) {
		if (threshold_us != 0 || (value[0] != '0' || value[1] != '\0')) {
			SPDK_WARNLOG("invalid SPDK_URMA_STAGE_TRACE_US='%s'; stage trace disabled\n",
				     value);
		}
		return;
	}
	hz = spdk_get_ticks_hz();
	ticks = (__uint128_t)threshold_us * hz / 1000000ULL;
	if (ticks > UINT64_MAX) {
		SPDK_WARNLOG("SPDK_URMA_STAGE_TRACE_US='%s' overflows tick range; "
			     "stage trace disabled\n", value);
		return;
	}
	g_stage_trace_threshold_ticks = ticks == 0 ? 1 : (uint64_t)ticks;
}

/* Round 7 request/response stage telemetry.  A zero threshold keeps both the
 * timestamp reads and slow-line logging off.  pthread_once makes the process-
 * wide environment setting safe when several qpairs submit concurrently. */
static uint64_t
nvme_urma_stage_trace_threshold_ticks(void)
{
	pthread_once(&g_stage_trace_once, nvme_urma_stage_trace_init);
	return g_stage_trace_threshold_ticks;
}

static uint64_t
nvme_urma_ticks_to_us(uint64_t ticks, uint64_t hz)
{
	if (hz == 0) {
		return 0;
	}
	return ticks / hz * 1000000ULL + (ticks % hz) * 1000000ULL / hz;
}

static uint64_t
nvme_urma_monotonic_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void
nvme_urma_timing_dump(void)
{
	struct spdk_urma_host_memory_stats host;
	uint64_t hz = spdk_get_ticks_hz();
	uint64_t reg = __atomic_load_n(&g_timing.reg_ticks, __ATOMIC_RELAXED);
	uint64_t reg_n = __atomic_load_n(&g_timing.reg_count, __ATOMIC_RELAXED);
	uint64_t hit = __atomic_load_n(&g_timing.cache_hit_count, __ATOMIC_RELAXED);
	uint64_t send = __atomic_load_n(&g_timing.send_ticks, __ATOMIC_RELAXED);
	uint64_t send_n = __atomic_load_n(&g_timing.send_count, __ATOMIC_RELAXED);
	uint64_t compl = __atomic_load_n(&g_timing.compl_ticks, __ATOMIC_RELAXED);
	uint64_t compl_n = __atomic_load_n(&g_timing.compl_count, __ATOMIC_RELAXED);
	uint64_t rel = __atomic_load_n(&g_timing.release_ticks, __ATOMIC_RELAXED);
	uint64_t rel_n = __atomic_load_n(&g_timing.release_count, __ATOMIC_RELAXED);
	uint64_t tot = __atomic_load_n(&g_timing.total_ticks, __ATOMIC_RELAXED);
	uint64_t tot_n = __atomic_load_n(&g_timing.total_count, __ATOMIC_RELAXED);
	uint64_t copy_in = __atomic_load_n(&g_timing.host_copy_in_ticks, __ATOMIC_RELAXED);
	uint64_t copy_out = __atomic_load_n(&g_timing.host_copy_out_ticks, __ATOMIC_RELAXED);

	/* Modified By Yida: use printf instead of SPDK_NOTICELOG — urma_perf's
	 * default log level filters NOTICE, but results are printed via printf
	 * which always shows on stdout. */
	/* Modified By Yida: avg 一律先除 n 再乘系数——ticks×1e9 在累计超过 ~1.8e10
	 * ticks（约 184ms·万次）时会溢出 uint64，长跑打印出错的 avg */
	printf("==== URMA timing breakdown (hz=%lu) ====\n", hz);
	printf("  register (cache miss): %lu ticks, n=%lu, avg=%lu ns, total=%lu ms\n",
	       reg, reg_n, reg_n ? reg / reg_n * 1000000000ULL / hz : 0, reg * 1000 / hz);
	printf("  cache_hit:             n=%lu\n", hit);
	printf("  capsule submit:        %lu ticks, n=%lu, avg=%lu ns, total=%lu ms\n",
	       send, send_n, send_n ? send / send_n * 1000000000ULL / hz : 0, send * 1000 / hz);
	printf("  completion_wait:       %lu ticks, n=%lu, avg=%lu ns, total=%lu ms\n",
	       compl, compl_n, compl_n ? compl / compl_n * 1000000000ULL / hz : 0, compl * 1000 / hz);
	printf("  release (cache/unreg): %lu ticks, n=%lu, avg=%lu ns, total=%lu ms\n",
	       rel, rel_n, rel_n ? rel / rel_n * 1000000000ULL / hz : 0, rel * 1000 / hz);
	printf("  TOTAL (submit+compl):  %lu ticks, n=%lu, avg=%lu us, total=%lu ms\n",
	       tot, tot_n, tot_n ? tot / tot_n * 1000000ULL / hz : 0, tot * 1000 / hz);
	spdk_urma_get_host_memory_stats(&host);
	printf("  host staging: acquire=%" PRIu64 " hit=%" PRIu64 " fallback=%" PRIu64
	       " release=%" PRIu64 " register=%" PRIu64 " unregister=%" PRIu64 "\n",
	       host.staging_acquires, host.staging_hits, host.staging_fallbacks,
	       host.staging_releases, host.staging_registers, host.staging_unregisters);
	printf("  host staging lock: wait_ns=%" PRIu64 " hold_ns=%" PRIu64 "\n",
	       host.staging_lock_wait_ns, host.staging_lock_hold_ns);
	printf("  host release lock: wait_ns=%" PRIu64 " hold_ns=%" PRIu64 "\n",
	       host.release_lock_wait_ns, host.release_lock_hold_ns);
	printf("  provider unregister: count=%" PRIu64 " total_ns=%" PRIu64 "\n",
	       host.provider_unregisters, host.provider_unregister_ns);
	printf("  provider register: count=%" PRIu64 " total_ns=%" PRIu64
	       " region_cleanup_ns=%" PRIu64 "\n",
	       host.provider_registers, host.provider_register_ns, host.region_cleanup_ns);
	printf("  host copies: in_ticks=%" PRIu64 " out_ticks=%" PRIu64 " bytes=%" PRIu64 "\n",
	       copy_in, copy_out, __atomic_load_n(&g_timing.host_copy_bytes, __ATOMIC_RELAXED));
	if (tot > 0) {
		printf("  breakdown: reg=%.1f%% send=%.1f%% compl=%.1f%% release=%.1f%%\n",
		       100.0 * reg / tot, 100.0 * send / tot,
		       100.0 * compl / tot, 100.0 * rel / tot);
	}
	/* Modified By Yida(v4): per-I/O send trace CSV (joined with target rx trace
	 * by qid+cid). Ticks are initiator-local TSC.
	 * Modified By Yida(v6): SPDK_URMA_TRACE=1 才打印，默认关闭。 */
	if (nvme_urma_trace_enabled()) {
		uint64_t total = __atomic_load_n(&g_tx_trace_idx, __ATOMIC_RELAXED);
		uint64_t n = total < NVME_URMA_TX_TRACE_SIZE ? total : NVME_URMA_TX_TRACE_SIZE;
		uint64_t start = total - n;

		printf("==== URMA tx trace (most recent %lu of %lu; submit/send_end are initiator-local TSC) ====\n",
		       n, total);
		printf("seq,qid,cid,opcode,length,submit_tick,send_end_tick\n");
		for (uint64_t i = 0; i < n; i++) {
			const struct nvme_urma_tx_trace *rec =
				&g_tx_trace[(start + i) % NVME_URMA_TX_TRACE_SIZE];

			printf("%lu,%u,%u,%u,%u,%lu,%lu\n",
			       start + i, rec->qid, rec->cid, rec->opcode, rec->length,
			       rec->submit_tick, rec->send_end_tick);
		}
	}
	fflush(stdout);
}

void
spdk_nvme_urma_dump_timing(void)
{
	nvme_urma_timing_dump();
}

/* Modified By Yida: Memory registration cache (Initiator 侧)
 * Modified By Yida(v6): 64 → 128。缓存只进不出、填满即冻结：urma_perf 的
 * preflight 缓冲先连先占 1 槽，-b 64 时 64 个任务地址只剩 63 个空位，
 * 每 qpair 恒有 1 个地址永久入不了缓存 → 每轮一遍 ~100ms UMMU 注册税
 * （实测 6 盘 4MB 只剩 6 GiB/s）。128 与 target 侧 NVMF_URMA_REG_CACHE_SIZE
 * 对齐，覆盖 b=64 + preflight 的完整工作集。 */
#define NVME_URMA_REG_CACHE_SIZE 128

struct nvme_urma_reg_entry {
	void *va;
	size_t len;
	struct spdk_nvme_urma_memory_region *region;
	int refcount;   /* 引用计数，>0 表示有在途 I/O 正在使用 */
	bool used;
};

enum nvme_urma_cqe_type {
	NVME_URMA_CQE_CAPSULE_TX = 1,
	NVME_URMA_CQE_CAPSULE_RX,
	NVME_URMA_CQE_BUFFERED_TX,
};

struct nvme_urma_cqe_ctx {
	enum nvme_urma_cqe_type type;
	void *owner;
};

struct nvme_urma_qpair;

struct nvme_urma_rsp_rx_slot {
	struct nvme_urma_cqe_ctx cqe;
	struct nvme_urma_qpair *qpair;
	struct spdk_urma_rx_ref rx_ref;
	struct spdk_urma_capsule_rsp_frame frame;
	urma_sge_t sge;
	urma_jfr_wr_t wr;
};

/* A non-inline command owns its slot until the SEND completion, which can
 * arrive after the NVMe response. Never tie this lifetime to CID reuse. */
struct nvme_urma_cmd_tx_slot {
	uint64_t post_start_tick;
	struct nvme_urma_cqe_ctx cqe;
	struct nvme_urma_qpair *qpair;
	bool busy;
	struct spdk_urma_capsule_cmd_frame frame;
};

struct nvme_urma_pending_response {
	struct spdk_urma_capsule_rsp rsp;
	uint64_t received_tick;
	uint64_t process_tick;
};

struct nvme_urma_req {
	const struct spdk_nvme_ns_cmd_ext_io_opts *parent_opts;
	struct nvme_request *req;
	struct spdk_nvme_urma_memory_region *region;
	/* Owned copy for a staged HOST payload, private or borrowed from the pool. */
	void *bounce_buffer;
	struct spdk_urma_host_staging_slot *staging_slot;
	/* Modified By Yida: cache entry when region is cached (NULL if not cached) */
	struct nvme_urma_reg_entry *cache_entry; /* NULL if not cached */
	/* Modified By Yida(v7): region 来自整池注册表采纳——release 不得 unregister */
	bool region_external;
	uint64_t submit_tick;   /* 总往返计时起点 */
	uint64_t send_start;    /* send 阶段计时起点 */
	uint64_t trace_seq;     /* Round 7 wire-stable request identity */
	TAILQ_ENTRY(nvme_urma_req) link;
};

struct nvme_urma_qpair {
	struct spdk_nvme_qpair qpair;
	struct spdk_urma_device *device;
	urma_jetty_t **jettys;
	urma_target_jetty_t **target_jettys;
	urma_jfr_t **jfrs;
	uint32_t jetty_count;
	uint32_t next_jetty;
	uint32_t send_jfc_index;
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	struct urma_rel_device *rel_dev;
	bool rel_closed;
#endif
	int fd;
	uint32_t num_entries;
	uint32_t max_io_size;
	/* Modified by Yin: 新增 transport-level CID 计数器（submit 时分配唯一 cid） */
	uint16_t next_cid;
	/* Modified By Yida (v3): CID 位图，保证 outstanding 的 cid 绝不重复 */
	uint8_t *cid_bitmap;
	enum spdk_urma_capsule_transport capsule_transport;
	struct nvme_urma_cqe_ctx capsule_tx_cqe;
	struct nvme_urma_cmd_tx_slot *capsule_tx_slots;
	struct spdk_nvme_urma_memory_region *capsule_tx_region;
	uint32_t capsule_tx_slots_cap;
	uint32_t next_tx_slot;
	struct nvme_urma_rsp_rx_slot *capsule_rx_slots;
	struct spdk_nvme_urma_memory_region *capsule_rx_region;
	uint32_t capsule_rx_count;
	uint32_t capsule_rx_width; /* jetty/member destinations provisioned per command */
	/* SE_Review #4: RX slot 数组只在首次连接分配一次（地址作为 CR user_ctx
	 * 必须存活到旧连接的遗留 CR 排干为止），cap 记录容量；断连只 unregister
	 * region，不释放数组。 */
	uint32_t capsule_rx_slots_cap;
	struct spdk_urma_lifetime lifetime;
	struct nvme_urma_pending_response *pending_rsps;
	uint32_t pending_rsp_head;
	uint32_t pending_rsp_tail;
	uint32_t pending_rsp_count;
	pthread_mutex_t pending_rsp_lock;
	bool pending_rsp_lock_initialized;
	/* Modified By Yida: memory registration cache */
	struct nvme_urma_reg_entry reg_cache[NVME_URMA_REG_CACHE_SIZE];
	TAILQ_HEAD(, nvme_urma_req) outstanding;
	/* SE_Review #5: 共享 JFC 轮询可能取出别的 qpair 的错误 CR，不能把 -EIO
	 * 归给当前 poller。错误按 user_ctx 归属，原子标志由 owner 自己的下一次
	 * process_completions 消费。 */
	int deferred_error;
};

struct nvme_urma_ctrlr {
	struct spdk_nvme_ctrlr ctrlr;
	struct spdk_urma_transport_opts opts;
};

struct nvme_urma_poll_group {
	struct spdk_nvme_transport_poll_group group;
};

static void nvme_urma_qpair_try_disconnect_done(struct nvme_urma_qpair *uqpair);
static void nvme_urma_qpair_flush(struct nvme_urma_qpair *uqpair);

static inline struct nvme_urma_qpair *
nvme_urma_qpair(struct spdk_nvme_qpair *qpair)
{
	return SPDK_CONTAINEROF(qpair, struct nvme_urma_qpair, qpair);
}

static inline uint32_t
nvme_urma_next_jetty(struct nvme_urma_qpair *uqpair)
{
	return uqpair->next_jetty++ % uqpair->jetty_count;
}

/* Modified By Yida (v3): CID 位图分配器。旧计数器在 fail_outstanding（重置
 * queue_depth=0）或 send 失败路径上与实际在飞请求脱钩后，wrap 可能撞上仍在
 * 飞（outstanding）的 cid，completion 按 cid 匹配会命中错误 request。位图
 * 从 next_cid 起找第一个空闲位，保证任一时刻 outstanding 的 cid 唯一。
 * 位图分配失败时退回旧计数器行为（不阻塞连接建立）。 */
static uint16_t
nvme_urma_cid_alloc(struct nvme_urma_qpair *uqpair)
{
	uint32_t count = uqpair->num_entries;
	uint32_t i;

	if (uqpair->cid_bitmap == NULL) {
		uint16_t cid = uqpair->next_cid++;
		if (uqpair->next_cid >= count) {
			uqpair->next_cid = 0;
		}
		return cid;
	}
	for (i = 0; i < count; i++) {
		uint32_t idx = (uqpair->next_cid + i) % count;
		uint8_t mask = (uint8_t)(1u << (idx & 7));
		if ((uqpair->cid_bitmap[idx >> 3] & mask) == 0) {
			uqpair->cid_bitmap[idx >> 3] |= mask;
			uqpair->next_cid = (uint16_t)((idx + 1) % count);
			return (uint16_t)idx;
		}
	}
	/* 位图满（理论上不会发生：submit 前已检查 queue_depth < num_entries） */
	return (uint16_t)count;
}

static void
nvme_urma_cid_free(struct nvme_urma_qpair *uqpair, uint16_t cid)
{
	if (uqpair->cid_bitmap != NULL && cid < uqpair->num_entries) {
		uqpair->cid_bitmap[cid >> 3] &= (uint8_t)~(1u << (cid & 7));
	}
}

/* Modified By Yida(v7): 应用侧整池注册入口。urma_perf 等应用在 qpair 建立后把
 * 一整块连续缓冲（如每 worker 的 allocation）注册一次；提交 I/O 时
 * spdk_nvme_urma_region_registry_find() 采纳覆盖缓冲的 region，跳过 per-I/O
 * register，capsule.data.seg 携带全区描述，target 可整池 import 一次。
 * region 生命周期由应用管理：spdk_nvme_urma_unregister_memory() 注销时
 * 同步移出注册表。 */
int
spdk_nvme_urma_register_memory_for_qpair(struct spdk_nvme_qpair *qpair, void *addr,
		size_t length, enum spdk_nvme_urma_memory_type type,
		struct spdk_nvme_urma_memory_region **region)
{
	struct nvme_urma_qpair *uqpair;

	if (region == NULL) {
		return -EINVAL;
	}
	*region = NULL;
	if (qpair == NULL) {
		return -EINVAL;
	}
	uqpair = nvme_urma_qpair(qpair);
	if (uqpair->device == NULL) {
		return -ENXIO;
	}
	return spdk_urma_register_memory_pool(uqpair->device->context, addr, length, type, region);
}

/* Modified By Yida: registration cache helpers */
/* Look up registration cache by (va, len). Returns entry if found, NULL if miss. */
static struct nvme_urma_reg_entry *
nvme_urma_reg_cache_lookup(struct nvme_urma_qpair *uqpair, void *va, size_t len)
{
	for (int i = 0; i < NVME_URMA_REG_CACHE_SIZE; i++) {
		struct nvme_urma_reg_entry *e = &uqpair->reg_cache[i];
		if (e->used && e->va == va && e->len == len) {
			return e;
		}
	}
	return NULL;
}

/* Find a free slot in the registration cache and insert. Returns entry on
 * success, NULL if cache is full (caller falls back to uncached register). */
static struct nvme_urma_reg_entry *
nvme_urma_reg_cache_insert(struct nvme_urma_qpair *uqpair, void *va, size_t len,
			   struct spdk_nvme_urma_memory_region *region)
{
	for (int i = 0; i < NVME_URMA_REG_CACHE_SIZE; i++) {
		struct nvme_urma_reg_entry *e = &uqpair->reg_cache[i];
		if (!e->used) {
			e->va = va;
			e->len = len;
			e->region = region;
			e->refcount = 1;
			e->used = true;
			return e;
		}
	}
	return NULL;
}

/* Release a cache entry's refcount. Does NOT unregister — the region stays
 * cached for future I/O reuse. Actual unregister happens at qpair destroy. */
static void
nvme_urma_reg_cache_release(struct nvme_urma_reg_entry *entry)
{
	if (entry != NULL && entry->refcount > 0) {
		entry->refcount--;
	}
}

/* Fabrics Connect owns a temporary DMA buffer on every qpair, not only qid 0.
 * A completed I/O Connect must not leave its page grant in the steady I/O cache. */
static bool
nvme_urma_request_has_transient_payload(const struct nvme_urma_qpair *uqpair,
				      const struct nvme_request *req)
{
	return strncmp(uqpair->device->dev_name, "bonding", 7) == 0 &&
	       (uqpair->qpair.id == 0 ||
		(req->cmd.opc == SPDK_NVME_OPC_FABRIC &&
		 SPDK_URMA_DIAG_FCTYPE(req->cmd.opc, &req->cmd) == SPDK_NVMF_FABRIC_COMMAND_CONNECT));
}

/* Attach provenance is limited to bonding Admin/Connect payloads. Embedded Mooncake
 * filters SPDK NOTICE, so these records use stderr without labelling successful
 * registrations as errors. Preserve errno around the diagnostic sink. */
static void
nvme_urma_admin_region_diag(struct nvme_urma_qpair *uqpair, struct nvme_urma_req *ureq,
			    const char *stage, const char *reason)
{
	struct nvme_request *req = ureq->req;
	urma_target_seg_t *tseg;
	int saved_errno;

	if (ureq->region == NULL || !spdk_urma_diag_enabled() ||
	    !nvme_urma_request_has_transient_payload(uqpair, req)) {
		return;
	}
	tseg = spdk_urma_memory_region_get_tseg(ureq->region);
	saved_errno = errno;
	fprintf(stderr, "URMA_DIAG role=initiator stage=%s reason=%s owner=%p context=%p "
			"device=%s qid=%u cid=%u opcode=%u fctype=%u addr=%p data_len=%u "
			"grant_addr=0x%" PRIx64 " grant_length=%" PRIu64 " region=%p "
			"segment_token_id=%u external=%u cached=%u\n", stage, reason, uqpair,
			uqpair->device->context, uqpair->device->dev_name, uqpair->qpair.id,
			req->cmd.cid, req->cmd.opc,
			SPDK_URMA_DIAG_FCTYPE(req->cmd.opc, &req->cmd),
			(void *)((uintptr_t)req->payload.contig_or_cb_arg + req->payload.offset),
			req->payload.size, (uint64_t)tseg->seg.ubva.va, (uint64_t)tseg->seg.len,
			ureq->region, tseg->seg.token_id, ureq->region_external ? 1u : 0u,
			ureq->cache_entry != NULL ? 1u : 0u);
	errno = saved_errno;
}

static int
nvme_urma_write_full(int fd, const void *buf, size_t length)
{
	const uint8_t *pos = buf;

	while (length != 0) {
		ssize_t rc = send(fd, pos, length, MSG_NOSIGNAL);
		if (rc < 0 && errno == EINTR) {
			continue;
		}
		if (rc <= 0) {
			return rc == 0 ? -ECONNRESET : -errno;
		}
		pos += rc;
		length -= rc;
	}
	return 0;
}

static int
nvme_urma_read_full(int fd, void *buf, size_t length)
{
	uint8_t *pos = buf;

	while (length != 0) {
		ssize_t rc = recv(fd, pos, length, 0);
		if (rc < 0 && errno == EINTR) {
			continue;
		}
		if (rc <= 0) {
			return rc == 0 ? -ECONNRESET : -errno;
		}
		pos += rc;
		length -= rc;
	}
	return 0;
}

static int
nvme_urma_connect_socket(const struct spdk_nvme_transport_id *trid)
{
	struct addrinfo hints = {}, *result = NULL, *it;
	int fd = -1, rc;

	hints.ai_family = trid->adrfam == SPDK_NVMF_ADRFAM_IPV6 ? AF_INET6 : AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	rc = getaddrinfo(trid->traddr, trid->trsvcid, &hints, &result);
	if (rc != 0) {
		return -EINVAL;
	}
	for (it = result; it != NULL; it = it->ai_next) {
		fd = socket(it->ai_family, it->ai_socktype | SOCK_CLOEXEC, it->ai_protocol);
		if (fd >= 0) {
			/* Modified by Yin: 禁用 Nagle——capsule 分 hdr/capsule 两次小 write，
			 * Nagle+delayed-ACK 会让每个包卡 ~40ms，低深度时端到端延迟被抬到 ~88ms */
			int flag = 1;
			setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));
		}
		if (fd >= 0 && connect(fd, it->ai_addr, it->ai_addrlen) == 0) {
			break;
		}
		if (fd >= 0) {
			close(fd);
			fd = -1;
		}
	}
	freeaddrinfo(result);
	return fd < 0 ? -errno : fd;
}

#ifdef SPDK_CONFIG_URMA_RELIABILITY
static int
nvme_urma_create_rel_device(struct nvme_urma_qpair *uqpair)
{
	struct spdk_urma_device *device = uqpair->device;
	struct urma_rel_rail_cfg rail = {};
	struct urma_rel_opts opts = {};
	urma_jfr_cfg_t jfr = {};
	urma_jfs_cfg_t jfs = {};
	int rc;

	if (!device->opts.reliability_enable) {
		return -EINVAL;
	}
	if (device->opts.transport_mode != URMA_TM_RM ||
	    device->opts.capsule_transport != SPDK_URMA_CAPSULE_TRANSPORT_TCP ||
	    device->opts.numa_affinity) {
		return -ENOTSUP;
	}
	jfr.depth = device->jfrs != NULL ? device->jfrs[0]->jfr_cfg.depth :
		    device->opts.jetty_depth;
	jfr.trans_mode = URMA_TM_RM;
	jfr.max_sge = SPDK_URMA_DEFAULT_MAX_SGE;
	jfr.min_rnr_timer = URMA_TYPICAL_MIN_RNR_TIMER;
	jfr.token_value.token = SPDK_URMA_DEFAULT_TOKEN;
	jfs.depth = device->opts.jetty_depth;
	jfs.trans_mode = URMA_TM_RM;
	jfs.priority = (uint8_t)device->priority;
	jfs.max_sge = SPDK_URMA_DEFAULT_MAX_SGE;
	jfs.rnr_retry = SPDK_URMA_DEFAULT_RNR_RETRY;
	jfs.err_timeout = SPDK_URMA_DEFAULT_ERR_TIMEOUT;
	rail.path_id = 1;
	rail.context = device->context;
	rail.jfc.depth = device->opts.jfc_depth;
	rail.jfr = jfr;
	rail.jetty.jfs_cfg = jfs;
	rail.topology_rank = 0;
	rail.probe_enabled = device->opts.reliability_probe;
	opts.logical_id = uqpair->qpair.id + 1;
	opts.send_jettys_per_rail = device->opts.reliability_send_jettys;
	opts.send_timeout_ms = device->opts.reliability_send_timeout_ms;
	opts.pool_enabled = false;
	opts.native_probe = device->opts.reliability_probe;
	opts.unordered_pool_completions = true;
	opts.jfc_reserve = 0;
	rc = urma_rel_device_create(&rail, 1, &opts, uqpair, NULL, &uqpair->rel_dev);
	if (rc != 0) {
		SPDK_ERRLOG("URMA initiator reliability device create failed qid=%u rc=%d\n",
			    uqpair->qpair.id, rc);
		return rc;
	}
	uqpair->jetty_count = 0;
	uqpair->jettys = NULL;
	uqpair->target_jettys = NULL;
	uqpair->jfrs = NULL;
	return 0;
}
#endif

static int
nvme_urma_create_jetty(struct nvme_urma_qpair *uqpair)
{
	urma_jfs_cfg_t jfs = {};
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	if (uqpair->device->opts.reliability_enable) {
		return nvme_urma_create_rel_device(uqpair);
	}
#else
	if (uqpair->device->opts.reliability_enable) {
		return -ENOTSUP;
	}
#endif
	const char *failed_stage = NULL;
	uint32_t capsule_inline_size =
	    spdk_max((uint32_t)SPDK_URMA_CMD_BASE_FRAME_SIZE,
		     (uint32_t)sizeof(struct spdk_urma_capsule_rsp_frame));
	uint32_t i;

	uqpair->jetty_count = spdk_min(uqpair->device->opts.num_jetty_per_ep,
				      (uint32_t)SPDK_URMA_MAX_JETTY_PER_EP);
	if (uqpair->jetty_count == 0) {
		uqpair->jetty_count = 1;
	}
	uqpair->jettys = calloc(uqpair->jetty_count, sizeof(*uqpair->jettys));
	uqpair->target_jettys = calloc(uqpair->jetty_count, sizeof(*uqpair->target_jettys));
	uqpair->jfrs = calloc(uqpair->jetty_count, sizeof(*uqpair->jfrs));
	if (uqpair->jettys == NULL || uqpair->target_jettys == NULL || uqpair->jfrs == NULL) {
		return -ENOMEM;
	}
	uqpair->send_jfc_index = spdk_urma_device_next_send_jfc(uqpair->device);
	jfs.depth = uqpair->device->opts.jetty_depth;
	jfs.trans_mode = uqpair->device->opts.transport_mode;
	jfs.priority = uqpair->device->priority;
	jfs.max_sge = SPDK_URMA_DEFAULT_MAX_SGE;
	jfs.flag.bs.multi_path = spdk_urma_device_uses_multipath(uqpair->device);
	if (uqpair->device->opts.capsule_transport ==
	    SPDK_URMA_CAPSULE_TRANSPORT_URMA &&
	    strncmp(uqpair->device->dev_name, "bonding", 7) != 0) {
		if (uqpair->device->attr.dev_cap.max_jfs_inline_len < capsule_inline_size) {
			SPDK_ERRLOG("URMA capsule SEND requires %u inline bytes, device supports %u\n",
				    capsule_inline_size,
				    uqpair->device->attr.dev_cap.max_jfs_inline_len);
			return -EMSGSIZE;
		}
		jfs.max_inline_data = capsule_inline_size;
	}
	jfs.rnr_retry = SPDK_URMA_DEFAULT_RNR_RETRY;
	jfs.err_timeout = SPDK_URMA_DEFAULT_ERR_TIMEOUT;
	jfs.jfc = uqpair->device->send_jfcs[uqpair->send_jfc_index];
	for (i = 0; i < uqpair->jetty_count; i++) {
		urma_jetty_cfg_t cfg = {};
		uint32_t jfr_index = spdk_urma_device_next_jfr(uqpair->device);
		urma_jfr_cfg_t jfr_cfg = uqpair->device->jfrs[jfr_index]->jfr_cfg;

		/* JFCs belong to the NIC context, but receive queues must belong to
		 * the endpoint.  Otherwise posted receive WRs outlive a disconnected
		 * qpair in the context-wide JFR and can consume the next connection's
		 * capsule. */
		jfr_cfg.jfc = uqpair->device->recv_jfcs[jfr_index];
		uqpair->jfrs[i] = urma_create_jfr(uqpair->device->context, &jfr_cfg);
		if (uqpair->jfrs[i] == NULL) {
			failed_stage = "urma_create_jfr";
			goto error;
		}
		cfg.jfs_cfg = jfs;
		cfg.flag.bs.share_jfr = 1;
		cfg.shared.jfr = uqpair->jfrs[i];
		cfg.shared.jfc = uqpair->device->recv_jfcs[jfr_index];
		uqpair->jettys[i] = urma_create_jetty(uqpair->device->context, &cfg);
		if (uqpair->jettys[i] == NULL) {
			failed_stage = "urma_create_jetty";
			goto error;
		}
	}
	return 0;

error:
	SPDK_ERRLOG("URMA IO qpair %u on %s eid_index=%u jetty=%u: %s failed\n",
		    uqpair->qpair.id, uqpair->device->dev_name,
		    uqpair->device->eid_index, i, failed_stage);
	for (uint32_t j = 0; j <= i; j++) {
		if (uqpair->jettys[j] != NULL) {
			urma_delete_jetty(uqpair->jettys[j]);
		}
		if (uqpair->jfrs[j] != NULL) {
			urma_delete_jfr(uqpair->jfrs[j]);
		}
	}
	free(uqpair->jfrs);
	free(uqpair->jettys);
	free(uqpair->target_jettys);
	uqpair->jfrs = NULL;
	uqpair->jettys = NULL;
	uqpair->target_jettys = NULL;
	return -EIO;
}

#ifdef SPDK_CONFIG_URMA_RELIABILITY
static int
nvme_urma_exchange_hello_rel(struct nvme_urma_qpair *uqpair)
{
	struct spdk_urma_msg_hdr hdr = {};
	struct spdk_urma_endpoint_desc local = {}, remote = {};
	struct urma_rel_blob local_rj = {}, local_probe = {};
	struct spdk_urma_rel_path_desc lpath = {};
	urma_jetty_id_t jid = {};
	urma_seg_t probe_seg = {};
	uint8_t *rel_block = NULL, *local_data = NULL, *remote_data = NULL;
	size_t rel_len = 0, local_data_len, remote_rjetty_len = 0, remote_rel_len = 0;
	const uint8_t *rjetty_ptrs[1] = { NULL };
	const uint8_t *probe_ptrs[1] = { NULL };
	uint64_t local_epoch = 0;
	uint16_t version = SPDK_URMA_WIRE_VERSION_RELIABLE;
	int rc;

	if (uqpair->rel_dev == NULL) {
		return -EINVAL;
	}
	rc = urma_rel_jetty_id(uqpair->rel_dev, 0, &jid);
	if (rc != 0) {
		return rc;
	}
	rc = urma_rel_export_jetty(uqpair->rel_dev, 0, &local_rj, &local_epoch);
	if (rc != 0) {
		return rc;
	}
	if (uqpair->device->opts.reliability_probe) {
		rc = urma_rel_export_probe(uqpair->rel_dev, 0, &local_probe, &probe_seg);
		if (rc != 0) {
			free(local_rj.data);
			return rc;
		}
	}
	lpath.path_id = 1;
	lpath.rjetty_length = local_rj.length;
	lpath.probe_length = local_probe.length;
	lpath.topology_epoch = 1;
	lpath.target_epoch = local_epoch ? local_epoch : 1;
	rjetty_ptrs[0] = local_rj.data;
	probe_ptrs[0] = local_probe.data;
	rc = spdk_urma_rel_build_ep(urma_rel_incarnation(uqpair->rel_dev), 1, &lpath,
				    rjetty_ptrs, probe_ptrs, &rel_block, &rel_len);
	free(local_probe.data);
	if (rc != 0) {
		free(local_rj.data);
		return rc;
	}
	local_data_len = local_rj.length + rel_len;
	local_data = malloc(local_data_len);
	if (local_data == NULL) {
		free(local_rj.data);
		free(rel_block);
		return -ENOMEM;
	}
	memcpy(local_data, local_rj.data, local_rj.length);
	memcpy(local_data + local_rj.length, rel_block, rel_len);
	free(local_rj.data);
	free(rel_block);

	memset(&local, 0, sizeof(local));
	local.eid = uqpair->device->eid;
	local.jetty_count = 1;
	local.jetty_ids[0] = jid.id;
	local.rjetty_lengths[0] = lpath.rjetty_length;
	local.transport_mode = uqpair->device->opts.transport_mode;
	local.tp_type = uqpair->device->opts.tp_type;
	local.max_queue_depth = uqpair->num_entries + 1;
	local.max_io_size = uqpair->max_io_size;
	local.capsule_transport = SPDK_URMA_CAPSULE_TRANSPORT_TCP;
	hdr.magic = SPDK_URMA_WIRE_MAGIC;
	hdr.version = version;
	hdr.type = SPDK_URMA_MSG_HELLO;
	hdr.qid = uqpair->qpair.id;
	hdr.length = sizeof(local) + local_data_len;
	rc = nvme_urma_write_full(uqpair->fd, &hdr, sizeof(hdr));
	if (rc == 0) {
		rc = nvme_urma_write_full(uqpair->fd, &local, sizeof(local));
	}
	if (rc == 0) {
		rc = nvme_urma_write_full(uqpair->fd, local_data, local_data_len);
	}
	if (rc == 0) {
		rc = nvme_urma_read_full(uqpair->fd, &hdr, sizeof(hdr));
	}
	if (rc == 0 && (hdr.magic != SPDK_URMA_WIRE_MAGIC || hdr.version != version ||
			 hdr.type != SPDK_URMA_MSG_HELLO_RSP || hdr.qid != uqpair->qpair.id ||
			 hdr.length < sizeof(remote) ||
			 hdr.length > sizeof(remote) +
			 SPDK_URMA_MAX_JETTY_PER_EP * SPDK_URMA_MAX_RJETTY_SIZE +
			 sizeof(struct spdk_urma_rel_ep_desc) +
			 SPDK_URMA_MAX_REL_PATHS * sizeof(struct spdk_urma_rel_path_desc) +
			 SPDK_URMA_MAX_REL_PATHS * SPDK_URMA_MAX_SEG_CTX_SIZE)) {
		rc = -EPROTO;
	}
	if (rc == 0) {
		rc = nvme_urma_read_full(uqpair->fd, &remote, sizeof(remote));
	}
	if (rc == 0) {
		rc = spdk_urma_hello_reliable_length(&remote, hdr.length,
						     &remote_rjetty_len, &remote_rel_len);
	}
	if (rc == 0 && (remote_rel_len == 0 || remote_rjetty_len + remote_rel_len > SIZE_MAX)) {
		rc = -EPROTO;
	}
	if (rc == 0) {
		remote_data = malloc(remote_rjetty_len + remote_rel_len);
		if (remote_data == NULL) {
			rc = -ENOMEM;
		} else {
			rc = nvme_urma_read_full(uqpair->fd, remote_data,
						 remote_rjetty_len + remote_rel_len);
		}
	}
	if (rc != 0) {
		goto out;
	}
	if (remote.transport_mode != uqpair->device->opts.transport_mode ||
	    remote.tp_type != uqpair->device->opts.tp_type ||
	    remote.capsule_transport != SPDK_URMA_CAPSULE_TRANSPORT_TCP ||
	    remote.max_queue_depth < 2 || remote.max_io_size == 0 ||
	    remote.jetty_count != 1) {
		rc = -EPROTO;
		goto out;
	}
	{
		const struct spdk_urma_rel_ep_desc *rep;
		const struct spdk_urma_rel_path_desc *rpaths;
		const uint8_t *rrj = NULL, *rprobe = NULL;
		size_t rrjl = 0, rprobel = 0;

		rc = spdk_urma_rel_parse_ep(remote_data + remote_rjetty_len, remote_rel_len,
					    &rep, &rpaths, &rrj, &rprobe, &rrjl, &rprobel);
		if (rc != 0 || rep->path_count != 1 || rpaths[0].path_id != 1 ||
		    rpaths[0].rjetty_length != remote.rjetty_lengths[0] ||
		    rpaths[0].rjetty_length != rrjl || rep->incarnation == 0) {
			rc = -EPROTO;
			goto out;
		}
	}
	uqpair->num_entries = spdk_min(uqpair->num_entries, remote.max_queue_depth - 1);
	uqpair->capsule_transport = SPDK_URMA_CAPSULE_TRANSPORT_TCP;
	uqpair->max_io_size = spdk_min(uqpair->max_io_size, remote.max_io_size);
out:
	free(local_data);
	free(remote_data);
	return rc;
}
#endif

static int
nvme_urma_exchange_hello(struct nvme_urma_qpair *uqpair)
{
	struct spdk_urma_msg_hdr hdr = {};
	struct spdk_urma_endpoint_desc local = {}, remote = {};
	uint8_t *local_data = NULL, *remote_data = NULL;
	size_t local_length, remote_length, offset = 0;
	int rc;

#ifdef SPDK_CONFIG_URMA_RELIABILITY
	if (uqpair->device->opts.reliability_enable) {
		return nvme_urma_exchange_hello_rel(uqpair);
	}
#endif

	hdr.magic = SPDK_URMA_WIRE_MAGIC;
	hdr.version = SPDK_URMA_WIRE_VERSION;
	hdr.type = SPDK_URMA_MSG_HELLO;
	hdr.qid = uqpair->qpair.id;
	local.eid = uqpair->device->eid;
	local.jetty_count = uqpair->jetty_count;
	for (uint32_t i = 0; i < uqpair->jetty_count; i++) {
		local.jetty_ids[i] = uqpair->jettys[i]->jetty_id.id;
	}
	local.transport_mode = uqpair->device->opts.transport_mode;
	local.tp_type = uqpair->device->opts.tp_type;
	local.max_queue_depth = spdk_urma_qpair_depth_limit(uqpair->device, uqpair->jettys,
				uqpair->jetty_count, uqpair->jfrs[0]->jfr_cfg.depth,
				&uqpair->capsule_rx_width);
	local.max_queue_depth = spdk_min(local.max_queue_depth, uqpair->num_entries + 1);
	if (uqpair->capsule_rx_slots != NULL && uqpair->capsule_rx_width != 0) {
		/* Slot addresses remain stable across reconnects. */
		local.max_queue_depth = spdk_min(local.max_queue_depth,
				1 + uqpair->capsule_rx_slots_cap / uqpair->capsule_rx_width);
	}
	if (local.max_queue_depth < 2) {
		SPDK_ERRLOG("Insufficient capsule receive capacity on %s: depth=%u width=%u\n",
			    uqpair->device->dev_name, uqpair->jfrs[0]->jfr_cfg.depth,
			    uqpair->capsule_rx_width);
		return -ENOSPC;
	}
	local.max_io_size = uqpair->max_io_size;
	local.capsule_transport = uqpair->device->opts.capsule_transport;
	rc = spdk_urma_export_rjettys(uqpair->device, uqpair->jettys, &local, &local_data);
	if (rc != 0) {
		return rc;
	}
	local_length = 0;
	for (uint32_t i = 0; i < local.jetty_count; i++) {
		local_length += local.rjetty_lengths[i];
	}
	hdr.length = sizeof(local) + local_length;
	rc = nvme_urma_write_full(uqpair->fd, &hdr, sizeof(hdr));
	if (rc == 0) {
		rc = nvme_urma_write_full(uqpair->fd, &local, sizeof(local));
	}
	if (rc == 0) {
		rc = nvme_urma_write_full(uqpair->fd, local_data, local_length);
	}
	if (rc == 0) {
		rc = nvme_urma_read_full(uqpair->fd, &hdr, sizeof(hdr));
	}
	if (rc == 0 && (hdr.magic != SPDK_URMA_WIRE_MAGIC ||
			 hdr.version != SPDK_URMA_WIRE_VERSION ||
			 hdr.type != SPDK_URMA_MSG_HELLO_RSP || hdr.qid != uqpair->qpair.id ||
			 hdr.length < sizeof(remote) ||
			 hdr.length > sizeof(remote) +
			 SPDK_URMA_MAX_JETTY_PER_EP * SPDK_URMA_MAX_RJETTY_SIZE)) {
		rc = -EPROTO;
	}
	if (rc == 0) {
		rc = nvme_urma_read_full(uqpair->fd, &remote, sizeof(remote));
	}
	if (rc == 0) {
		rc = spdk_urma_hello_data_length(&remote, hdr.length, &remote_length);
	}
	if (rc == 0) {
		remote_data = malloc(remote_length);
		if (remote_data == NULL) {
			rc = -ENOMEM;
		} else {
			rc = nvme_urma_read_full(uqpair->fd, remote_data, remote_length);
		}
	}
	if (rc != 0) {
		goto out;
	}
	if (remote.transport_mode != uqpair->device->opts.transport_mode ||
	    remote.tp_type != uqpair->device->opts.tp_type ||
	    remote.capsule_transport != uqpair->device->opts.capsule_transport) {
		SPDK_ERRLOG("URMA handshake mode mismatch: local transport=%u tp=%u capsule=%s, "
			    "remote transport=%u tp=%u capsule=%s\n",
			    (unsigned)uqpair->device->opts.transport_mode,
			    (unsigned)uqpair->device->opts.tp_type,
			    spdk_urma_capsule_transport_name(uqpair->device->opts.capsule_transport),
			    remote.transport_mode,
			    remote.tp_type,
			    spdk_urma_capsule_transport_name(remote.capsule_transport));
		rc = -EPROTONOSUPPORT;
		goto out;
	}
	if (remote.max_queue_depth < 2 || remote.max_io_size == 0 ||
	    remote.jetty_count == 0 || remote.jetty_count != uqpair->jetty_count ||
	    remote.jetty_count > SPDK_URMA_MAX_JETTY_PER_EP) {
		rc = -EPROTO;
		goto out;
	}
	uqpair->num_entries = spdk_min(uqpair->num_entries, remote.max_queue_depth - 1);
	uqpair->num_entries = spdk_min(uqpair->num_entries, local.max_queue_depth - 1);
	uqpair->capsule_transport = uqpair->device->opts.capsule_transport;
	uqpair->max_io_size = spdk_min(uqpair->max_io_size, remote.max_io_size);
	for (uint32_t i = 0; i < uqpair->jetty_count; i++) {
		urma_status_t status;

		rc = spdk_urma_import_rjetty(uqpair->device, &remote, i, remote_data + offset,
					   &uqpair->target_jettys[i]);
		if (rc != 0) {
			goto out;
		}
		offset += remote.rjetty_lengths[i];
		if (uqpair->device->opts.transport_mode != URMA_TM_RC) {
			continue;
		}
		status = urma_bind_jetty(uqpair->jettys[i], uqpair->target_jettys[i]);
		if (status != URMA_SUCCESS && status != URMA_EEXIST) {
			SPDK_ERRLOG("URMA IO qpair %u on %s eid_index=%u jetty=%u: "
				    "urma_bind_jetty failed status=%d\n",
				    uqpair->qpair.id, uqpair->device->dev_name,
				    uqpair->device->eid_index, i, status);
			rc = -EIO;
			goto out;
		}
	}
out:
	free(local_data);
	free(remote_data);
	return rc;
}

static int
nvme_urma_post_rsp_receive(struct nvme_urma_rsp_rx_slot *slot)
{
	struct nvme_urma_qpair *uqpair = slot->qpair;
	urma_jfr_wr_t *bad_wr = NULL;
	urma_status_t status;

	if (!spdk_urma_rx_ref_post_begin(&slot->rx_ref, &uqpair->lifetime)) {
		return -ESHUTDOWN;
	}
	status = urma_post_jetty_recv_wr(uqpair->jettys[
			 (uint32_t)(slot - uqpair->capsule_rx_slots) % uqpair->jetty_count],
			 &slot->wr, &bad_wr);
	if (status != URMA_SUCCESS) {
		spdk_urma_rx_ref_post_failed(&slot->rx_ref, &uqpair->lifetime);
		SPDK_ERRLOG("URMA_DIAG role=initiator stage=recv_post owner=%p qid=%u "
			    "provider_status=%d bad_wr=%p\n",
			    uqpair, uqpair->qpair.id, status, bad_wr);
		return -EIO;
	}
	return 0;
}

static int
nvme_urma_capsule_resources_init(struct nvme_urma_qpair *uqpair)
{
	uint64_t slots = (uint64_t)uqpair->num_entries * uqpair->capsule_rx_width;
	urma_target_seg_t *tseg;
	int rc;

	if (uqpair->capsule_transport != SPDK_URMA_CAPSULE_TRANSPORT_URMA) {
		return 0;
	}
	if (slots == 0 || slots > UINT32_MAX ||
	    slots > (uint64_t)uqpair->jfrs[0]->jfr_cfg.depth * uqpair->jetty_count ||
	    (uqpair->capsule_rx_slots != NULL && slots > uqpair->capsule_rx_slots_cap)) {
		return -EINVAL;
	}
	if (uqpair->capsule_rx_slots == NULL) {
		/* CRs contain slot addresses. Retain the first allocation across reconnects. */
		uqpair->capsule_rx_slots_cap = (uint32_t)slots;
		uqpair->capsule_rx_slots = spdk_urma_alloc_capsule_slots(uqpair->capsule_rx_slots_cap,
								 sizeof(*uqpair->capsule_rx_slots));
	}
	uqpair->pending_rsps = calloc(uqpair->num_entries, sizeof(*uqpair->pending_rsps));
	if (uqpair->capsule_rx_slots == NULL || uqpair->pending_rsps == NULL) {
		return -ENOMEM;
	}
	uqpair->capsule_rx_count = (uint32_t)slots;
	if (pthread_mutex_init(&uqpair->pending_rsp_lock, NULL) != 0) {
		return -EIO;
	}
	uqpair->pending_rsp_lock_initialized = true;
	rc = spdk_nvme_urma_register_memory(uqpair->device->context,
			uqpair->capsule_rx_slots,
			uqpair->capsule_rx_slots_cap * sizeof(*uqpair->capsule_rx_slots),
			SPDK_NVME_URMA_MEM_HOST, &uqpair->capsule_rx_region);
	if (rc != 0) {
		return rc;
	}
	tseg = spdk_urma_memory_region_get_tseg(uqpair->capsule_rx_region);
	for (uint32_t i = 0; i < uqpair->capsule_rx_count; i++) {
		struct nvme_urma_rsp_rx_slot *slot = &uqpair->capsule_rx_slots[i];

		slot->cqe.type = NVME_URMA_CQE_CAPSULE_RX;
		slot->cqe.owner = slot;
		slot->qpair = uqpair;
		slot->sge.addr = (uint64_t)&slot->frame;
		slot->sge.len = sizeof(slot->frame);
		slot->sge.tseg = tseg;
		slot->wr.src.sge = &slot->sge;
		slot->wr.src.num_sge = 1;
		slot->wr.user_ctx = (uint64_t)&slot->cqe;
		if (nvme_urma_post_rsp_receive(slot) != 0) {
			return -EIO;
		}
	}
	return 0;
}

static void
nvme_urma_capsule_resources_fini(struct nvme_urma_qpair *uqpair)
{
	spdk_nvme_urma_unregister_memory(uqpair->capsule_tx_region);
	uqpair->capsule_tx_region = NULL;
	for (uint32_t i = 0; i < uqpair->capsule_tx_slots_cap; i++) {
		assert(!__atomic_load_n(&uqpair->capsule_tx_slots[i].busy, __ATOMIC_ACQUIRE));
	}
	spdk_nvme_urma_unregister_memory(uqpair->capsule_rx_region);
	uqpair->capsule_rx_region = NULL;
	if (uqpair->pending_rsp_lock_initialized) {
		pthread_mutex_destroy(&uqpair->pending_rsp_lock);
		uqpair->pending_rsp_lock_initialized = false;
	}
	free(uqpair->pending_rsps);
	uqpair->pending_rsps = NULL;
	uqpair->pending_rsp_head = 0;
	uqpair->pending_rsp_tail = 0;
	uqpair->pending_rsp_count = 0;
	uqpair->capsule_rx_count = 0;
	/* SE_Review #4: capsule_rx_slots 不在这里释放——slot 地址是已取出未处理
	 * 的 CR 的 user_ctx，旧连接的遗留 CR 排干前必须保持可解引用；
	 * 交给 delete_io_qpair 在 qpair 销毁时释放。 */
}

static int
nvme_urma_tx_pool_init(struct nvme_urma_qpair *uqpair)
{
	if (uqpair->num_entries == 0) {
		return -EINVAL;
	}
	if (uqpair->capsule_tx_region != NULL) {
		return 0;
	}
	if (uqpair->capsule_tx_slots == NULL) {
		uqpair->capsule_tx_slots = spdk_urma_alloc_capsule_slots(uqpair->num_entries,
								 sizeof(*uqpair->capsule_tx_slots));
		if (uqpair->capsule_tx_slots == NULL) {
			return -ENOMEM;
		}
		uqpair->capsule_tx_slots_cap = uqpair->num_entries;
		for (uint32_t i = 0; i < uqpair->capsule_tx_slots_cap; i++) {
			uqpair->capsule_tx_slots[i].cqe.type = NVME_URMA_CQE_BUFFERED_TX;
			uqpair->capsule_tx_slots[i].cqe.owner = &uqpair->capsule_tx_slots[i];
			uqpair->capsule_tx_slots[i].qpair = uqpair;
		}
	}
	return spdk_nvme_urma_register_memory(uqpair->device->context, uqpair->capsule_tx_slots,
					      uqpair->capsule_tx_slots_cap *
						  sizeof(*uqpair->capsule_tx_slots),
					      SPDK_NVME_URMA_MEM_HOST, &uqpair->capsule_tx_region);
}

static int
nvme_urma_send_cmd_capsule(struct nvme_urma_qpair *uqpair,
			   struct spdk_urma_capsule_cmd_frame *frame)
{
	urma_sge_t sge = {
	    .addr = (uint64_t)frame,
	    .len = sizeof(frame->hdr) + frame->hdr.length,
	};
	struct nvme_urma_cmd_tx_slot *slot = NULL;
	urma_jfs_wr_t wr = {}, *bad_wr = NULL;
	urma_status_t status;
	uint32_t jetty_index = nvme_urma_next_jetty(uqpair);
	uint64_t post_start_tick = 0;
	bool trace = (frame->capsule.trace_flags & SPDK_URMA_STAGE_TRACE_PARENT) != 0;

	if (spdk_urma_validate_cmd(&frame->hdr, &frame->capsule) != 0) {
		return -EPROTO;
	}
	wr.opcode = URMA_OPC_SEND;
	wr.flag.bs.complete_enable = 1;
	wr.flag.bs.inline_flag = 1;
	wr.tjetty = uqpair->target_jettys[jetty_index];
	wr.user_ctx = (uint64_t)&uqpair->capsule_tx_cqe;
	/* Bonding providers need registered storage even for small admin commands. */
	if (strncmp(uqpair->device->dev_name, "bonding", 7) == 0 ||
	    sge.len > SPDK_URMA_CMD_BASE_FRAME_SIZE) {
		int rc = nvme_urma_tx_pool_init(uqpair);

		if (rc != 0) {
			return rc;
		}
		for (uint32_t i = 0; i < uqpair->capsule_tx_slots_cap; i++) {
			uint32_t index = uqpair->next_tx_slot++ % uqpair->capsule_tx_slots_cap;
			bool expected = false;

			if (__atomic_compare_exchange_n(&uqpair->capsule_tx_slots[index].busy,
							&expected, true, false, __ATOMIC_ACQ_REL,
							__ATOMIC_ACQUIRE)) {
				slot = &uqpair->capsule_tx_slots[index];
				break;
			}
		}
		if (slot == NULL) {
			return -EAGAIN;
		}
		memcpy(&slot->frame, frame, sge.len);
		sge.addr = (uint64_t)&slot->frame;
		sge.tseg = spdk_urma_memory_region_get_tseg(uqpair->capsule_tx_region);
		wr.flag.bs.inline_flag = 0;
		wr.user_ctx = (uint64_t)&slot->cqe;
	}
	wr.send.src.sge = &sge;
	wr.send.src.num_sge = 1;
	if (!spdk_urma_lifetime_try_get(&uqpair->lifetime)) {
		if (slot != NULL) {
			__atomic_store_n(&slot->busy, false, __ATOMIC_RELEASE);
		}
		return -ESHUTDOWN;
	}
	if (trace) {
		post_start_tick = spdk_get_ticks();
	}
	if (slot != NULL) {
		slot->post_start_tick = post_start_tick;
	}
	status = urma_post_jetty_send_wr(uqpair->jettys[jetty_index], &wr, &bad_wr);
	if (trace) {
		/* A SEND CR can release/reuse slot before post returns. Use the caller's
		 * frame here and do not write slot after publishing the WR. */
		const struct spdk_diag_field fields[] = {
			{"trace_seq", frame->capsule.trace_seq, false},
			{"qid", uqpair->qpair.id, false},
			{"cid", frame->capsule.cmd.cid, false},
			{"post_start_tick", post_start_tick, false},
			{"post_end_tick", spdk_get_ticks(), false},
			{"initiator_hz", spdk_get_ticks_hz(), false},
			{"jetty", jetty_index, false},
			{"send_jfc", uqpair->send_jfc_index, false},
			{"registered", slot != NULL, false},
			{"status", status, false},
		};
		spdk_diag_record("URMA_CHILD_CMD_POST", fields, SPDK_COUNTOF(fields), NULL, NULL, NULL, NULL);
	}
	if (status != URMA_SUCCESS) {
		spdk_urma_lifetime_put(&uqpair->lifetime);
		if (slot != NULL) {
			__atomic_store_n(&slot->busy, false, __ATOMIC_RELEASE);
		}
		SPDK_ERRLOG("capsule SEND post failed: status=%d qid=%u cid=%u jetty=%u "
			    "send_jfc=%u queue_depth=%u/%u bad_wr=%p inline=%u bytes=%u tseg=%p\n",
			    status, uqpair->qpair.id, frame->capsule.cmd.cid, jetty_index,
			    uqpair->send_jfc_index, uqpair->qpair.queue_depth,
			    uqpair->num_entries, bad_wr, (unsigned)wr.flag.bs.inline_flag,
			    sge.len, sge.tseg);
		return -EIO;
	}
	return 0;
}

static enum spdk_nvme_urma_memory_type
nvme_urma_req_memory_type(const struct nvme_request *req)
{
	const char *id;

	if (req->payload.opts == NULL || req->payload.opts->memory_domain == NULL ||
	    req->payload.opts->memory_domain == spdk_memory_domain_get_system_domain()) {
		return SPDK_NVME_URMA_MEM_HOST;
	}
	id = spdk_memory_domain_get_dma_device_id(req->payload.opts->memory_domain);
	if (id != NULL && strcasestr(id, "cuda") != NULL) {
		return SPDK_NVME_URMA_MEM_CUDA;
	}
	if (id != NULL && strcasestr(id, "rocm") != NULL) {
		return SPDK_NVME_URMA_MEM_ROCM;
	}
	if (id != NULL && (strcasestr(id, "npu") != NULL || strcasestr(id, "ascend") != NULL)) {
		return SPDK_NVME_URMA_MEM_NPU;
	}
	return SPDK_NVME_URMA_MEM_XDS;
}

static int
nvme_urma_acquire_request_memory(struct nvme_urma_qpair *uqpair,
				 struct nvme_urma_req *ureq, void **addr)
{
	struct nvme_request *req = ureq->req;
	int rc;

	/* No application registration is retained: only SPDK-owned pages persist.
	 * Explicit whole-pool registrations were already adopted by the caller. */
	if (uqpair->qpair.id != 0 &&
	    (req->cmd.opc == SPDK_NVME_OPC_READ || req->cmd.opc == SPDK_NVME_OPC_WRITE)) {
		void *staged;

		rc = spdk_urma_host_staging_acquire(uqpair->device, req->payload.size,
				&ureq->staging_slot, &staged, &ureq->region);
		if (rc == 0) {
			ureq->bounce_buffer = staged;
			ureq->region_external = true;
			goto copy_payload;
		}
	}
	rc = spdk_urma_acquire_host_memory(uqpair->device->context, *addr,
					 req->payload.size, &ureq->region);
	if (rc != -EADDRINUSE) {
		return rc;
	}
	/* A partial overlap cannot grow a live grant. Own complete pages for
	 * this request, using the same allocator as the private capsule arrays.
	 * Normal disjoint or covered payloads retain the direct data path. */
	ureq->bounce_buffer = spdk_urma_alloc_capsule_slots(1, req->payload.size);
	if (ureq->bounce_buffer == NULL) {
		return -ENOMEM;
	}
copy_payload:
	if (spdk_nvme_opc_get_data_transfer(req->cmd.opc) & SPDK_NVME_DATA_HOST_TO_CONTROLLER) {
		uint64_t copy_start = spdk_get_ticks();

		memcpy(ureq->bounce_buffer, *addr, req->payload.size);
		__atomic_add_fetch(&g_timing.host_copy_in_ticks,
				   spdk_get_ticks() - copy_start, __ATOMIC_RELAXED);
		__atomic_add_fetch(&g_timing.host_copy_bytes, req->payload.size, __ATOMIC_RELAXED);
	}
	*addr = ureq->bounce_buffer;
	if (ureq->staging_slot != NULL) {
		return 0;
	}
	return spdk_urma_acquire_host_memory(uqpair->device->context, *addr,
					   req->payload.size, &ureq->region);
}

static void
nvme_urma_release_request_memory(struct nvme_urma_qpair *uqpair,
				 struct nvme_urma_req *ureq, const char *reason)
{
	if (ureq->cache_entry != NULL) {
		nvme_urma_reg_cache_release(ureq->cache_entry);
	} else if (!ureq->region_external) {
		nvme_urma_admin_region_diag(uqpair, ureq, "admin_region_release", reason);
		spdk_nvme_urma_unregister_memory(ureq->region);
	}
	if (ureq->staging_slot != NULL) {
		spdk_urma_host_staging_release(ureq->staging_slot);
	} else {
		free(ureq->bounce_buffer);
	}
}

static int
nvme_urma_qpair_submit_request(struct spdk_nvme_qpair *qpair, struct nvme_request *req)
{
	struct nvme_urma_qpair *uqpair = nvme_urma_qpair(qpair);
	struct nvme_urma_req *ureq;
	struct spdk_urma_msg_hdr hdr = {};
	struct spdk_urma_capsule_cmd capsule;
	void *addr = NULL;
	const char *submit_stage = "capsule_send";
	int rc;

	memset(&capsule, 0, SPDK_URMA_CMD_BASE_SIZE);
	if (qpair->queue_depth >= uqpair->num_entries) {
		return -EAGAIN;
	}
	if (req->payload.size != 0 && nvme_req_payload_type(req) != NVME_PAYLOAD_TYPE_CONTIG) {
		return -ENOTSUP;
	}
	ureq = calloc(1, sizeof(*ureq));
	if (ureq == NULL) {
		return -ENOMEM;
	}
	ureq->req = req;
	ureq->submit_tick = spdk_get_ticks();  /* total round-trip start */
	if (qpair->id && req->cmd.opc == SPDK_NVME_OPC_READ && req->payload.opts &&
	    req->payload.opts->size >= SPDK_SIZEOF(req->payload.opts, urma_sub_io_index) &&
	    req->payload.opts->urma_parent_trace_id) {
		ureq->parent_opts = req->payload.opts;
	}
	if (ureq->parent_opts || nvme_urma_stage_trace_threshold_ticks() != 0) {
		ureq->trace_seq = __atomic_add_fetch(&g_stage_trace_seq, 1, __ATOMIC_RELAXED);
	}
	/* Modified by Yin: submit 前分配唯一 cid，防 completion 匹配到错误 request。
	 * Modified By Yida (v3): 改用位图分配器保证 outstanding 的 cid 唯一。 */
	req->cmd.cid = nvme_urma_cid_alloc(uqpair);
	if ((uint32_t)req->cmd.cid >= uqpair->num_entries) {
		free(ureq);
		return -EAGAIN;
	}
	capsule.cmd = req->cmd;
	capsule.trace_seq = ureq->trace_seq;
	if (ureq->trace_seq != 0) {
		capsule.trace_flags = SPDK_URMA_STAGE_TRACE_REQUESTED;
		if (ureq->parent_opts) {
			capsule.trace_flags |= SPDK_URMA_STAGE_TRACE_PARENT;
		}
	}
	if (req->payload.size != 0) {
		capsule.cmd.dptr.sgl1.address = 0;
		capsule.cmd.dptr.sgl1.unkeyed.length = req->payload.size;
		capsule.cmd.dptr.sgl1.unkeyed.type = SPDK_NVME_SGL_TYPE_TRANSPORT_DATA_BLOCK;
		capsule.cmd.dptr.sgl1.unkeyed.subtype = SPDK_NVME_SGL_SUBTYPE_TRANSPORT;
		addr = (void *)((uintptr_t)req->payload.contig_or_cb_arg + req->payload.offset);
		/* Modified By Yida(v7): 整池注册采纳——应用预注册的连续大区（urma_perf
		 * 每 worker 一块 allocation）直接作为本 I/O 的 region：跳过 per-I/O
		 * register（W/reg 阶段），capsule.data.seg 携带全区描述，target 可整池
		 * import 一次。注册表按共享 urma_context 键控，同一 NIC 的 qpair 可复用；
		 * 采纳语义与 per-I/O 注册一致；region 生命周期由应用管理。 */
		ureq->region_external = false;
		ureq->cache_entry = NULL;
		ureq->region = spdk_nvme_urma_region_registry_find(uqpair->device->context,
				(uint64_t)addr, req->payload.size);
		if (ureq->region != NULL) {
			ureq->region_external = true;
			__atomic_add_fetch(&g_timing.cache_hit_count, 1, __ATOMIC_RELAXED);
		} else {
			/* Modified By Yida: check registration cache before doing a full register */
			uint64_t t_reg0 = spdk_get_ticks();
			struct nvme_urma_reg_entry *entry = NULL;
			enum spdk_nvme_urma_memory_type memory_type;

			memory_type = nvme_urma_req_memory_type(req);
			bool shared_host = strncmp(uqpair->device->dev_name, "bonding", 7) == 0 &&
					   memory_type == SPDK_NVME_URMA_MEM_HOST;
			/* Ordinary application buffers are only guaranteed to live until
			 * completion. Never keep their bonding grants in a qpair cache:
			 * another lane can immediately reuse the same allocator address. */
			bool cache_registration = !(shared_host ||
					nvme_urma_request_has_transient_payload(uqpair, req));

			if (cache_registration) {
				entry = nvme_urma_reg_cache_lookup(uqpair, addr, req->payload.size);
			}
			if (entry != NULL) {
				ureq->region = entry->region;
				ureq->cache_entry = entry;
				entry->refcount++;
				__atomic_add_fetch(&g_timing.cache_hit_count, 1, __ATOMIC_RELAXED);
			} else {
				submit_stage = "memory_register";
				if (shared_host) {
					rc = nvme_urma_acquire_request_memory(uqpair, ureq, &addr);
				} else {
					rc = spdk_nvme_urma_register_memory(
						     uqpair->device->context, addr, req->payload.size,
						     memory_type, &ureq->region);
				}
				if (rc != 0) {
					goto send_error;
				}
				if (cache_registration) {
					ureq->cache_entry = nvme_urma_reg_cache_insert(uqpair, addr,
							req->payload.size, ureq->region);
				}
				/* An uncached region (bond Admin/Connect or full cache) is released by
				 * the request's completion, submit-error or abort cleanup. */
				uint64_t t_reg1 = spdk_get_ticks();
				__atomic_add_fetch(&g_timing.reg_ticks, t_reg1 - t_reg0, __ATOMIC_RELAXED);
				__atomic_add_fetch(&g_timing.reg_count, 1, __ATOMIC_RELAXED);
			}
		}
		nvme_urma_admin_region_diag(uqpair, ureq, "admin_region_ready", "submit");
		if (!ureq->region_external && ureq->cache_entry == NULL) {
			capsule.data.flags |= SPDK_URMA_DATA_TRANSIENT;
		}
		capsule.data.seg = spdk_urma_memory_region_get_tseg(ureq->region)->seg;
		if (strncmp(uqpair->device->dev_name, "bonding", 7) == 0) {
			size_t length = sizeof(capsule.seg_ctx);

			submit_stage = "segment_context";
			rc = spdk_nvme_urma_memory_region_export(ureq->region, capsule.seg_ctx,
								 &length);
			if (rc != 0 || length <= sizeof(urma_seg_t)) {
				SPDK_ERRLOG("URMA bonding requires complete segment context: "
					    "device=%s rc=%d length=%zu\n",
					    uqpair->device->dev_name, rc, length);
				rc = rc != 0 ? rc : -ENOTSUP;
				goto send_error;
			}
			capsule.seg_ctx_length = length;
		}
		capsule.data.address = (uint64_t)addr;
		capsule.data.length = req->payload.size;
		capsule.data.chip_id = uqpair->device->opts.numa_affinity ?
					spdk_urma_memory_chip_id(addr) : SPDK_URMA_INVALID_CHIP_ID;
	}
	submit_stage = "capsule_send";
	hdr.magic = SPDK_URMA_WIRE_MAGIC;
	hdr.version = spdk_urma_wire_version_for(&uqpair->device->opts);
	hdr.type = SPDK_URMA_MSG_CAPSULE_CMD;
	hdr.length = SPDK_URMA_CMD_BASE_SIZE + capsule.seg_ctx_length;
	hdr.qid = qpair->id;
	/* TCP emits the contiguous frame with one write. Small raw capsules use inline
	 * SEND; bonding commands and larger frames use a registered TX slot owned
	 * until SEND completion, independently of the NVMe response. */
	if (uqpair->capsule_transport == SPDK_URMA_CAPSULE_TRANSPORT_URMA) {
		struct spdk_urma_capsule_cmd_frame frame;

		frame.hdr = hdr;
		memcpy(&frame.capsule, &capsule, hdr.length);

		ureq->send_start = spdk_get_ticks();
		rc = nvme_urma_send_cmd_capsule(uqpair, &frame);
	} else {
		uint8_t msg[sizeof(hdr) + sizeof(capsule)];

		memcpy(msg, &hdr, sizeof(hdr));
		memcpy(msg + sizeof(hdr), &capsule, hdr.length);
		ureq->send_start = spdk_get_ticks();  /* send-phase start */
		rc = nvme_urma_write_full(uqpair->fd, msg, sizeof(hdr) + hdr.length);
	}
	{
		uint64_t t_send1 = spdk_get_ticks();
		__atomic_add_fetch(&g_timing.send_ticks, t_send1 - ureq->send_start, __ATOMIC_RELAXED);
		__atomic_add_fetch(&g_timing.send_count, 1, __ATOMIC_RELAXED);
		/* Modified By Yida(v4): per-I/O send trace record
		 * Modified By Yida(v6): SPDK_URMA_TRACE=1 才采集，默认关闭 */
		if (nvme_urma_trace_enabled()) {
			uint64_t idx = __atomic_fetch_add(&g_tx_trace_idx, 1, __ATOMIC_RELAXED) %
				       NVME_URMA_TX_TRACE_SIZE;
			struct nvme_urma_tx_trace *rec = &g_tx_trace[idx];

			rec->submit_tick = ureq->submit_tick;
			rec->send_end_tick = t_send1;
			rec->length = req->payload.size;
			rec->qid = qpair->id;
			rec->cid = req->cmd.cid;
			rec->opcode = req->cmd.opc;
			rec->xfer = (uint8_t)spdk_nvme_opc_get_data_transfer(req->cmd.opc);
		}
	}
send_error:
	/* Registration can fail before a capsule exists on the wire. Keep the
	 * first error visible even in embedded users whose SPDK level is ERROR. */
	if (rc != 0) {
		SPDK_ERRLOG("URMA_DIAG role=initiator stage=%s owner=%p endpoint=%s:%s "
			    "device=%s qid=%u cid=%u opcode=%u fctype=%u data_len=%u "
			    "addr=%p rc=%d capsule_mode=%s\n", submit_stage, uqpair,
			    qpair->ctrlr->trid.traddr, qpair->ctrlr->trid.trsvcid,
			    uqpair->device->dev_name, qpair->id, req->cmd.cid, req->cmd.opc,
			    SPDK_URMA_DIAG_FCTYPE(req->cmd.opc, &req->cmd), req->payload.size,
			    addr, rc, spdk_urma_capsule_transport_name(uqpair->capsule_transport));
	}
	/* Review priority 2: submit-side correlation, including the return code.
	 * Without this line a missing cmd_received cannot be attributed to a
	 * local submit/post failure vs. a lost capsule on the wire. */
	if (SPDK_URMA_DIAG_ADMIN(qpair->id, req->cmd.opc, ureq->trace_seq != 0 ?
				 SPDK_URMA_STAGE_TRACE_REQUESTED : 0)) {
		SPDK_NOTICELOG("URMA_DIAG role=initiator stage=cmd_submitted owner=%p qid=%u "
			       "cid=%u opcode=%u fctype=%u rc=%d capsule_mode=%s data_len=%u\n",
			       uqpair, qpair->id, req->cmd.cid, req->cmd.opc,
			       SPDK_URMA_DIAG_FCTYPE(req->cmd.opc, &req->cmd), rc,
			       uqpair->capsule_transport == SPDK_URMA_CAPSULE_TRANSPORT_URMA ?
			       "urma" : "tcp", req->payload.size);
	}
	if (rc != 0) {
		/* Modified By Yida: on send failure, release cache refcount if cached.
		 * Modified By Yida(v7): 整池采纳的 region_external 不 unregister。 */
		nvme_urma_release_request_memory(uqpair, ureq, "submit_error");
		/* Modified By Yida (v3): 归还 cid 位 */
		nvme_urma_cid_free(uqpair, req->cmd.cid);
		free(ureq);
		return rc;
	}
	TAILQ_INSERT_TAIL(&uqpair->outstanding, ureq, link);
	qpair->queue_depth++;
	return 0;
}

static int
nvme_urma_complete_response(struct nvme_urma_qpair *uqpair,
			    const struct spdk_urma_capsule_rsp *rsp, uint64_t received_tick,
			    uint64_t process_tick)
{
	struct spdk_nvme_qpair *qpair = &uqpair->qpair;
	struct nvme_urma_req *ureq;
	uint64_t t_rel0, t_rel1, t_total1;
	uint64_t roundtrip_ticks, threshold_ticks;

	TAILQ_FOREACH(ureq, &uqpair->outstanding, link) {
		if (ureq->req->cmd.cid == rsp->cpl.cid) {
			break;
		}
	}
	if (ureq == NULL) {
		SPDK_ERRLOG("process_completions: no matching ureq for cid=%u\n",
			    rsp->cpl.cid);
		return -EPROTO;
	}
	TAILQ_REMOVE(&uqpair->outstanding, ureq, link);
	qpair->queue_depth--;
	/* Review priority 2: positive CID-match evidence.  target response_post
	 * rc=0 only proves the bytes left the target; this line proves master
	 * received, parsed and matched them to the outstanding request. */
	if (SPDK_URMA_DIAG_ADMIN(rsp->cpl.sqid, ureq->req->cmd.opc, rsp->stage.flags)) {
		SPDK_NOTICELOG("URMA_DIAG role=initiator stage=rsp_matched owner=%p qid=%u "
			       "cid=%u opcode=%u fctype=%u sct=%u sc=%u\n", uqpair,
			       rsp->cpl.sqid, rsp->cpl.cid, ureq->req->cmd.opc,
			       SPDK_URMA_DIAG_FCTYPE(ureq->req->cmd.opc, &ureq->req->cmd),
			       rsp->cpl.status.sct, rsp->cpl.status.sc);
	}
	nvme_urma_cid_free(uqpair, ureq->req->cmd.cid);
	t_rel0 = spdk_get_ticks();
	if (ureq->bounce_buffer != NULL && !spdk_nvme_cpl_is_error(&rsp->cpl) &&
	    (spdk_nvme_opc_get_data_transfer(ureq->req->cmd.opc) &
	     SPDK_NVME_DATA_CONTROLLER_TO_HOST)) {
		void *dest = (void *)((uintptr_t)ureq->req->payload.contig_or_cb_arg +
				     ureq->req->payload.offset);
		uint64_t copy_start = spdk_get_ticks();

		memcpy(dest, ureq->bounce_buffer, ureq->req->payload.size);
		__atomic_add_fetch(&g_timing.host_copy_out_ticks,
				   spdk_get_ticks() - copy_start, __ATOMIC_RELAXED);
		__atomic_add_fetch(&g_timing.host_copy_bytes,
				   ureq->req->payload.size, __ATOMIC_RELAXED);
	}
	nvme_urma_release_request_memory(uqpair, ureq, "completion");
	t_rel1 = spdk_get_ticks();
	__atomic_add_fetch(&g_timing.release_ticks, t_rel1 - t_rel0, __ATOMIC_RELAXED);
	__atomic_add_fetch(&g_timing.release_count, 1, __ATOMIC_RELAXED);
	t_total1 = spdk_get_ticks();
	roundtrip_ticks = t_total1 - ureq->submit_tick;
	__atomic_add_fetch(&g_timing.total_ticks, roundtrip_ticks, __ATOMIC_RELAXED);
	__atomic_add_fetch(&g_timing.total_count, 1, __ATOMIC_RELAXED);
	threshold_ticks = nvme_urma_stage_trace_threshold_ticks();
	const struct spdk_nvme_ns_cmd_ext_io_opts *opts = ureq->parent_opts;
	if (ureq->trace_seq && (opts || (urma_stage_mode() == URMA_STAGE_LEGACY &&
						 threshold_ticks && roundtrip_ticks >= threshold_ticks))) {
		const struct spdk_urma_stage_trace *stage = &rsp->stage;
		const struct spdk_nvme_cmd *cmd = &ureq->req->cmd;
		uint64_t initiator_hz = spdk_get_ticks_hz();
		uint64_t roundtrip_us = nvme_urma_ticks_to_us(roundtrip_ticks,
					  initiator_hz);
		uint64_t target_us = 0, rx_buffer_us = 0, buffer_exec_us = 0;
		uint64_t bdev_us = 0, bdev_post_us = 0, data_us = 0;
		uint64_t residual_us = roundtrip_us;
		uint64_t pre_send_us = nvme_urma_ticks_to_us(
					       ureq->send_start - ureq->submit_tick, initiator_hz);
		uint64_t release_us = nvme_urma_ticks_to_us(t_rel1 - t_rel0, initiator_hz);
		uint64_t outside_us = 0;
		uint64_t completion_mono_ns = nvme_urma_monotonic_ns();
		/* Host-built command; cdw10/cdw11 are adjacent little-endian dwords. */
		uint64_t lba = (uint64_t)cmd->cdw10 | ((uint64_t)cmd->cdw11 << 32);
		uint32_t blocks = (cmd->cdw12 & 0xffffu) + 1;
		bool valid = stage->trace_seq == ureq->trace_seq &&
			     (stage->flags & SPDK_URMA_STAGE_TRACE_COMPLETE) != 0 &&
			     stage->target_ticks_hz != 0 &&
			     stage->rx_tick <= stage->buffer_tick &&
			     stage->buffer_tick <= stage->exec_tick &&
			     stage->exec_tick <= stage->bdev_cpl_tick &&
			     stage->bdev_cpl_tick <= stage->data_post_tick &&
			     stage->data_post_tick <= stage->data_cpl_tick;

		if (valid) {
			target_us = nvme_urma_ticks_to_us(stage->data_cpl_tick - stage->rx_tick,
						       stage->target_ticks_hz);
			rx_buffer_us = nvme_urma_ticks_to_us(stage->buffer_tick - stage->rx_tick,
							  stage->target_ticks_hz);
			buffer_exec_us = nvme_urma_ticks_to_us(stage->exec_tick - stage->buffer_tick,
							      stage->target_ticks_hz);
			bdev_us = nvme_urma_ticks_to_us(stage->bdev_cpl_tick - stage->exec_tick,
						      stage->target_ticks_hz);
			bdev_post_us = nvme_urma_ticks_to_us(stage->data_post_tick -
							 stage->bdev_cpl_tick,
							 stage->target_ticks_hz);
			data_us = nvme_urma_ticks_to_us(stage->data_cpl_tick - stage->data_post_tick,
						      stage->target_ticks_hz);
			residual_us = roundtrip_us > target_us ? roundtrip_us - target_us : 0;
			outside_us = residual_us > pre_send_us + release_us ?
				     residual_us - pre_send_us - release_us : 0;
		}
		do {
			const struct spdk_diag_field fields[] = {
			    {"trace_seq", (uint64_t)(ureq->trace_seq), false},
			    {"qid", (uint64_t)(uqpair->qpair.id), false},
			    {"cid", (uint64_t)(cmd->cid), false},
			    {"opcode", (uint64_t)(cmd->opc), false},
			    {"lba", (uint64_t)(lba), false},
			    {"blocks", (uint64_t)(blocks), false},
			    {"roundtrip_us", (uint64_t)(roundtrip_us), false},
			    {"completion_mono_ns", (uint64_t)(completion_mono_ns), false},
			    {"initiator_submit_tick", (uint64_t)(ureq->submit_tick), false},
			    {"initiator_complete_tick", (uint64_t)(t_total1), false},
			    {"target_valid", (uint64_t)(valid ? 1u : 0u), false},
			    {"target_lcore", (uint64_t)(stage->target_lcore), false},
			    {"target_ticks_hz", (uint64_t)(stage->target_ticks_hz), false},
			    {"target_rx_tick", (uint64_t)(stage->rx_tick), false},
			    {"target_buffer_tick", (uint64_t)(stage->buffer_tick), false},
			    {"target_exec_tick", (uint64_t)(stage->exec_tick), false},
			    {"target_bdev_cpl_tick", (uint64_t)(stage->bdev_cpl_tick), false},
			    {"target_data_post_tick", (uint64_t)(stage->data_post_tick), false},
			    {"target_data_cpl_tick", (uint64_t)(stage->data_cpl_tick), false},
			    {"target_us", (uint64_t)(target_us), false},
			    {"rx_buffer_us", (uint64_t)(rx_buffer_us), false},
			    {"buffer_exec_us", (uint64_t)(buffer_exec_us), false},
			    {"bdev_us", (uint64_t)(bdev_us), false},
			    {"bdev_post_us", (uint64_t)(bdev_post_us), false},
			    {"data_us", (uint64_t)(data_us), false},
			    {"pre_send_us", (uint64_t)(pre_send_us), false},
			    {"release_us", (uint64_t)(release_us), false},
			    {"outside_us", (uint64_t)(outside_us), false},
			    {"residual_us", (uint64_t)(residual_us), false},
			    {"parent_trace_id", (uint64_t)(opts ? opts->urma_parent_trace_id : 0),
			     false},
			    {"vsegment_op_id", (uint64_t)(opts ? opts->urma_vsegment_op_id : 0),
			     false},
			    {"child_idx", (uint64_t)(opts ? opts->urma_child_index : 0), false},
			    {"sub_io_idx", (uint64_t)(opts ? opts->urma_sub_io_index : 0), false},
			    {"target_parent_trace",
			     (uint64_t)((unsigned)((stage->flags & SPDK_URMA_STAGE_TRACE_PARENT) !=
						   0)),
			     false},
			    {"rx_to_ready_us",
			     (uint64_t)(received_tick && received_tick <= t_total1
					    ? nvme_urma_ticks_to_us(t_total1 - received_tick,
								    initiator_hz)
					    : 0),
			     false},
			    {"rx_queue_us",
			     (uint64_t)(process_tick && received_tick &&
						process_tick >= received_tick
					    ? nvme_urma_ticks_to_us(process_tick - received_tick,
								    initiator_hz)
					    : 0),
			     false},
			    {"rx_process_us",
			     (uint64_t)(process_tick && process_tick <= t_total1
					    ? nvme_urma_ticks_to_us(t_total1 - process_tick,
								    initiator_hz)
					    : 0),
			     false},
			    {"rx_tick_valid",
			     (uint64_t)((unsigned)(received_tick != 0 &&
						   received_tick <= t_total1)),
			     false},
			};
			spdk_diag_record(opts ? "URMA_CHILD_IO" : "URMA_SLOW_IO", fields,
					 sizeof(fields) / sizeof(fields[0]), NULL, NULL, NULL,
					 NULL);
		} while (0);
	}
	if (urma_stage_mode() == URMA_STAGE_BUFFER && ureq->trace_seq != 0 &&
	    ureq->req->cmd.opc == SPDK_NVME_OPC_READ) {
		const struct spdk_urma_stage_trace *s = &rsp->stage;
		const struct spdk_nvme_cmd *cmd = &ureq->req->cmd;
		const struct urma_stage_record record = { .v = {
			ureq->trace_seq, qpair->id, cmd->cid, cmd->opc,
			(uint64_t)cmd->cdw10 | ((uint64_t)cmd->cdw11 << 32),
			(cmd->cdw12 & 0xffffu) + 1, spdk_get_ticks_hz(),
			ureq->submit_tick, ureq->send_start, t_rel0, t_rel1, t_total1,
			nvme_urma_monotonic_ns(), s->flags, s->target_lcore,
			s->target_ticks_hz, s->rx_tick, s->buffer_tick, s->exec_tick,
			s->bdev_cpl_tick, s->data_post_tick, s->data_cpl_tick, s->trace_seq, 0
		} };
		urma_stage_append(&record);
	}

	nvme_complete_request(ureq->req->cb_fn, ureq->req->cb_arg, qpair, ureq->req, &rsp->cpl);
	free(ureq);
	return 1;
}

static int
nvme_urma_queue_response(struct nvme_urma_qpair *uqpair,
			 const struct spdk_urma_capsule_rsp *rsp, uint64_t received_tick,
			 uint64_t process_tick)
{
	int rc = 0;

	pthread_mutex_lock(&uqpair->pending_rsp_lock);
	if (spdk_urma_lifetime_is_closing(&uqpair->lifetime)) {
		rc = -ESHUTDOWN;
	} else if (uqpair->pending_rsp_count == uqpair->num_entries) {
		SPDK_ERRLOG("pending response queue full: qid=%u cid=%u count=%u\n",
			    uqpair->qpair.id, rsp->cpl.cid, uqpair->pending_rsp_count);
		rc = -ENOSPC;
	} else {
		uqpair->pending_rsps[uqpair->pending_rsp_tail].rsp = *rsp;
		uqpair->pending_rsps[uqpair->pending_rsp_tail].received_tick = received_tick;
		uqpair->pending_rsps[uqpair->pending_rsp_tail].process_tick = process_tick;
		uqpair->pending_rsp_tail = (uqpair->pending_rsp_tail + 1) % uqpair->num_entries;
		uqpair->pending_rsp_count++;
	}
	pthread_mutex_unlock(&uqpair->pending_rsp_lock);
	return rc;
}

static int
nvme_urma_drain_queued_responses(struct nvme_urma_qpair *uqpair,
				 uint32_t max_completions)
{
	uint32_t completed = 0;
	int hard_err = 0;

	while (completed < max_completions) {
		struct nvme_urma_pending_response pending;
		bool found = false;
		int rc;

		pthread_mutex_lock(&uqpair->pending_rsp_lock);
		if (uqpair->pending_rsp_count != 0) {
			pending = uqpair->pending_rsps[uqpair->pending_rsp_head];
			uqpair->pending_rsp_head = (uqpair->pending_rsp_head + 1) %
						  uqpair->num_entries;
			uqpair->pending_rsp_count--;
			found = true;
		}
		pthread_mutex_unlock(&uqpair->pending_rsp_lock);
		if (!found) {
			break;
		}
		rc = nvme_urma_complete_response(uqpair, &pending.rsp, pending.received_tick,
						pending.process_tick);
		/* A response routed from a shared JFC transfers the original RX WR
		 * lifetime reference to this queue entry.  Keep the qpair alive until
		 * the owner has executed the completion handler. */
		spdk_urma_lifetime_put(&uqpair->lifetime);
		if (rc < 0) {
			hard_err = hard_err == 0 ? rc : hard_err;
			continue;
		}
		completed += rc;
	}
	return hard_err != 0 ? hard_err : (int)completed;
}

static void
nvme_urma_lifetime_close(struct nvme_urma_qpair *uqpair)
{
	/* Serialize close with cross-poller response routing.  A response that is
	 * already queued owns its RX WR reference; after the closing bit is set no
	 * new queue entry can be created. */
	if (uqpair->pending_rsp_lock_initialized) {
		pthread_mutex_lock(&uqpair->pending_rsp_lock);
	}
	spdk_urma_lifetime_close(&uqpair->lifetime);
	if (uqpair->pending_rsp_lock_initialized) {
		pthread_mutex_unlock(&uqpair->pending_rsp_lock);
	}
}

static struct nvme_urma_qpair *
nvme_urma_cr_owner_qpair(const struct nvme_urma_cqe_ctx *ctx)
{
	if (ctx->type == NVME_URMA_CQE_CAPSULE_TX) {
		return ctx->owner;
	}
	if (ctx->type == NVME_URMA_CQE_CAPSULE_RX) {
		return ((struct nvme_urma_rsp_rx_slot *)ctx->owner)->qpair;
	}
	if (ctx->type == NVME_URMA_CQE_BUFFERED_TX) {
		return ((struct nvme_urma_cmd_tx_slot *)ctx->owner)->qpair;
	}
	return NULL;
}

static void
nvme_urma_qpair_defer_error(struct nvme_urma_qpair *uqpair, int err)
{
	if (err == 0) {
		return;
	}
	SPDK_ERRLOG("capsule completion error routed to qpair qid=%u: err=%d\n",
		    uqpair->qpair.id, err);
	__atomic_store_n(&uqpair->deferred_error, err, __ATOMIC_RELEASE);
}

static int32_t
nvme_urma_process_capsule_cr_inner(struct nvme_urma_qpair *poller, const urma_cr_t *cr,
				   uint32_t *completed, bool *reference_transferred, uint64_t batch_tick)
{
	struct nvme_urma_cqe_ctx *ctx;
	struct nvme_urma_qpair *owner;
	uint64_t t_compl0 = spdk_get_ticks();

	if (spdk_urma_cr_is_fake(cr)) {
		return 0;
	}
	ctx = (void *)cr->user_ctx;
	if (ctx == NULL) {
		/* SE_Review #5: 无法归属的 CR 只能放弃整个 poller。 */
		SPDK_ERRLOG("capsule completion failed: status=%d user_ctx=NULL\n", cr->status);
		return -EIO;
	}
	owner = nvme_urma_cr_owner_qpair(ctx);
	if (owner == NULL) {
		SPDK_ERRLOG("capsule completion with unknown ctx type=%d\n", ctx->type);
		return -EPROTO;
	}
	if (ctx->type == NVME_URMA_CQE_BUFFERED_TX) {
		struct nvme_urma_cmd_tx_slot *slot = ctx->owner;

		if (slot->post_start_tick != 0) {
			const struct spdk_diag_field fields[] = {
				{"trace_seq", slot->frame.capsule.trace_seq, false},
				{"qid", owner->qpair.id, false},
				{"cid", slot->frame.capsule.cmd.cid, false},
				{"post_start_tick", slot->post_start_tick, false},
				{"cr_polled_tick", batch_tick, false},
				{"handler_tick", t_compl0, false},
				{"initiator_hz", spdk_get_ticks_hz(), false},
				{"send_jfc", owner->send_jfc_index, false},
				{"status", cr->status, false},
				{"s_r", cr->flag.bs.s_r, false},
			};
			/* Snapshot before releasing storage: response/CID reuse is unrelated
			 * to this SEND's lifetime. Error/flush CRs retain their status. */
			spdk_diag_record("URMA_CHILD_CMD_TX", fields, SPDK_COUNTOF(fields), NULL, NULL, NULL, NULL);
		}
		__atomic_store_n(&slot->busy, false, __ATOMIC_RELEASE);
	}
	if (cr->status != URMA_CR_SUCCESS) {
		if (spdk_urma_lifetime_is_closing(&owner->lifetime)) {
			return 0;
		}
		SPDK_ERRLOG("URMA_DIAG role=initiator stage=cr_error owner=%p poller=%p "
			    "qid=%u ctx_type=%d status=%d flags=0x%x s_r=%u "
			    "opcode_raw=%u len=%u local_id=%u tpn=%u user_ctx=%p\n",
			    owner, poller, owner->qpair.id, ctx->type, cr->status,
			    (unsigned)cr->flag.value, (unsigned)cr->flag.bs.s_r,
			    (unsigned)cr->opcode, cr->completion_len, cr->local_id, cr->tpn,
			    (void *)cr->user_ctx);
		/* SE_Review #5: 错误 CR 归属 owner，而不是恰好轮到它的 poller。 */
		nvme_urma_qpair_defer_error(owner, -EIO);
		return 0;
	}
	if (ctx->type == NVME_URMA_CQE_CAPSULE_TX || ctx->type == NVME_URMA_CQE_BUFFERED_TX) {
		if (spdk_urma_lifetime_is_closing(&owner->lifetime)) {
			return 0;
		}
		if (cr->flag.bs.s_r != 0) {
			SPDK_ERRLOG("URMA_DIAG role=initiator stage=tx_direction owner=%p "
				    "poller=%p qid=%u ctx_type=%d status=%d flags=0x%x "
				    "s_r=%u local_id=%u tpn=%u user_ctx=%p\n",
				    owner, poller, owner->qpair.id, ctx->type, cr->status,
				    (unsigned)cr->flag.value, (unsigned)cr->flag.bs.s_r,
				    cr->local_id, cr->tpn, (void *)cr->user_ctx);
			/* s_r denotes receive direction, not a peer-close notification.
			 * Preserve the existing failure policy while recording the anomaly. */
			nvme_urma_qpair_defer_error(owner, -ECONNRESET);
		}
		return 0;
	}
	if (ctx->type == NVME_URMA_CQE_CAPSULE_RX) {
		struct nvme_urma_rsp_rx_slot *slot = ctx->owner;
		struct spdk_urma_capsule_rsp_frame frame = slot->frame;
		int rc;

		if (spdk_urma_lifetime_is_closing(&owner->lifetime)) {
			return 0;
		}
		if (cr->flag.bs.s_r == 0 || cr->opcode != URMA_CR_OPC_SEND ||
		    cr->completion_len != (uint32_t)sizeof(frame)) {
			nvme_urma_qpair_defer_error(owner, -EPROTO);
			return 0;
		}
		uint64_t repost_start = (frame.capsule.stage.flags & SPDK_URMA_STAGE_TRACE_PARENT) ?
					spdk_get_ticks() : 0;
		rc = nvme_urma_post_rsp_receive(slot);
		uint64_t repost_done = repost_start ? spdk_get_ticks() : 0;
		if (rc != 0) {
			SPDK_ERRLOG("URMA_DIAG role=initiator stage=recv_repost owner=%p "
				    "poller=%p qid=%u rc=%d cr_status=%d\n", owner, poller,
				    owner->qpair.id, rc, cr->status);
			nvme_urma_qpair_defer_error(owner, rc);
			return 0;
		}
		if (frame.hdr.magic != SPDK_URMA_WIRE_MAGIC ||
		    frame.hdr.version != SPDK_URMA_WIRE_VERSION ||
		    frame.hdr.type != SPDK_URMA_MSG_CAPSULE_RSP ||
		    frame.hdr.length != sizeof(frame.capsule) ||
		    frame.hdr.qid != owner->qpair.id) {
			nvme_urma_qpair_defer_error(owner, -EPROTO);
			return 0;
		}
		if (frame.capsule.stage.flags & SPDK_URMA_STAGE_TRACE_PARENT) {
			uint32_t posted = 0;

			for (uint32_t i = 0; i < owner->capsule_rx_count; i++) {
				posted += spdk_urma_rx_ref_is_posted(&owner->capsule_rx_slots[i].rx_ref);
			}
			do {
				const struct spdk_diag_field fields[] = {
				    {"trace_seq", (uint64_t)(frame.capsule.stage.trace_seq), false},
				    {"qid", (uint64_t)(owner->qpair.id), false},
				    {"cid", (uint64_t)(frame.capsule.cpl.cid), false},
				    {"target_rx_tick", (uint64_t)(frame.capsule.stage.rx_tick),
				     false},
				    {"initiator_hz", (uint64_t)(spdk_get_ticks_hz()), false},
				    {"repost_start_tick", (uint64_t)(repost_start), false},
				    {"repost_done_tick", (uint64_t)(repost_done), false},
				    {"rx_depth", (uint64_t)(owner->capsule_rx_count), false},
				    {"rx_posted_snapshot", (uint64_t)(posted), false},
				};
				spdk_diag_record("URMA_CHILD_RXBUF", fields,
						 sizeof(fields) / sizeof(fields[0]), NULL, NULL,
						 NULL, NULL);
			} while (0);
		}
		__atomic_add_fetch(&g_timing.compl_ticks, spdk_get_ticks() - t_compl0,
				   __ATOMIC_RELAXED);
		__atomic_add_fetch(&g_timing.compl_count, 1, __ATOMIC_RELAXED);
		/* Review priority 2: master-side response arrival.  Together with
		 * rsp_matched this separates "never arrived" from "arrived but
		 * no CID match". */
		if (SPDK_URMA_DIAG_ADMIN(frame.hdr.qid, 0, frame.capsule.stage.flags)) {
			SPDK_NOTICELOG("URMA_DIAG role=initiator stage=rsp_received owner=%p "
				       "poller=%p qid=%u cid=%u sct=%u sc=%u cr_status=%d\n",
				       owner, poller, frame.hdr.qid, frame.capsule.cpl.cid,
				       frame.capsule.cpl.status.sct,
				       frame.capsule.cpl.status.sc, cr->status);
		}
		if (owner != poller) {
			rc = nvme_urma_queue_response(owner, &frame.capsule, batch_tick, t_compl0);
			if (rc < 0) {
				/* owner 的 pending 队列满是 owner 的故障，不是 poller 的。 */
				nvme_urma_qpair_defer_error(owner, rc);
				return 0;
			}
			*reference_transferred = true;
			return rc;
		}
		rc = nvme_urma_complete_response(owner, &frame.capsule, batch_tick, t_compl0);
		if (rc < 0) {
			return rc;
		}
		*completed += rc;
		return 0;
	}
	return -EPROTO;
}

static int32_t
nvme_urma_process_capsule_cr(struct nvme_urma_qpair *poller, const urma_cr_t *cr,
			     uint32_t *completed, uint64_t batch_tick)
{
	struct nvme_urma_cqe_ctx *ctx;
	struct nvme_urma_qpair *owner;
	bool reference_transferred = false;
	int32_t rc;

	if (spdk_urma_cr_is_fake(cr)) {
		return 0;
	}
	ctx = (void *)cr->user_ctx;
	if (ctx == NULL) {
		return -EIO;
	}
	owner = nvme_urma_cr_owner_qpair(ctx);
	if (owner == NULL) {
		return -EPROTO;
	}
	rc = nvme_urma_process_capsule_cr_inner(poller, cr, completed,
					       &reference_transferred, batch_tick);
	if (!reference_transferred) {
		spdk_urma_lifetime_put(&owner->lifetime);
	}
	return rc;
}

/* CRs in a single poll result have already reached the CPU together.
 * Use the same observation time even when an earlier callback delays dispatch. */
static int
nvme_urma_process_capsule_batch(struct nvme_urma_qpair *poller, urma_cr_t *cr, int count,
				uint32_t *completed)
{
	uint64_t batch_tick = count > 0 ? spdk_get_ticks() : 0;
	int first_error = 0;

	for (int i = 0; i < count; i++) {
		int rc = nvme_urma_process_capsule_cr(poller, &cr[i], completed, batch_tick);

		/* Drain the rest even on error to release each CR's lifetime reference. */
		if (rc != 0 && first_error == 0) {
			first_error = rc;
		}
	}
	return first_error;
}

/* Called while the shared receive-JFC lock is still held.  Claiming here
 * closes the otherwise unsafe window between removing a CR from the JFC and
 * transferring its lifetime reference to the completion handler. */
static bool
nvme_urma_prepare_recv_cr(urma_cr_t *cr, void *ctx_arg)
{
	struct nvme_urma_cqe_ctx *ctx;
	struct nvme_urma_rsp_rx_slot *slot;

	(void)ctx_arg;
	if (spdk_urma_cr_is_fake(cr)) {
		return true;
	}
	ctx = (void *)cr->user_ctx;
	if (ctx == NULL || ctx->type != NVME_URMA_CQE_CAPSULE_RX) {
		return true;
	}
	slot = ctx->owner;
	if (!spdk_urma_rx_ref_claim(&slot->rx_ref)) {
		SPDK_ERRLOG("dropping duplicate/stale capsule receive CR user_ctx=%p\n",
			    (void *)cr->user_ctx);
		return false;
	}
	return true;
}

static int32_t
nvme_urma_process_capsule_completions(struct nvme_urma_qpair *uqpair,
				       uint32_t max_completions)
{
	uint32_t completed = 0;
	urma_cr_t cr[64];
	uint64_t requested_budget = (uint64_t)max_completions * 2 + 8;
	uint32_t budget = requested_budget > SPDK_COUNTOF(cr) ? SPDK_COUNTOF(cr) :
			  (uint32_t)requested_budget;
	int hard_err = 0;

	int pending = nvme_urma_drain_queued_responses(uqpair, max_completions);

	if (pending < 0) {
		return pending;
	}
	completed = pending;
	for (uint32_t j = 0; j < uqpair->device->send_jfc_count && completed < max_completions &&
	     hard_err == 0; j++) {
		int count = spdk_urma_device_poll_send_jfc(uqpair->device, j, budget, cr);
		if (count < 0) {
			hard_err = -EIO;
			break;
		}
		hard_err = nvme_urma_process_capsule_batch(uqpair, cr, count, &completed);
	}
	for (uint32_t j = 0; j < uqpair->device->recv_jfc_count && completed < max_completions &&
	     hard_err == 0; j++) {
		uint32_t remaining = max_completions - completed;
		uint32_t recv_budget = spdk_min(budget, remaining);
		int count = spdk_urma_device_poll_recv_jfc(uqpair->device, j, recv_budget, cr,
				nvme_urma_prepare_recv_cr, NULL);
		if (count < 0) {
			hard_err = -EIO;
			break;
		}
		hard_err = nvme_urma_process_capsule_batch(uqpair, cr, count, &completed);
	}
	if (hard_err == 0 && !spdk_urma_lifetime_is_closing(&uqpair->lifetime)) {
		int deferred = 0;

		/* 本轮路由给自己的错误在同一笔 poll 里就上报。 */
		deferred = __atomic_exchange_n(&uqpair->deferred_error, 0, __ATOMIC_ACQ_REL);
		if (deferred != 0) {
			hard_err = deferred;
		}
	}
	return hard_err != 0 ? hard_err : (int32_t)completed;
}

/* SE_Review #6: 与 target 的 nvmf_urma_check_lifetime_socket() 对称。URMA
 * capsule 模式下 SEND 成功后不保证再有 JFC 通知退出，target 若在发响应前
 * 消失，只能靠 bootstrap socket 的 EOF 发现。仅在零完成的空闲 poll 上调用，
 * 热路径不加 syscall。 */
static int
nvme_urma_check_lifetime_socket(struct nvme_urma_qpair *uqpair)
{
	int saved_errno;
	uint8_t byte;
	ssize_t rc;

	rc = recv(uqpair->fd, &byte, sizeof(byte), MSG_PEEK | MSG_DONTWAIT);
	if (rc > 0) {
		/* SEND/RECV 模式下 bootstrap socket 不应携带任何数据。 */
		return -EPROTO;
	}
	if (rc == 0) {
		SPDK_ERRLOG("URMA_DIAG role=initiator stage=socket_eof owner=%p qid=%u "
			    "endpoint=%s:%s fd=%d\n", uqpair, uqpair->qpair.id,
			    uqpair->qpair.ctrlr->trid.traddr, uqpair->qpair.ctrlr->trid.trsvcid,
			    uqpair->fd);
		return -ECONNRESET;
	}
	if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
		return 0;
	}
	saved_errno = errno;

	SPDK_ERRLOG("URMA_DIAG role=initiator stage=socket_error owner=%p qid=%u "
		    "endpoint=%s:%s fd=%d errno=%d\n", uqpair, uqpair->qpair.id,
		    uqpair->qpair.ctrlr->trid.traddr, uqpair->qpair.ctrlr->trid.trsvcid,
		    uqpair->fd, saved_errno);
	return -saved_errno;
}

static int32_t
nvme_urma_qpair_process_completions(struct spdk_nvme_qpair *qpair, uint32_t max_completions)
{
	struct nvme_urma_qpair *uqpair = nvme_urma_qpair(qpair);
	uint32_t completed = 0;
	int rc;

	if (max_completions == 0) {
		max_completions = UINT32_MAX;
	}
	if (!spdk_urma_lifetime_is_closing(&uqpair->lifetime)) {
		/* SE_Review #5: 消费别的 poller 线程路由过来的连接故障。 */
		int deferred = __atomic_exchange_n(&uqpair->deferred_error, 0, __ATOMIC_ACQ_REL);

		if (deferred != 0) {
			rc = deferred;
			goto fail;
		}
	}
	if (uqpair->capsule_transport == SPDK_URMA_CAPSULE_TRANSPORT_URMA) {
		rc = nvme_urma_process_capsule_completions(uqpair, max_completions);
		if (rc < 0) {
			goto fail;
		}
		completed = rc;
		if (completed == 0 && !spdk_urma_lifetime_is_closing(&uqpair->lifetime)) {
			/* SE_Review #6: 无完成可取时检查 bootstrap socket 的 EOF/错误。 */
			rc = nvme_urma_check_lifetime_socket(uqpair);
			if (rc < 0) {
				goto fail;
			}
		}
	} else {
		while (completed < max_completions) {
			struct spdk_urma_msg_hdr hdr;
			struct spdk_urma_capsule_rsp rsp;
			uint64_t t_compl0 = spdk_get_ticks();  /* completion-wait start */
			ssize_t recv_rc = recv(uqpair->fd, &hdr, sizeof(hdr), MSG_PEEK | MSG_DONTWAIT);

			if (recv_rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
				break;
			}
			if (recv_rc == 0) {
				rc = -ECONNRESET;
				goto fail;
			}
			if (recv_rc < 0) {
				rc = -errno;
				goto fail;
			}
			if ((size_t)recv_rc < sizeof(hdr)) {
				break;
			}
			{
				int available = 0;

				if (ioctl(uqpair->fd, FIONREAD, &available) != 0) {
					rc = -errno;
					goto fail;
				}
				if ((size_t)available < sizeof(hdr) + hdr.length) {
					break;
				}
			}
			if (nvme_urma_read_full(uqpair->fd, &hdr, sizeof(hdr)) != 0 ||
			    hdr.magic != SPDK_URMA_WIRE_MAGIC ||
			    hdr.version != spdk_urma_wire_version_for(&uqpair->device->opts) ||
			    hdr.type != SPDK_URMA_MSG_CAPSULE_RSP || hdr.qid != qpair->id ||
			    hdr.length != sizeof(rsp) ||
			    nvme_urma_read_full(uqpair->fd, &rsp, sizeof(rsp)) != 0) {
				rc = -EPROTO;
				goto fail;
			}
			uint64_t received_tick = spdk_get_ticks(); /* complete TCP response in hand */
			__atomic_add_fetch(&g_timing.compl_ticks, received_tick - t_compl0,
					   __ATOMIC_RELAXED);
			__atomic_add_fetch(&g_timing.compl_count, 1, __ATOMIC_RELAXED);
			rc = nvme_urma_complete_response(uqpair, &rsp, received_tick, received_tick);
			if (rc < 0) {
				goto fail;
			}
			completed += rc;
		}
	}
	if (nvme_qpair_get_state(qpair) == NVME_QPAIR_CONNECTING) {
		/* Modified by Yin: 加 in_connect_poll 守卫，切断 connect_poll 互递归 */
		if (qpair->in_connect_poll) {
			return completed;
		}
		qpair->in_connect_poll = true;
		rc = nvme_fabric_qpair_connect_poll(qpair);
		qpair->in_connect_poll = false;
		if (rc == 0) {
			nvme_qpair_set_state(qpair, NVME_QPAIR_CONNECTED);
		} else if (rc != -EAGAIN) {
			goto fail;
		}
	}
	if (spdk_urma_lifetime_is_closing(&uqpair->lifetime)) {
		nvme_urma_qpair_flush(uqpair);
	}
	nvme_urma_qpair_try_disconnect_done(uqpair);
	return completed;

fail:
	/* SE_Review #4/场景C: 连接级故障必须走断开并返回 -ENXIO。此前直接把
	 * -ECONNRESET 等抛给上层：qpair 停在 ENABLED，teardown（#4）
	 * 无触发路径，标准重连例程只认 DISCONNECTED + -ENXIO，重连不可达。
	 * 对齐 nvme_tcp.c fail: 语义。 */
	SPDK_ERRLOG("URMA qpair %u: fatal rc=%d, disconnecting for reconnect\n",
		    qpair->id, rc);
	SPDK_ERRLOG("URMA_DIAG role=initiator stage=fatal owner=%p endpoint=%s:%s "
		    "qid=%u rc=%d fd=%d\n", uqpair, qpair->ctrlr->trid.traddr,
		    qpair->ctrlr->trid.trsvcid, qpair->id, rc, uqpair->fd);
	qpair->transport_failure_reason = SPDK_NVME_QPAIR_FAILURE_UNKNOWN;
	nvme_ctrlr_disconnect_qpair(qpair);
	return -ENXIO;
}

static void
nvme_urma_qpair_abort_reqs(struct spdk_nvme_qpair *qpair, uint32_t dnr)
{
	struct nvme_urma_qpair *uqpair = nvme_urma_qpair(qpair);
	struct nvme_urma_req *ureq, *tmp;
	struct spdk_nvme_cpl cpl = {};

	cpl.sqid = qpair->id;
	cpl.status.sct = SPDK_NVME_SCT_GENERIC;
	cpl.status.sc = SPDK_NVME_SC_ABORTED_SQ_DELETION;
	cpl.status.dnr = dnr;
	TAILQ_FOREACH_SAFE(ureq, &uqpair->outstanding, link, tmp) {
		TAILQ_REMOVE(&uqpair->outstanding, ureq, link);
		/* Modified By Yida (v3): 归还 cid 位 */
		nvme_urma_cid_free(uqpair, ureq->req->cmd.cid);
		/* Modified By Yida: release cache refcount, unregister only uncached.
		 * Modified By Yida(v7): 整池采纳的 region_external 不 unregister。 */
		nvme_urma_release_request_memory(uqpair, ureq, "abort");
		nvme_complete_request(ureq->req->cb_fn, ureq->req->cb_arg, qpair, ureq->req, &cpl);
		free(ureq);
	}
	qpair->queue_depth = 0;
}

static struct spdk_nvme_qpair *
nvme_urma_ctrlr_create_qpair(struct spdk_nvme_ctrlr *ctrlr, uint16_t qid, uint32_t qsize,
			     enum spdk_nvme_qprio qprio, uint32_t requests, bool async)
{
	struct nvme_urma_qpair *uqpair = calloc(1, sizeof(*uqpair));

	if (uqpair == NULL) {
		return NULL;
	}
	uqpair->fd = -1;
	uqpair->num_entries = qsize - 1;
	uqpair->capsule_tx_cqe.type = NVME_URMA_CQE_CAPSULE_TX;
	uqpair->capsule_tx_cqe.owner = uqpair;
	spdk_urma_lifetime_init(&uqpair->lifetime);
	/* Modified By Yida (v3): CID 位图按创建时 num_entries 分配；connect 阶段
	 * 只会向下收窄 num_entries，位图始终覆盖所有可能的 cid。 */
	if (uqpair->num_entries > 0) {
		uqpair->cid_bitmap = calloc((uqpair->num_entries + 7) / 8, 1);
		if (uqpair->cid_bitmap == NULL) {
			free(uqpair);
			return NULL;
		}
	}
	TAILQ_INIT(&uqpair->outstanding);
	if (nvme_qpair_init(&uqpair->qpair, qid, ctrlr, qprio, requests, async) != 0) {
		free(uqpair->cid_bitmap);
		free(uqpair);
		return NULL;
	}
	return &uqpair->qpair;
}

static struct spdk_nvme_qpair *
nvme_urma_ctrlr_create_io_qpair(struct spdk_nvme_ctrlr *ctrlr, uint16_t qid,
				const struct spdk_nvme_io_qpair_opts *opts)
{
	return nvme_urma_ctrlr_create_qpair(ctrlr, qid, opts->io_queue_size, opts->qprio,
					   opts->io_queue_requests, opts->async_mode);
}

static bool
nvme_urma_qpair_destroy_endpoints(struct nvme_urma_qpair *uqpair)
{
	bool destroyed = true;

#ifdef SPDK_CONFIG_URMA_RELIABILITY
	if (uqpair->rel_dev != NULL && !uqpair->rel_closed) {
		int rel_rc;

		(void)urma_rel_device_begin_stop(uqpair->rel_dev);
		rel_rc = urma_rel_device_close(uqpair->rel_dev);
		if (rel_rc != 0) {
			destroyed = false;
		} else {
			uqpair->rel_closed = true;
		}
	}
#endif
	for (uint32_t i = 0; i < uqpair->jetty_count; i++) {
		if (uqpair->target_jettys != NULL && uqpair->target_jettys[i] != NULL) {
			if (uqpair->device != NULL && uqpair->device->opts.transport_mode == URMA_TM_RC &&
			    uqpair->jettys != NULL && uqpair->jettys[i] != NULL) {
				(void)urma_unbind_jetty(uqpair->jettys[i]);
			}
			(void)urma_unimport_jetty(uqpair->target_jettys[i]);
			uqpair->target_jettys[i] = NULL;
		}
		if (uqpair->jettys != NULL && uqpair->jettys[i] != NULL) {
			if (urma_delete_jetty(uqpair->jettys[i]) != URMA_SUCCESS) {
				destroyed = false;
				continue;
			}
			uqpair->jettys[i] = NULL;
		}
		if (uqpair->jfrs != NULL && uqpair->jfrs[i] != NULL) {
			if (urma_delete_jfr(uqpair->jfrs[i]) != URMA_SUCCESS) {
				destroyed = false;
				continue;
			}
			uqpair->jfrs[i] = NULL;
		}
	}
	return destroyed;
}

static void
nvme_urma_qpair_release_transport(struct nvme_urma_qpair *uqpair)
{
	(void)nvme_urma_qpair_destroy_endpoints(uqpair);
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	if (uqpair->rel_dev != NULL) {
		urma_rel_device_destroy(uqpair->rel_dev);
		uqpair->rel_dev = NULL;
		uqpair->rel_closed = false;
	}
#endif
	free(uqpair->target_jettys);
	free(uqpair->jettys);
	free(uqpair->jfrs);
	uqpair->target_jettys = NULL;
	uqpair->jettys = NULL;
	uqpair->jfrs = NULL;
	uqpair->jetty_count = 0;
	nvme_urma_capsule_resources_fini(uqpair);
	if (uqpair->fd >= 0) {
		close(uqpair->fd);
	}
	uqpair->fd = -1;
	/* Modified By Yida: unregister all cached memory regions before closing the device */
	for (int i = 0; i < NVME_URMA_REG_CACHE_SIZE; i++) {
		struct nvme_urma_reg_entry *e = &uqpair->reg_cache[i];

		if (e->used) {
			spdk_nvme_urma_unregister_memory(e->region);
			e->used = false;
			e->refcount = 0;
			e->region = NULL;
		}
	}
	/* SE_Review #4: cid_bitmap 是 qpair 级资源（create_qpair 分配一次），
	 * 不能在断连时释放，否则下一轮 connect 的 CID 分配拿到 NULL；
	 * 交给 delete_io_qpair 释放。 */
	if (uqpair->device != NULL) {
		spdk_urma_device_close(uqpair->device);
		uqpair->device = NULL;
	}
}

static void
nvme_urma_qpair_flush(struct nvme_urma_qpair *uqpair)
{
	urma_jetty_attr_t attr = {
		.mask = JETTY_STATE,
		.state = URMA_JETTY_STATE_ERROR,
	};
	urma_cr_t completions[64];
	uint32_t completed = 0;

	for (uint32_t i = 0; i < uqpair->jetty_count; i++) {
		int count;

		if (uqpair->jettys == NULL || uqpair->jettys[i] == NULL) {
			continue;
		}
		(void)urma_modify_jetty(uqpair->jettys[i], &attr);
		do {
			count = urma_flush_jetty(uqpair->jettys[i], SPDK_COUNTOF(completions),
						 completions);
			(void)nvme_urma_process_capsule_batch(uqpair, completions, count, &completed);
		} while (count == SPDK_COUNTOF(completions));
	}
}

/*
 * udma's urma_flush_jetty() drains only the send queue.  Capsule receive WRs
 * therefore keep one lifetime reference per posted slot until their JFR is
 * destroyed.  Serialize with every shared receive-JFC poller, consume CRs
 * which were already queued, and destroy the endpoint only when the remaining
 * references are exactly those still owned by posted receive slots.
 */
static bool
nvme_urma_qpair_quiesce_receives(struct nvme_urma_qpair *uqpair)
{
	urma_cr_t completions[64];
	uint32_t completed = 0;
	uint32_t polled = 0;
	uint64_t posted = 0;

	if (uqpair->capsule_transport != SPDK_URMA_CAPSULE_TRANSPORT_URMA ||
	    uqpair->device == NULL || uqpair->capsule_rx_slots == NULL) {
		return spdk_urma_lifetime_refs(&uqpair->lifetime) == 0;
	}

	for (;;) {
		int count = 0;

		spdk_urma_device_lock_recv_jfcs(uqpair->device);
		for (uint32_t i = 0; i < uqpair->device->recv_jfc_count && count == 0; i++) {
			count = spdk_urma_device_poll_recv_jfc_locked(uqpair->device, i,
					SPDK_COUNTOF(completions), completions,
					nvme_urma_prepare_recv_cr, NULL);
		}
		if (count == 0) {
			break;
		}
		spdk_urma_device_unlock_recv_jfcs(uqpair->device);
		(void)nvme_urma_process_capsule_batch(uqpair, completions, count, &completed);
		polled += count;
		if (polled >= SPDK_URMA_RX_QUIESCE_BUDGET) {
			return false;
		}
	}

	for (uint32_t i = 0; i < uqpair->capsule_rx_count; i++) {
		posted += spdk_urma_rx_ref_is_posted(&uqpair->capsule_rx_slots[i].rx_ref);
	}
	if (!TAILQ_EMPTY(&uqpair->outstanding) ||
	    spdk_urma_lifetime_refs(&uqpair->lifetime) != posted) {
		spdk_urma_device_unlock_recv_jfcs(uqpair->device);
		return false;
	}

	/* delete_jfr() synchronously removes this qpair's receive queue.  Only now
	 * may its never-completed receive references be retired. */
	if (!nvme_urma_qpair_destroy_endpoints(uqpair)) {
		spdk_urma_device_unlock_recv_jfcs(uqpair->device);
		return false;
	}
	for (uint32_t i = 0; i < uqpair->capsule_rx_count; i++) {
		(void)spdk_urma_rx_ref_retire(&uqpair->capsule_rx_slots[i].rx_ref,
					      &uqpair->lifetime);
	}
	spdk_urma_device_unlock_recv_jfcs(uqpair->device);
	return spdk_urma_lifetime_refs(&uqpair->lifetime) == 0;
}

static void
nvme_urma_qpair_try_disconnect_done(struct nvme_urma_qpair *uqpair)
{
	struct spdk_nvme_qpair *qpair = &uqpair->qpair;

	if (nvme_qpair_get_state(qpair) != NVME_QPAIR_DISCONNECTING ||
	    !nvme_urma_qpair_quiesce_receives(uqpair)) {
		return;
	}
	nvme_urma_qpair_release_transport(uqpair);
	nvme_transport_ctrlr_disconnect_qpair_done(qpair);
}

static int
nvme_urma_ctrlr_connect_qpair(struct spdk_nvme_ctrlr *ctrlr, struct spdk_nvme_qpair *qpair)
{
	struct nvme_urma_ctrlr *uctrlr = SPDK_CONTAINEROF(ctrlr, struct nvme_urma_ctrlr, ctrlr);
	struct nvme_urma_qpair *uqpair = nvme_urma_qpair(qpair);
	int rc;

	/* SE_Review #4: 新一轮连接从干净的错误状态开始。 */
	__atomic_store_n(&uqpair->deferred_error, 0, __ATOMIC_RELAXED);
	if (spdk_urma_lifetime_refs(&uqpair->lifetime) != 0) {
		return -EBUSY;
	}
	if (spdk_urma_lifetime_is_closing(&uqpair->lifetime) &&
	    !spdk_urma_lifetime_try_reopen(&uqpair->lifetime)) {
		return -EBUSY;
	}
	uqpair->max_io_size = uctrlr->opts.max_io_size;
	rc = spdk_urma_device_open(&uctrlr->opts, &uqpair->device);
	if (rc != 0) {
		return rc;
	}
	uqpair->capsule_transport = uqpair->device->opts.capsule_transport;
	rc = nvme_urma_create_jetty(uqpair);
	if (rc != 0) {
		goto fail;
	}
	uqpair->fd = nvme_urma_connect_socket(&ctrlr->trid);
	if (uqpair->fd < 0) {
		rc = uqpair->fd;
		goto fail;
	}
	{
		/* SE_Review #3（对偶）: hello 交换是阻塞收发，target 异常时由
		 * 超时兜底，最坏阻塞 5s 而不是无限期卡住 initiator 线程。 */
		struct timeval tv = {.tv_sec = 5, .tv_usec = 0};

		setsockopt(uqpair->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		setsockopt(uqpair->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	}
	rc = nvme_urma_exchange_hello(uqpair);
	if (rc != 0) {
		goto fail;
	}
	rc = nvme_urma_capsule_resources_init(uqpair);
	if (rc != 0) {
		goto fail;
	}
	uctrlr->opts.max_io_size = spdk_min(uctrlr->opts.max_io_size, uqpair->max_io_size);
	rc = nvme_fabric_qpair_connect_async(qpair, uqpair->num_entries + 1);
	if (rc < 0) {
		goto fail;
	}
	return 0;

fail:
	nvme_urma_lifetime_close(uqpair);
	nvme_urma_qpair_flush(uqpair);
	if (nvme_urma_qpair_quiesce_receives(uqpair)) {
		nvme_urma_qpair_release_transport(uqpair);
	} else {
		SPDK_ERRLOG("qpair %u connect cleanup quarantined with refs=%" PRIu64 "\n",
			    qpair->id, spdk_urma_lifetime_refs(&uqpair->lifetime));
	}
	return rc;
}

static void
nvme_urma_ctrlr_disconnect_qpair(struct spdk_nvme_ctrlr *ctrlr, struct spdk_nvme_qpair *qpair)
{
	struct nvme_urma_qpair *uqpair = nvme_urma_qpair(qpair);

	nvme_urma_lifetime_close(uqpair);
	(void)nvme_urma_drain_queued_responses(uqpair, UINT32_MAX);
	nvme_urma_qpair_abort_reqs(qpair, qpair->abort_dnr);
	nvme_urma_qpair_flush(uqpair);
	nvme_urma_qpair_try_disconnect_done(uqpair);
}

static int
nvme_urma_ctrlr_delete_io_qpair(struct spdk_nvme_ctrlr *ctrlr, struct spdk_nvme_qpair *qpair)
{
	struct nvme_urma_qpair *uqpair = nvme_urma_qpair(qpair);

	nvme_urma_lifetime_close(uqpair);
	(void)nvme_urma_drain_queued_responses(uqpair, UINT32_MAX);
	nvme_urma_qpair_abort_reqs(qpair, qpair->abort_dnr);
	nvme_urma_qpair_flush(uqpair);
	if (!nvme_urma_qpair_quiesce_receives(uqpair)) {
		SPDK_ERRLOG("refusing to delete qpair %u with refs=%" PRIu64 "\n",
			    qpair->id, spdk_urma_lifetime_refs(&uqpair->lifetime));
		return -EBUSY;
	}
	nvme_urma_qpair_release_transport(uqpair);
	free(uqpair->cid_bitmap);
	uqpair->cid_bitmap = NULL;
	free(uqpair->capsule_rx_slots);
	uqpair->capsule_rx_slots = NULL;
	free(uqpair->capsule_tx_slots);
	uqpair->capsule_tx_slots = NULL;
	nvme_qpair_deinit(qpair);
	free(uqpair);
	return 0;
}

static struct spdk_nvme_ctrlr *
nvme_urma_ctrlr_construct(const struct spdk_nvme_transport_id *trid,
			  const struct spdk_nvme_ctrlr_opts *opts, void *devhandle)
{
	struct nvme_urma_ctrlr *uctrlr = calloc(1, sizeof(*uctrlr));

	spdk_diag_async_init();

	if (uctrlr == NULL) {
		return NULL;
	}
	uctrlr->ctrlr.opts = *opts;
	uctrlr->ctrlr.trid = *trid;
	spdk_urma_opts_init(&uctrlr->opts);
	if (nvme_ctrlr_construct(&uctrlr->ctrlr) != 0) {
		free(uctrlr);
		return NULL;
	}
	uctrlr->ctrlr.adminq = nvme_urma_ctrlr_create_qpair(&uctrlr->ctrlr, 0,
				       opts->admin_queue_size, 0, opts->admin_queue_size, true);
	if (uctrlr->ctrlr.adminq == NULL) {
		nvme_ctrlr_destruct_finish(&uctrlr->ctrlr);
		free(uctrlr);
		return NULL;
	}
	if (nvme_ctrlr_add_process(&uctrlr->ctrlr, 0) != 0) {
		nvme_urma_ctrlr_delete_io_qpair(&uctrlr->ctrlr, uctrlr->ctrlr.adminq);
		uctrlr->ctrlr.adminq = NULL;
		nvme_ctrlr_destruct_finish(&uctrlr->ctrlr);
		free(uctrlr);
		return NULL;
	}
	return &uctrlr->ctrlr;
}

static int
nvme_urma_ctrlr_destruct(struct spdk_nvme_ctrlr *ctrlr)
{
	struct nvme_urma_ctrlr *uctrlr = SPDK_CONTAINEROF(ctrlr, struct nvme_urma_ctrlr, ctrlr);

	if (ctrlr->adminq != NULL) {
		nvme_urma_ctrlr_delete_io_qpair(ctrlr, ctrlr->adminq);
	}
	nvme_ctrlr_destruct_finish(ctrlr);
	free(uctrlr);
	return 0;
}

static int nvme_urma_ctrlr_enable(struct spdk_nvme_ctrlr *ctrlr) { return 0; }
static int nvme_urma_qpair_reset(struct spdk_nvme_qpair *qpair) { return 0; }
static uint32_t nvme_urma_ctrlr_get_max_xfer_size(struct spdk_nvme_ctrlr *ctrlr)
{
	return SPDK_CONTAINEROF(ctrlr, struct nvme_urma_ctrlr, ctrlr)->opts.max_io_size;
}
static uint16_t nvme_urma_ctrlr_get_max_sges(struct spdk_nvme_ctrlr *ctrlr) { return 1; }

static int
nvme_urma_qpair_iterate_requests(struct spdk_nvme_qpair *qpair,
				 int (*iter_fn)(struct nvme_request *, void *), void *arg)
{
	struct nvme_urma_req *ureq;
	TAILQ_FOREACH(ureq, &nvme_urma_qpair(qpair)->outstanding, link) {
		int rc = iter_fn(ureq->req, arg);
		if (rc != 0) {
			return rc;
		}
	}
	return 0;
}

static int nvme_urma_qpair_authenticate(struct spdk_nvme_qpair *qpair) { return -ENOTSUP; }
static void nvme_urma_admin_qpair_abort_aers(struct spdk_nvme_qpair *qpair)
{
	nvme_urma_qpair_abort_reqs(qpair, 0);
}

static struct spdk_nvme_transport_poll_group *
nvme_urma_poll_group_create(void)
{
	return calloc(1, sizeof(struct nvme_urma_poll_group));
}

static int64_t
nvme_urma_poll_group_process_completions(struct spdk_nvme_transport_poll_group *tgroup,
		uint32_t completions_per_qpair, spdk_nvme_disconnected_qpair_cb disconnected_qpair_cb)
{
	struct spdk_nvme_qpair *qpair;
	int64_t total = 0;
	STAILQ_FOREACH(qpair, &tgroup->connected_qpairs, poll_group_stailq) {
		int rc = nvme_urma_qpair_process_completions(qpair, completions_per_qpair);
		if (rc < 0) {
			return rc;
		}
		total += rc;
	}
	return total;
}

static void
nvme_urma_poll_group_check_disconnected_qpairs(struct spdk_nvme_transport_poll_group *tgroup,
		spdk_nvme_disconnected_qpair_cb cb)
{
	struct spdk_nvme_qpair *qpair;
	STAILQ_FOREACH(qpair, &tgroup->disconnected_qpairs, poll_group_stailq) {
		cb(qpair, tgroup->group->ctx);
	}
}

static int nvme_urma_poll_group_destroy(struct spdk_nvme_transport_poll_group *tgroup)
{
	free(tgroup);
	return 0;
}

static int
nvme_urma_ctrlr_get_memory_domains(const struct spdk_nvme_ctrlr *ctrlr,
				   struct spdk_memory_domain **domains, int array_size)
{
	if (domains != NULL && array_size > 0) {
		const struct nvme_urma_qpair *uqpair = nvme_urma_qpair(ctrlr->adminq);
		domains[0] = uqpair->device != NULL ? uqpair->device->memory_domain :
			     spdk_memory_domain_get_system_domain();
	}
	return 1;
}

const struct spdk_nvme_transport_ops urma_ops = {
	.name = "URMA",
	.type = SPDK_NVME_TRANSPORT_URMA,
	.ctrlr_construct = nvme_urma_ctrlr_construct,
	.ctrlr_scan = nvme_fabric_ctrlr_scan,
	.ctrlr_destruct = nvme_urma_ctrlr_destruct,
	.ctrlr_enable = nvme_urma_ctrlr_enable,
	.ctrlr_set_reg_4 = nvme_fabric_ctrlr_set_reg_4,
	.ctrlr_set_reg_8 = nvme_fabric_ctrlr_set_reg_8,
	.ctrlr_get_reg_4 = nvme_fabric_ctrlr_get_reg_4,
	.ctrlr_get_reg_8 = nvme_fabric_ctrlr_get_reg_8,
	.ctrlr_set_reg_4_async = nvme_fabric_ctrlr_set_reg_4_async,
	.ctrlr_set_reg_8_async = nvme_fabric_ctrlr_set_reg_8_async,
	.ctrlr_get_reg_4_async = nvme_fabric_ctrlr_get_reg_4_async,
	.ctrlr_get_reg_8_async = nvme_fabric_ctrlr_get_reg_8_async,
	.ctrlr_get_max_xfer_size = nvme_urma_ctrlr_get_max_xfer_size,
	.ctrlr_get_max_sges = nvme_urma_ctrlr_get_max_sges,
	.ctrlr_create_io_qpair = nvme_urma_ctrlr_create_io_qpair,
	.ctrlr_delete_io_qpair = nvme_urma_ctrlr_delete_io_qpair,
	.ctrlr_connect_qpair = nvme_urma_ctrlr_connect_qpair,
	.ctrlr_disconnect_qpair = nvme_urma_ctrlr_disconnect_qpair,
	.ctrlr_get_memory_domains = nvme_urma_ctrlr_get_memory_domains,
	.qpair_abort_reqs = nvme_urma_qpair_abort_reqs,
	.qpair_reset = nvme_urma_qpair_reset,
	.qpair_submit_request = nvme_urma_qpair_submit_request,
	.qpair_process_completions = nvme_urma_qpair_process_completions,
	.qpair_iterate_requests = nvme_urma_qpair_iterate_requests,
	.qpair_authenticate = nvme_urma_qpair_authenticate,
	.admin_qpair_abort_aers = nvme_urma_admin_qpair_abort_aers,
	.poll_group_create = nvme_urma_poll_group_create,
	.poll_group_process_completions = nvme_urma_poll_group_process_completions,
	.poll_group_check_disconnected_qpairs = nvme_urma_poll_group_check_disconnected_qpairs,
	.poll_group_destroy = nvme_urma_poll_group_destroy,
};

SPDK_NVME_TRANSPORT_REGISTER(urma, &urma_ops);
SPDK_LOG_REGISTER_COMPONENT(nvme_urma)
