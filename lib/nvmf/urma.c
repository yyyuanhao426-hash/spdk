/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Huawei Technologies Co., Ltd.
 */

/* Experimental independent NVMe/URMA target transport.  TCP carries endpoint
 * descriptors and, when configured, NVMe capsules. The alternate capsule path
 * uses URMA SEND/RECV; payload bytes always use URMA READ/WRITE. */

#define SPDK_DIAG_SCOPE "urma_target"
#include "spdk_internal/diag_async.h"

#include "spdk/stdinc.h"
#include "spdk/log.h"
#include "spdk/thread.h"
#include "spdk/nvmf_transport.h"
#ifdef SPDK_CONFIG_URMA_RELIABILITY
#include "spdk_internal/urma_rel.h"
#endif
#include "spdk/string.h"
#include "spdk/json.h"
#include "spdk/trace.h"
#include "spdk_internal/trace_defs.h"
#include "spdk_internal/urma_lifetime.h"
#define URMA_STAGE_SIDE 2
#include "spdk_internal/urma_stage_buffer.h"

#include "nvmf_internal.h"
#include "transport.h"
#include "../nvme/nvme_urma_internal.h"

#include <netdb.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include "spdk_internal/iobuf_lease.h"
#include "spdk_internal/urma_push_profile.h"

/* Modified By Yida: Target-side memory registration cache */
#define NVMF_URMA_REG_CACHE_SIZE 128

/* Modified By Yida(v7): 远端段 import 缓存。capsule 每条 I/O 携带 initiator 的
 * 内存段描述 (urma_seg_t)，同一段反复 import/unimport 是纯开销：按 seg 字节
 * 缓存 import 结果（urma_target_seg_t），命中则本 I/O 完全不调 import，release
 * 也不 unimport。配合 initiator 整池注册（spdk_nvme_urma_register_memory_for_qpair
 * + urma_perf URMA_PERF_REGION_REG=1），capsule 每条 I/O 携带同一全区 seg →
 * 每个共享 context 只保留不同 seg 的一次 import，所有 endpoint 复用同一 UMMU 映射。
 * 约束：initiator 在 transport 存活期间不得 unregister 已缓存的 seg。
 * SPDK_URMA_IMPORT_CACHE=0 可关闭。 */
#define NVMF_URMA_IMPORT_BUCKETS 256

struct nvmf_urma_import_entry {
	urma_seg_t seg;
	void *context;
	uint32_t context_length;
	urma_target_seg_t *tseg;
	LIST_ENTRY(nvmf_urma_import_entry) link;
};
LIST_HEAD(nvmf_urma_import_bucket, nvmf_urma_import_entry);
/* Modified By Yida(v4): max capsules parsed per poll round. Bounded so JFC
 * completions for in-flight data still get polled promptly on bursts. */
#define NVMF_URMA_CAPSULE_BATCH 64
/* Keep connection health and response backpressure out of the JFC hot loop. */
#define NVMF_URMA_CONTROL_POLL_US 1000
#define NVMF_URMA_CONTROL_QPAIR_BUDGET 64
#define NVMF_URMA_RETRY_QPAIR_BUDGET 8
#define NVMF_URMA_RETRY_REQ_BUDGET 8

struct nvmf_urma_reg_entry {
	void *va;
	size_t len;
	struct spdk_nvme_urma_memory_region *region;
	bool used;
};

/* Modified By Yida(v3): target-side staged latency instrumentation, mirrors
 * lib/nvme/nvme_urma.c g_timing (tick accumulators + printf dump). Stages:
 * W4a parse capsule / W4b iobuf alloc / W5 import_seg / W6 register_memory /
 * W7 post WR / W8 JFC wait (pull) / W9 exec->completion (target request) /
 * C2H push JFC wait / W10 send_response / release (unreg+unimport). */
struct nvmf_urma_tgt_timing {
	uint64_t capsule_ticks;  /* W4a: read_full hdr+capsule */
	uint64_t capsule_n;
	uint64_t buffer_ticks;   /* W4b: capsule parsed -> buffers ready */
	uint64_t buffer_n;
	uint64_t import_ticks;   /* W5: urma_import_seg (cache miss only) */
	uint64_t import_n;
	uint64_t import_hits;    /* Modified By Yida(v7): W5 import 缓存命中数 */
	uint64_t reg_ticks;      /* W6: register_memory (cache miss only) */
	uint64_t reg_misses;
	uint64_t reg_hits;
	uint64_t post_ticks;     /* W7: urma_post_jetty_send_wr */
	uint64_t post_n;
	uint64_t jfc_ticks;      /* W8: WR posted -> JFC completion (incl. poller latency) */
	uint64_t jfc_n;
	uint64_t exec_ticks;     /* W9: spdk_nvmf_request_exec -> req_complete */
	uint64_t exec_n;
	uint64_t push_ticks;     /* C2H: push WR posted -> JFC completion */
	uint64_t push_n;
	uint64_t rsp_ticks;      /* W10: response TCP write or inline SEND post */
	uint64_t rsp_n;
	uint64_t release_ticks;  /* unregister (uncached) + urma_unimport_seg */
	uint64_t release_n;
	uint64_t total_ticks;    /* capsule parsed -> rsp written (target service time) */
	uint64_t total_n;
	/* Modified By Yida(v4): W4p — capsule queueing before parse. peek = first
	 * poll round whose MSG_PEEK saw the hdr; parse = t_parse0. Covers rcvbuf
	 * residency + poller interval. partial_n counts rounds where the hdr was
	 * visible but the capsule body was still in flight (FIONREAD gate bounced). */
	uint64_t peek_wait_ticks;
	uint64_t peek_wait_n;
	uint64_t partial_n;
};

static struct nvmf_urma_tgt_timing g_tgt_timing;

#define NVMF_URMA_TGT_ADD(field, val) \
	__atomic_add_fetch(&g_tgt_timing.field, (uint64_t)(val), __ATOMIC_RELAXED)
#define NVMF_URMA_TGT_INC(field) \
	__atomic_add_fetch(&g_tgt_timing.field, 1, __ATOMIC_RELAXED)
#define NVMF_URMA_TGT_STAGE(field, ticks) do { \
	NVMF_URMA_TGT_ADD(field ## _ticks, (ticks)); \
	NVMF_URMA_TGT_INC(field ## _n); \
} while (0)

/* Modified By Yida(v4): per-I/O receive trace for cross-machine correlation.
 * In TCP mode, peek is the first observation of the header and parse means the
 * complete capsule is read. In SEND/RECV mode both are the receive completion
 * processing tick. rsp is the response write/post return tick. Joined with the
 * initiator's send records by (qid, cid); comparing hosts requires clock sync.
 * Ring keeps the most recent N records; outstanding requests are far below N
 * so a wrapped record can never belong to an in-flight request. */
struct nvmf_urma_rx_trace {
	uint64_t peek_tick;
	uint64_t parse_tick;
	uint64_t rsp_tick;
	uint32_t length;
	uint16_t qid;
	uint16_t cid;
	uint8_t opcode;
	uint8_t xfer;
};

#define NVMF_URMA_RX_TRACE_SIZE 8192
static struct nvmf_urma_rx_trace g_rx_trace[NVMF_URMA_RX_TRACE_SIZE];
static uint64_t g_rx_trace_idx;

static void
nvmf_urma_timing_dump(void)
{
	uint64_t hz = spdk_get_ticks_hz();
	uint64_t capsule = __atomic_load_n(&g_tgt_timing.capsule_ticks, __ATOMIC_RELAXED);
	uint64_t cap_n = __atomic_load_n(&g_tgt_timing.capsule_n, __ATOMIC_RELAXED);
	uint64_t buffer = __atomic_load_n(&g_tgt_timing.buffer_ticks, __ATOMIC_RELAXED);
	uint64_t buf_n = __atomic_load_n(&g_tgt_timing.buffer_n, __ATOMIC_RELAXED);
	uint64_t imp = __atomic_load_n(&g_tgt_timing.import_ticks, __ATOMIC_RELAXED);
	uint64_t imp_n = __atomic_load_n(&g_tgt_timing.import_n, __ATOMIC_RELAXED);
	uint64_t reg = __atomic_load_n(&g_tgt_timing.reg_ticks, __ATOMIC_RELAXED);
	uint64_t miss = __atomic_load_n(&g_tgt_timing.reg_misses, __ATOMIC_RELAXED);
	uint64_t hit = __atomic_load_n(&g_tgt_timing.reg_hits, __ATOMIC_RELAXED);
	uint64_t post = __atomic_load_n(&g_tgt_timing.post_ticks, __ATOMIC_RELAXED);
	uint64_t post_n = __atomic_load_n(&g_tgt_timing.post_n, __ATOMIC_RELAXED);
	uint64_t jfc = __atomic_load_n(&g_tgt_timing.jfc_ticks, __ATOMIC_RELAXED);
	uint64_t jfc_n = __atomic_load_n(&g_tgt_timing.jfc_n, __ATOMIC_RELAXED);
	uint64_t exec = __atomic_load_n(&g_tgt_timing.exec_ticks, __ATOMIC_RELAXED);
	uint64_t exec_n = __atomic_load_n(&g_tgt_timing.exec_n, __ATOMIC_RELAXED);
	uint64_t push = __atomic_load_n(&g_tgt_timing.push_ticks, __ATOMIC_RELAXED);
	uint64_t push_n = __atomic_load_n(&g_tgt_timing.push_n, __ATOMIC_RELAXED);
	uint64_t rsp = __atomic_load_n(&g_tgt_timing.rsp_ticks, __ATOMIC_RELAXED);
	uint64_t rsp_n = __atomic_load_n(&g_tgt_timing.rsp_n, __ATOMIC_RELAXED);
	uint64_t rel = __atomic_load_n(&g_tgt_timing.release_ticks, __ATOMIC_RELAXED);
	uint64_t rel_n = __atomic_load_n(&g_tgt_timing.release_n, __ATOMIC_RELAXED);
	uint64_t tot = __atomic_load_n(&g_tgt_timing.total_ticks, __ATOMIC_RELAXED);
	uint64_t tot_n = __atomic_load_n(&g_tgt_timing.total_n, __ATOMIC_RELAXED);
	/* Modified By Yida(v4): W4p queueing before parse */
	uint64_t peek_wait = __atomic_load_n(&g_tgt_timing.peek_wait_ticks, __ATOMIC_RELAXED);
	uint64_t peek_n = __atomic_load_n(&g_tgt_timing.peek_wait_n, __ATOMIC_RELAXED);
	uint64_t partial = __atomic_load_n(&g_tgt_timing.partial_n, __ATOMIC_RELAXED);

	/* printf instead of SPDK_NOTICELOG, same reason as the initiator dump:
	 * nvmf_tgt's default log level filters NOTICE, printf always shows. */
	/* Modified By Yida: avg 一律先除 n 再乘系数，避免 ticks×1e9 溢出 uint64
	 * （64K/128K 的 W9 累计 2.3e10~1.1e11 ticks，旧式先乘后除打印出错的 avg） */
	printf("==== URMA target timing breakdown (hz=%lu) ====\n", hz);
	printf("  W4p peek->parse:     %lu ticks, n=%lu, avg=%lu ns (rcvbuf/poll queueing)\n",
	       peek_wait, peek_n, peek_n ? peek_wait / peek_n * 1000000000ULL / hz : 0);
	printf("  capsule splits (hdr seen, body pending): n=%lu\n", partial);
	printf("  W4a parse capsule:   %lu ticks, n=%lu, avg=%lu ns, total=%lu ms\n",
	       capsule, cap_n, cap_n ? capsule / cap_n * 1000000000ULL / hz : 0,
	       capsule * 1000 / hz);
	printf("  W4b iobuf alloc:     %lu ticks, n=%lu, avg=%lu ns, total=%lu ms\n",
	       buffer, buf_n, buf_n ? buffer / buf_n * 1000000000ULL / hz : 0,
	       buffer * 1000 / hz);
	printf("  W5 import_seg:       %lu ticks, n=%lu, avg=%lu ns, total=%lu ms\n",
	       imp, imp_n, imp_n ? imp / imp_n * 1000000000ULL / hz : 0,
	       imp * 1000 / hz);
	printf("  W5 cache_hit:        n=%lu, miss=%lu\n",
	       __atomic_load_n(&g_tgt_timing.import_hits, __ATOMIC_RELAXED), imp_n);
	printf("  W6 register (miss):  %lu ticks, n=%lu, avg=%lu ns, total=%lu ms\n",
	       reg, miss, miss ? reg / miss * 1000000000ULL / hz : 0,
	       reg * 1000 / hz);
	printf("  W6 cache_hit:        n=%lu, miss=%lu\n", hit, miss);
	printf("  W7 post WR:          %lu ticks, n=%lu, avg=%lu ns, total=%lu ms\n",
	       post, post_n, post_n ? post / post_n * 1000000000ULL / hz : 0,
	       post * 1000 / hz);
	printf("  W8 JFC wait (pull):  %lu ticks, n=%lu, avg=%lu ns, total=%lu ms\n",
	       jfc, jfc_n, jfc_n ? jfc / jfc_n * 1000000000ULL / hz : 0,
	       jfc * 1000 / hz);
	printf("  W9 exec->cpl (target):  %lu ticks, n=%lu, avg=%lu ns, total=%lu ms\n",
	       exec, exec_n, exec_n ? exec / exec_n * 1000000000ULL / hz : 0,
	       exec * 1000 / hz);
	printf("  push JFC wait (C2H): %lu ticks, n=%lu, avg=%lu ns, total=%lu ms\n",
	       push, push_n, push_n ? push / push_n * 1000000000ULL / hz : 0,
	       push * 1000 / hz);
	printf("  W10 send rsp:        %lu ticks, n=%lu, avg=%lu ns, total=%lu ms\n",
	       rsp, rsp_n, rsp_n ? rsp / rsp_n * 1000000000ULL / hz : 0,
	       rsp * 1000 / hz);
	printf("  release (unreg+unimport): %lu ticks, n=%lu, avg=%lu ns, total=%lu ms\n",
	       rel, rel_n, rel_n ? rel / rel_n * 1000000000ULL / hz : 0,
	       rel * 1000 / hz);
	printf("  TOTAL (parse->rsp):  %lu ticks, n=%lu, avg=%lu us, total=%lu ms\n",
	       tot, tot_n, tot_n ? tot / tot_n * 1000000ULL / hz : 0,
	       tot * 1000 / hz);
	urma_push_profile_dump(stdout);
	if (tot > 0) {
		printf("  breakdown: parse=%.1f%% buf=%.1f%% import=%.1f%% reg=%.1f%% post=%.1f%% jfc=%.1f%% exec=%.1f%% push=%.1f%% rsp=%.1f%% release=%.1f%%\n",
		       100.0 * capsule / tot, 100.0 * buffer / tot, 100.0 * imp / tot,
		       100.0 * reg / tot, 100.0 * post / tot, 100.0 * jfc / tot,
		       100.0 * exec / tot, 100.0 * push / tot, 100.0 * rsp / tot,
		       100.0 * rel / tot);
	}
	fflush(stdout);
}

static int
nvmf_urma_timing_dump_poller(void *ctx)
{
	nvmf_urma_timing_dump();
	return SPDK_POLLER_IDLE;
}

/* Modified By Yida(v6): per-I/O rx trace CSV 默认关闭（每轮最多 8192 行，刷屏）；
 * SPDK_URMA_TRACE=1 时才采集并 dump，聚合 breakdown 不受影响。 */
static int
nvmf_urma_trace_enabled(void)
{
	static int enabled = -1;

	if (enabled == -1) {
		const char *v = getenv("SPDK_URMA_TRACE");

		enabled = (v != NULL && v[0] == '1');
	}
	return enabled;
}

/* Modified By Yida(v4): dump the per-I/O receive trace as CSV. Called only at
 * round end (new connection resets) and transport destroy — never from the
 * periodic poller dump, which would flood the log. */
static void
nvmf_urma_rx_trace_dump(void)
{
	uint64_t total = __atomic_load_n(&g_rx_trace_idx, __ATOMIC_RELAXED);
	uint64_t n = total < NVMF_URMA_RX_TRACE_SIZE ? total : NVMF_URMA_RX_TRACE_SIZE;
	uint64_t start = total - n;

	if (!nvmf_urma_trace_enabled() || n == 0) {
		return;
	}
	printf("==== URMA rx trace (most recent %lu of %lu; peek/parse/rsp are target-local TSC) ====\n",
	       n, total);
	printf("seq,qid,cid,opcode,length,peek_tick,parse_tick,rsp_tick,peek_to_parse_ticks\n");
	for (uint64_t i = 0; i < n; i++) {
		const struct nvmf_urma_rx_trace *rec = &g_rx_trace[(start + i) % NVMF_URMA_RX_TRACE_SIZE];

		printf("%lu,%u,%u,%u,%u,%lu,%lu,%lu,%lu\n",
		       start + i, rec->qid, rec->cid, rec->opcode, rec->length,
		       rec->peek_tick, rec->parse_tick, rec->rsp_tick,
		       rec->parse_tick - rec->peek_tick);
	}
	fflush(stdout);
}

/* Modified By Yida(v3): target 是长驻进程，计数自启动起一直累加，多轮 urma_perf
 * （不同 iosize）的数据会混在一起没法按轮分析。每接受一条新连接（新一轮
 * urma_perf 开始）时，先把上一轮的最终累计 dump 出来再清零——日志里每轮独立成块。
 * urma_perf 的一轮会连续建 1 admin + N IO 条连接，工作 I/O 在全部连接就绪后才开始，
 * 所以 burst 内的多次 reset 都发生在测量之前，最后那次生效，setup 噪音也被清掉。 */
static void
nvmf_urma_timing_reset(void)
{
	if (__atomic_load_n(&g_tgt_timing.total_n, __ATOMIC_RELAXED) > 0) {
		printf("---- 新连接进入：以下为上一轮（自上次清零以来）的最终计时 ----\n");
		nvmf_urma_timing_dump();
	}
	/* Modified By Yida(v4): per-round per-I/O trace, cleared with the aggregates */
	nvmf_urma_rx_trace_dump();
	__atomic_store_n(&g_rx_trace_idx, 0, __ATOMIC_RELAXED);
	memset(&g_tgt_timing, 0, sizeof(g_tgt_timing));
}

enum nvmf_urma_req_state {
	NVMF_URMA_REQ_FREE = 0,
	NVMF_URMA_REQ_NEED_BUFFER,
	NVMF_URMA_REQ_PULLING,
	NVMF_URMA_REQ_EXECUTING,
	NVMF_URMA_REQ_PUSHING,
	NVMF_URMA_REQ_WAIT_TX,
};

struct nvmf_urma_transport;
struct nvmf_urma_poll_group;
struct nvmf_urma_qpair;

enum nvmf_urma_cqe_type {
	NVMF_URMA_CQE_DATA = 1,
	NVMF_URMA_CQE_CAPSULE_RX,
	NVMF_URMA_CQE_CAPSULE_TX,
	NVMF_URMA_CQE_BUFFERED_TX,
};

struct nvmf_urma_cqe_ctx {
	enum nvmf_urma_cqe_type type;
	void *owner;
};

struct nvmf_urma_cmd_rx_slot {
	uint64_t polled_tick;
	uint32_t polled_jfc;
	struct nvmf_urma_cqe_ctx cqe;
	struct nvmf_urma_qpair *qpair;
	struct spdk_urma_rx_ref rx_ref;
	struct spdk_urma_capsule_cmd_frame frame;
	urma_sge_t sge;
	urma_jfr_wr_t wr;
};

struct nvmf_urma_rsp_tx_slot {
	uint64_t post_tick;
	struct nvmf_urma_cqe_ctx cqe;
	struct nvmf_urma_qpair *qpair;
	bool busy;
	struct spdk_urma_capsule_rsp_frame frame;
};

#ifdef SPDK_CONFIG_URMA_RELIABILITY
#define NVMF_URMA_REL_CACHE_SIZE 8

struct nvmf_urma_rel_local_cache {
	void *addr;
	size_t length;
	urma_target_seg_t *handle;
	bool used;
};

struct nvmf_urma_rel_remote_cache {
	urma_seg_t seg;
	urma_target_seg_t *handle;
	bool used;
};

struct nvmf_urma_rel_deferred {
	urma_target_seg_t *local;
	urma_target_seg_t *remote;
	TAILQ_ENTRY(nvmf_urma_rel_deferred) link;
};
#endif

struct nvmf_urma_req {
	struct nvmf_urma_cqe_ctx cqe;
	struct spdk_nvmf_request req;
	struct spdk_iobuf_exchange exchange;
	union nvmf_h2c_msg cmd;
	union nvmf_c2h_msg rsp;
	struct spdk_urma_data_desc remote_data;
	urma_target_seg_t *remote_seg;
	/* remote_seg 保活于 transport 级 import 哈希表时，release 不得 unimport。 */
	bool remote_seg_cached;
	void *remote_seg_handle;
	uint32_t remote_seg_ctx_length;
	uint8_t remote_seg_ctx[SPDK_URMA_MAX_SEG_CTX_SIZE];
	struct spdk_nvme_urma_memory_region *local_region;
	bool local_region_external;
	/* Modified By Yida: cache entry when local_region is cached (NULL if uncached) */
	struct nvmf_urma_reg_entry *cache_entry; /* NULL if uncached */
	enum nvmf_urma_req_state state;
	/* Modified By Yida(v3): staged latency instrumentation */
	uint64_t start_tick;   /* capsule parsed; 0 = not a timed data request */
	uint64_t post_tick;    /* data WR posted (JFC wait start) */
	uint64_t exec_tick;    /* spdk_nvmf_request_exec called; 0 = not timed */
	/* Round 7 target stages echoed in the response. */
	struct spdk_urma_stage_trace stage_trace;
	uint64_t first_slot_wait_tick;
	/* Modified By Yida(v4): index into g_rx_trace for this I/O's per-I/O record */
	uint32_t trace_idx;
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	/* Logical handles owned by this request in reliability mode. */
	urma_target_seg_t *rel_local_seg;
	urma_target_seg_t *rel_remote_seg;
	bool rel_local_cached;
	bool rel_remote_cached;
	bool rel_waiting;
	bool rel_push;
	TAILQ_ENTRY(nvmf_urma_req) rel_link;
#endif
	TAILQ_ENTRY(nvmf_urma_req) link;
};

/* SE_Review #3: 非阻塞握手状态机。accept 出来的 socket 是非阻塞的，HELLO
 * 收发分两段增量推进（hdr 一段、endpoint desc 一段），避免组合结构体内部
 * padding 与对端字节流错位。 */
enum nvmf_urma_hs_state {
	NVMF_URMA_HS_RECV_HELLO,
	NVMF_URMA_HS_SEND_RSP,
	NVMF_URMA_HS_DONE,
};

#define NVMF_URMA_HANDSHAKE_TIMEOUT_S	5
#define NVMF_URMA_HANDSHAKE_POLL_US	1000

/* A stalled drain is retried and reported every 10 seconds.  The qpair stays
 * quarantined until URMA and software references actually reach zero. */
#define NVMF_URMA_DRAIN_TIMEOUT_S	10
#define NVMF_URMA_DRAIN_POLL_US		1000

struct nvmf_urma_qpair {
	struct spdk_nvmf_qpair qpair;
	struct nvmf_urma_poll_group *group;
	struct spdk_thread *thread;
	struct nvmf_urma_transport *transport;
	struct spdk_urma_device *device;
	urma_jetty_t **jettys;
	urma_target_jetty_t **target_jettys;
	urma_jfr_t **jfrs;
	uint32_t jetty_count;
	uint32_t next_jetty;
	uint32_t send_jfc_index;
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	struct urma_rel_device *rel_dev;
	urma_target_jetty_t *rel_target;
	bool rel_closed;
	TAILQ_HEAD(, nvmf_urma_req) rel_wait;
	TAILQ_HEAD(, nvmf_urma_rel_deferred) rel_deferred;
	struct nvmf_urma_rel_local_cache rel_local_cache[NVMF_URMA_REL_CACHE_SIZE];
	struct nvmf_urma_rel_remote_cache rel_remote_cache[NVMF_URMA_REL_CACHE_SIZE];
#endif
	int fd;
	char peer_addr[SPDK_NVMF_TRADDR_MAX_LEN + 1];
	char local_addr[SPDK_NVMF_TRADDR_MAX_LEN + 1];
	char service[SPDK_NVMF_TRSVCID_MAX_LEN + 1];
	uint32_t resource_count;
	uint32_t max_io_size;
	enum spdk_urma_capsule_transport capsule_transport;
	struct nvmf_urma_cqe_ctx capsule_tx_cqe;
	struct nvmf_urma_rsp_tx_slot *capsule_tx_slots;
	struct spdk_nvme_urma_memory_region *capsule_tx_region;
	uint32_t capsule_tx_count;
	uint32_t next_tx_slot;
	uint32_t pending_responses;
	struct nvmf_urma_cmd_rx_slot *capsule_rx_slots;
	struct spdk_nvme_urma_memory_region *capsule_rx_region;
	uint32_t capsule_rx_count;
	uint32_t capsule_rx_width; /* jetty/member destinations provisioned per command */
	enum nvmf_urma_hs_state hs_state;
	size_t hs_off0;
	size_t hs_off1;
	size_t hs_off2;
	size_t hs_remote_length;
	size_t hs_local_length;
	size_t hs_remote_rjetty_length;
	size_t hs_remote_rel_length;
	size_t hs_local_rjetty_length;
	size_t hs_local_rel_length;
	uint8_t *hs_remote_data;
	uint8_t *hs_local_data;
	uint64_t hs_deadline_tsc;
	struct spdk_poller *hs_poller;
	TAILQ_ENTRY(nvmf_urma_qpair) handshake_link;
	bool handshake_linked;
	struct spdk_urma_msg_hdr hs_hdr;
	struct spdk_urma_endpoint_desc hs_remote;
	struct {
		struct spdk_urma_msg_hdr hdr;
		struct spdk_urma_endpoint_desc local;
	} hs_rsp;
	struct nvmf_urma_req *reqs;
	/* Modified By Yida(v4): tick of the poll round that first MSG_PEEK'd the
	 * hdr currently at the head of rcvbuf; 0 = none. Kept across rounds while
	 * the capsule body is still in flight so peek->parse covers real queueing. */
	uint64_t pending_peek_tick;
	/* SE_Review #1: 断连排空状态机。qpair_fini 不再同步释放——等在途 WR 的
	 * CR、已转发的完成消息、缓冲等待全部落地后再真正 teardown。 */
	bool draining;
	struct spdk_urma_lifetime lifetime;
	uint64_t drain_deadline_tsc;
	struct spdk_poller *drain_poller;
	spdk_nvmf_transport_qpair_fini_cb fini_cb;	/* fini 回调在 free(uqpair) 之后触发，先存到这里 */
	void *fini_arg;
	/* Modified By Yida: target-side registration cache */
	struct nvmf_urma_reg_entry reg_cache[NVMF_URMA_REG_CACHE_SIZE];
	/* Remote segment imports are shared in the transport-level hash table. */
	TAILQ_HEAD(, nvmf_urma_req) free_reqs;
	TAILQ_HEAD(, nvmf_urma_req) working_reqs;
	TAILQ_ENTRY(nvmf_urma_qpair) link;
	TAILQ_ENTRY(nvmf_urma_qpair) retry_link;
	bool group_linked;
	bool retry_queued;
};

struct nvmf_urma_port {
	struct spdk_nvme_transport_id trid;
	int fd;
	TAILQ_ENTRY(nvmf_urma_port) link;
};

struct nvmf_urma_recv_probe {
	uint64_t previous_end_tick;
	uint64_t busy_start_tick;
	uint64_t busy_attempts;
};

struct nvmf_urma_poll_group {
	struct spdk_nvmf_transport_poll_group group;
	TAILQ_HEAD(, nvmf_urma_qpair) qpairs;
	TAILQ_HEAD(, nvmf_urma_qpair) retry_qpairs;
	struct spdk_poller *control_poller;
	struct nvmf_urma_recv_probe *recv_probes;
	uint32_t qpair_count;
	uint32_t retry_qpair_count;
	uint32_t worker_index;
	TAILQ_ENTRY(nvmf_urma_poll_group) link;
};

static int nvmf_urma_control_poll(void *arg);

struct nvmf_urma_pool_region {
	struct spdk_nvme_urma_memory_region *region;
	TAILQ_ENTRY(nvmf_urma_pool_region) link;
};

struct nvmf_urma_transport {
	struct spdk_nvmf_transport transport;
	struct spdk_urma_transport_opts urma_opts;
	struct spdk_urma_device *device;
	struct spdk_poller *accept_poller;
	/* Modified By Yida(v3): optional periodic staged-latency dump */
	struct spdk_poller *dump_poller;
	TAILQ_HEAD(, nvmf_urma_port) ports;
	TAILQ_HEAD(, nvmf_urma_poll_group) poll_groups;
	TAILQ_HEAD(, nvmf_urma_pool_region) pool_regions;
	TAILQ_HEAD(, nvmf_urma_qpair) pending_handshakes;
	bool destroying;
	struct nvmf_urma_import_bucket import_cache[NVMF_URMA_IMPORT_BUCKETS];
	pthread_rwlock_t import_cache_lock;
	uint32_t next_worker_index;
	uint32_t worker_count;
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	bool rel_enabled;
#endif
};

struct nvmf_urma_json_opts {
	char *dev_name;
	char *trans_mode;
	char *capsule_transport;
	int32_t active_port;
	uint32_t eid_index;
	uint32_t jfc_count;
	uint32_t send_jfc_count;
	uint32_t recv_jfc_count;
	uint32_t jfc_depth;
	uint32_t jetty_count;
	uint32_t num_jetty_per_ep;
	uint32_t jetty_depth;
	int32_t priority;
	char *tp_type;
	bool bonding_balance;
	bool bonding_multipath;
	bool numa_affinity;
	bool reliability_enable;
	uint32_t reliability_send_jettys;
	bool reliability_probe;
	uint32_t reliability_send_timeout_ms;
};

/* Defined with the qpair drain state machine near the end of this file; used
 * by accept_reject() when the HELLO_RSP RX-readiness barrier already posted
 * command receive WRs on a connection that is being torn down. */
static void nvmf_urma_accept_reject_drain(struct nvmf_urma_qpair *uqpair);

static const struct spdk_json_object_decoder g_urma_opts_decoder[] = {
	{"dev_name", offsetof(struct nvmf_urma_json_opts, dev_name), spdk_json_decode_string, true},
	{"trans_mode", offsetof(struct nvmf_urma_json_opts, trans_mode), spdk_json_decode_string, true},
	{"capsule_transport", offsetof(struct nvmf_urma_json_opts, capsule_transport),
	 spdk_json_decode_string, true},
	{"active_port", offsetof(struct nvmf_urma_json_opts, active_port), spdk_json_decode_int32, true},
	{"eid_index", offsetof(struct nvmf_urma_json_opts, eid_index), spdk_json_decode_uint32, true},
	{"jfc_count", offsetof(struct nvmf_urma_json_opts, jfc_count), spdk_json_decode_uint32, true},
	{"send_jfc_count", offsetof(struct nvmf_urma_json_opts, send_jfc_count), spdk_json_decode_uint32, true},
	{"recv_jfc_count", offsetof(struct nvmf_urma_json_opts, recv_jfc_count), spdk_json_decode_uint32, true},
	{"jfc_depth", offsetof(struct nvmf_urma_json_opts, jfc_depth), spdk_json_decode_uint32, true},
	{"jetty_count", offsetof(struct nvmf_urma_json_opts, jetty_count), spdk_json_decode_uint32, true},
	{"num_jetty_per_ep", offsetof(struct nvmf_urma_json_opts, num_jetty_per_ep), spdk_json_decode_uint32, true},
	{"jetty_depth", offsetof(struct nvmf_urma_json_opts, jetty_depth), spdk_json_decode_uint32, true},
	{"priority", offsetof(struct nvmf_urma_json_opts, priority), spdk_json_decode_int32, true},
	{"tp_type", offsetof(struct nvmf_urma_json_opts, tp_type), spdk_json_decode_string, true},
	{"bonding_balance", offsetof(struct nvmf_urma_json_opts, bonding_balance), spdk_json_decode_bool, true},
	{"bonding_multipath", offsetof(struct nvmf_urma_json_opts, bonding_multipath), spdk_json_decode_bool, true},
	{"numa_affinity", offsetof(struct nvmf_urma_json_opts, numa_affinity), spdk_json_decode_bool, true},
	{"reliability_enable", offsetof(struct nvmf_urma_json_opts, reliability_enable), spdk_json_decode_bool, true},
	{"reliability_send_jettys", offsetof(struct nvmf_urma_json_opts, reliability_send_jettys), spdk_json_decode_uint32, true},
	{"reliability_probe", offsetof(struct nvmf_urma_json_opts, reliability_probe), spdk_json_decode_bool, true},
	{"reliability_send_timeout_ms", offsetof(struct nvmf_urma_json_opts, reliability_send_timeout_ms), spdk_json_decode_uint32, true},
};

static inline struct nvmf_urma_qpair *
nvmf_urma_qpair(struct spdk_nvmf_qpair *qpair)
{
	return SPDK_CONTAINEROF(qpair, struct nvmf_urma_qpair, qpair);
}

static inline struct nvmf_urma_req *
nvmf_urma_req(struct spdk_nvmf_request *req)
{
	return SPDK_CONTAINEROF(req, struct nvmf_urma_req, req);
}

static inline uint32_t
nvmf_urma_next_jetty(struct nvmf_urma_qpair *uqpair)
{
	return uqpair->next_jetty++ % uqpair->jetty_count;
}

static uint32_t
nvmf_urma_seg_hash(const urma_seg_t *seg)
{
	const uint8_t *p = (const uint8_t *)seg;
	uint32_t hash = 2166136261u;

	for (size_t i = 0; i < sizeof(*seg); i++) {
		hash = (hash ^ p[i]) * 16777619u;
	}
	return hash % NVMF_URMA_IMPORT_BUCKETS;
}

static struct nvmf_urma_import_entry *
nvmf_urma_import_cache_find(struct nvmf_urma_transport *transport, const urma_seg_t *seg,
			    const void *context, uint32_t context_length)
{
	struct nvmf_urma_import_entry *entry;
	uint32_t bucket = nvmf_urma_seg_hash(seg);

	LIST_FOREACH(entry, &transport->import_cache[bucket], link) {
		if (memcmp(&entry->seg, seg, sizeof(*seg)) == 0 &&
		    entry->context_length == context_length &&
		    (context_length == 0 || memcmp(entry->context, context, context_length) == 0)) {
			return entry;
		}
	}
	return NULL;
}

static int
nvmf_urma_write_full(int fd, const void *buf, size_t length)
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
nvmf_urma_read_full(int fd, void *buf, size_t length)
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

#ifdef SPDK_CONFIG_URMA_RELIABILITY
static int
nvmf_urma_create_rel_device(struct nvmf_urma_qpair *uqpair)
{
	struct nvmf_urma_transport *transport = uqpair->transport;
	struct spdk_urma_device *device = uqpair->device;
	struct urma_rel_rail_cfg rail = {};
	struct urma_rel_opts opts = {};
	urma_jfr_cfg_t jfr = {};
	urma_jfs_cfg_t jfs = {};
	int rc;

	if (device->opts.transport_mode != URMA_TM_RM ||
	    device->opts.capsule_transport != SPDK_URMA_CAPSULE_TRANSPORT_TCP ||
	    uqpair->device->opts.numa_affinity) {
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
	rail.probe_enabled = transport->urma_opts.reliability_probe;
	opts.logical_id = uqpair->qpair.qid + 1;
	opts.send_jettys_per_rail = transport->urma_opts.reliability_send_jettys;
	opts.send_timeout_ms = transport->urma_opts.reliability_send_timeout_ms;
	opts.pool_enabled = true;
	opts.native_probe = transport->urma_opts.reliability_probe;
	opts.unordered_pool_completions = true;
	opts.jfc_reserve = 0;
	rc = urma_rel_device_create(&rail, 1, &opts, uqpair, NULL, &uqpair->rel_dev);
	if (rc != 0) {
		SPDK_ERRLOG("URMA reliability device create failed qid=%u rc=%d\n",
			    uqpair->qpair.qid, rc);
		return rc;
	}
	uqpair->jetty_count = 0;
	TAILQ_INIT(&uqpair->rel_wait);
	TAILQ_INIT(&uqpair->rel_deferred);
	return 0;
}
#endif

static int
nvmf_urma_create_jetty(struct nvmf_urma_qpair *uqpair)
{
	struct spdk_urma_device *device = uqpair->device;
	urma_jfs_cfg_t jfs = {};
	const char *failed_stage = NULL;
	uint32_t capsule_inline_size =
	    spdk_max((uint32_t)SPDK_URMA_CMD_BASE_FRAME_SIZE,
		     (uint32_t)sizeof(struct spdk_urma_capsule_rsp_frame));
	uint32_t i;

	uqpair->jetty_count = spdk_min(device->opts.num_jetty_per_ep,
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
	uqpair->send_jfc_index = spdk_urma_device_next_send_jfc(device);
	jfs.depth = device->opts.jetty_depth;
	jfs.trans_mode = device->opts.transport_mode;
	jfs.priority = device->priority;
	jfs.max_sge = SPDK_URMA_DEFAULT_MAX_SGE;
	jfs.flag.bs.multi_path = spdk_urma_device_uses_multipath(device);
	if (device->opts.capsule_transport == SPDK_URMA_CAPSULE_TRANSPORT_URMA &&
	    strncmp(device->dev_name, "bonding", 7) != 0) {
		if (device->attr.dev_cap.max_jfs_inline_len < capsule_inline_size) {
			SPDK_ERRLOG("URMA capsule SEND requires %u inline bytes, device supports %u\n",
				    capsule_inline_size, device->attr.dev_cap.max_jfs_inline_len);
			return -EMSGSIZE;
		}
		jfs.max_inline_data = capsule_inline_size;
	}
	jfs.rnr_retry = SPDK_URMA_DEFAULT_RNR_RETRY;
	jfs.err_timeout = SPDK_URMA_DEFAULT_ERR_TIMEOUT;
	jfs.jfc = device->send_jfcs[uqpair->send_jfc_index];
	for (i = 0; i < uqpair->jetty_count; i++) {
		urma_jetty_cfg_t cfg = {};
		uint32_t jfr_index = spdk_urma_device_next_jfr(device);
		urma_jfr_cfg_t jfr_cfg = device->jfrs[jfr_index]->jfr_cfg;

		/* Keep completion queues context-wide, but give every endpoint its
		 * own receive queue.  This guarantees that destroying an endpoint
		 * also removes all of its posted capsule receives. */
		jfr_cfg.jfc = device->recv_jfcs[jfr_index];
		uqpair->jfrs[i] = urma_create_jfr(device->context, &jfr_cfg);
		if (uqpair->jfrs[i] == NULL) {
			failed_stage = "urma_create_jfr";
			goto error;
		}
		cfg.jfs_cfg = jfs;
		cfg.flag.bs.share_jfr = 1;
		cfg.shared.jfr = uqpair->jfrs[i];
		cfg.shared.jfc = device->recv_jfcs[jfr_index];
		uqpair->jettys[i] = urma_create_jetty(device->context, &cfg);
		if (uqpair->jettys[i] == NULL) {
			failed_stage = "urma_create_jetty";
			goto error;
		}
	}
	return 0;

error:
	SPDK_ERRLOG("URMA target qpair %u on %s eid_index=%u jetty=%u: %s failed\n",
		    uqpair->qpair.qid, device->dev_name, device->eid_index, i, failed_stage);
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

static int
nvmf_urma_post_cmd_receive(struct nvmf_urma_cmd_rx_slot *slot)
{
	struct nvmf_urma_qpair *uqpair = slot->qpair;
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
		SPDK_ERRLOG("URMA_DIAG role=target stage=recv_post owner=%p peer=%s service=%s "
			    "qid=%u provider_status=%d bad_wr=%p\n", uqpair,
			    uqpair->peer_addr, uqpair->service, uqpair->qpair.qid, status, bad_wr);
		return -EIO;
	}
	return 0;
}

static int
nvmf_urma_rsp_tx_pool_init(struct nvmf_urma_qpair *uqpair)
{
	int rc;

	if (uqpair->capsule_transport != SPDK_URMA_CAPSULE_TRANSPORT_URMA ||
	    strncmp(uqpair->device->dev_name, "bonding", 7) != 0) {
		return 0;
	}
	uqpair->capsule_tx_count = uqpair->resource_count;
	if (uqpair->capsule_tx_count == 0) {
		return -EINVAL;
	}
	uqpair->capsule_tx_slots = spdk_urma_alloc_capsule_slots(uqpair->capsule_tx_count,
							 sizeof(*uqpair->capsule_tx_slots));
	if (uqpair->capsule_tx_slots == NULL) {
		return -ENOMEM;
	}
	rc = spdk_nvme_urma_register_memory(uqpair->device->context,
			uqpair->capsule_tx_slots,
			uqpair->capsule_tx_count * sizeof(*uqpair->capsule_tx_slots),
			SPDK_NVME_URMA_MEM_HOST, &uqpair->capsule_tx_region);
	if (rc != 0) {
		return rc;
	}
	for (uint32_t i = 0; i < uqpair->capsule_tx_count; i++) {
		struct nvmf_urma_rsp_tx_slot *slot = &uqpair->capsule_tx_slots[i];

		slot->cqe.type = NVMF_URMA_CQE_BUFFERED_TX;
		slot->cqe.owner = slot;
		slot->qpair = uqpair;
	}
	if (spdk_urma_diag_enabled()) {
		SPDK_NOTICELOG("URMA_DIAG role=target stage=tx_pool_ready owner=%p qid=%u "
			       "slots=%u frame_bytes=%zu\n", uqpair, uqpair->qpair.qid,
			       uqpair->capsule_tx_count, sizeof(struct spdk_urma_capsule_rsp_frame));
	}
	return 0;
}

static struct nvmf_urma_rsp_tx_slot *
nvmf_urma_rsp_tx_acquire(struct nvmf_urma_qpair *uqpair)
{
	for (uint32_t i = 0; i < uqpair->capsule_tx_count; i++) {
		uint32_t index = (uqpair->next_tx_slot + i) % uqpair->capsule_tx_count;
		struct nvmf_urma_rsp_tx_slot *slot = &uqpair->capsule_tx_slots[index];
		bool expected = false;

		if (__atomic_compare_exchange_n(&slot->busy, &expected, true, false,
					       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			uqpair->next_tx_slot = (index + 1) % uqpair->capsule_tx_count;
			return slot;
		}
	}
	return NULL;
}

/* Post the per-qpair command receive WRs for URMA capsule mode.
 *
 * HELLO_RSP is the readiness barrier: nvmf_urma_handshake_progress() calls
 * nvmf_urma_handshake_rx_barrier() after handshake_apply() has negotiated
 * qid/sq_head_max/capsule_transport and (in RC mode) bound the imported remote
 * jettys, but BEFORE flushing the first HELLO_RSP byte.  The initiator cannot
 * send its Connect capsule until it has read the complete HELLO_RSP from the
 * bootstrap TCP socket, so these receive buffers are guaranteed to be posted
 * by then.  Symmetrically, the initiator posts its response receive WRs in
 * nvme_urma_capsule_resources_init() before emitting Connect.  Both directions
 * are therefore ready before the first capsule SEND, which closes the RNR
 * window (URMA_CR_RNR_RETRY_CNT_EXC_ERR / status 10, doc28 §3) without a wire
 * version bump, a new READY message, or any change to per-qpair JFR ownership
 * (share_jfr=1 stays as-is).
 *
 * TCP capsule mode carries commands/responses on the bootstrap socket and
 * needs no receive WRs at all; its data path still uses URMA READ/WRITE on the
 * jetty/JFS and JFC.  Only the command/response SEND/RECV is bypassed.
 *
 * Idempotent: poll_group_add() runs asynchronously and calls
 * capsule_resources_init() again; a successful barrier post must not be
 * duplicated because every posted WR owns a lifetime reference. */
static int
nvmf_urma_capsule_rx_post(struct nvmf_urma_qpair *uqpair, uint32_t credits)
{
	uint64_t slots = (uint64_t)credits * uqpair->capsule_rx_width;
	uint32_t count;
	urma_target_seg_t *tseg;
	int rc;

	if (uqpair->capsule_transport != SPDK_URMA_CAPSULE_TRANSPORT_URMA) {
		return 0;
	}
	if (uqpair->capsule_rx_slots != NULL) {
		return 0; /* already posted: every posted WR owns a lifetime ref */
	}
	if (slots == 0 || slots > UINT32_MAX ||
	    slots > (uint64_t)uqpair->jfrs[0]->jfr_cfg.depth * uqpair->jetty_count) {
		return -EINVAL;
	}
	count = (uint32_t)slots;
	uqpair->capsule_rx_count = count;
	uqpair->capsule_rx_slots = spdk_urma_alloc_capsule_slots(count, sizeof(*uqpair->capsule_rx_slots));
	if (uqpair->capsule_rx_slots == NULL) {
		uqpair->capsule_rx_count = 0;
		return -ENOMEM;
	}
	rc = spdk_nvme_urma_register_memory(uqpair->device->context,
			uqpair->capsule_rx_slots,
			count * sizeof(*uqpair->capsule_rx_slots),
			SPDK_NVME_URMA_MEM_HOST, &uqpair->capsule_rx_region);
	if (rc != 0) {
		return rc;
	}
	tseg = spdk_urma_memory_region_get_tseg(uqpair->capsule_rx_region);
	for (uint32_t i = 0; i < count; i++) {
		struct nvmf_urma_cmd_rx_slot *slot = &uqpair->capsule_rx_slots[i];

		slot->cqe.type = NVMF_URMA_CQE_CAPSULE_RX;
		slot->cqe.owner = slot;
		slot->qpair = uqpair;
		slot->sge.addr = (uint64_t)&slot->frame;
		slot->sge.len = sizeof(slot->frame);
		slot->sge.tseg = tseg;
		slot->wr.src.sge = &slot->sge;
		slot->wr.src.num_sge = 1;
		slot->wr.user_ctx = (uint64_t)&slot->cqe;
		if (nvmf_urma_post_cmd_receive(slot) != 0) {
			return -EIO;
		}
	}
	if (spdk_urma_diag_enabled()) {
		SPDK_NOTICELOG("URMA_DIAG role=target stage=rx_posted owner=%p peer=%s service=%s "
			       "qid=%u recv_count=%u credits=%u rx_width=%u phase=hello_barrier\n", uqpair,
			       uqpair->peer_addr, uqpair->service, uqpair->qpair.qid,
			       uqpair->capsule_rx_count, uqpair->qpair.sq_head_max, uqpair->capsule_rx_width);
	}
	return 0;
}

/* Hook invoked exactly once by the HELLO state machine, after the endpoint
 * descriptors have been applied and before any HELLO_RSP byte is written.
 * The HELLO harness supplies a recorder double for this symbol so the barrier
 * ordering itself is regression-tested. */
static int
nvmf_urma_handshake_rx_barrier(struct nvmf_urma_qpair *uqpair)
{
	return nvmf_urma_capsule_rx_post(uqpair, uqpair->qpair.sq_head_max);
}

static int
nvmf_urma_capsule_resources_init(struct nvmf_urma_qpair *uqpair)
{
	int rc;

	/* HELLO may already have posted RX. Initialize TX before the idempotent
	 * RX fallback here; failures must still follow qpair drain because any
	 * previously posted receives retain their slot/qpair lifetime references. */
	rc = nvmf_urma_rsp_tx_pool_init(uqpair);
	if (rc != 0) {
		return rc;
	}
	/* poll_group_add() runs asynchronously after spdk_nvmf_tgt_new_qpair().
	 * The HELLO_RSP barrier has normally posted these WRs already; this is
	 * the idempotent fallback using the negotiated queue depth. */
	return nvmf_urma_capsule_rx_post(uqpair, uqpair->qpair.sq_head_max);
}

static void
nvmf_urma_capsule_resources_fini(struct nvmf_urma_qpair *uqpair)
{
	/* Accepted response SENDs retain a qpair reference through their CR.
	 * Drain completion is the only normal caller allowed to free this pool. */
	spdk_nvme_urma_unregister_memory(uqpair->capsule_tx_region);
	uqpair->capsule_tx_region = NULL;
	free(uqpair->capsule_tx_slots);
	uqpair->capsule_tx_slots = NULL;
	uqpair->capsule_tx_count = 0;
	uqpair->next_tx_slot = 0;
	spdk_nvme_urma_unregister_memory(uqpair->capsule_rx_region);
	uqpair->capsule_rx_region = NULL;
	free(uqpair->capsule_rx_slots);
	uqpair->capsule_rx_slots = NULL;
	uqpair->capsule_rx_count = 0;
}

/* SE_Review #3: 非阻塞增量收/发。短读、短写、EAGAIN 都留给调用方按状态机推进。 */
static int
nvmf_urma_hs_fill(int fd, void *buf, size_t length, size_t *off)
{
	uint8_t *pos = buf;

	while (*off < length) {
		ssize_t rc = recv(fd, pos + *off, length - *off, 0);

		if (rc == 0) {
			return -ECONNRESET;
		}
		if (rc < 0) {
			if (errno == EINTR) {
				continue;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				return -EAGAIN;
			}
			return -errno;
		}
		*off += rc;
	}
	return 0;
}

static int
nvmf_urma_hs_flush(int fd, const void *buf, size_t length, size_t *off)
{
	const uint8_t *pos = buf;

	while (*off < length) {
		ssize_t rc = send(fd, pos + *off, length - *off, MSG_NOSIGNAL);

		if (rc < 0) {
			if (errno == EINTR) {
				continue;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				return -EAGAIN;
			}
			return -errno;
		}
		*off += rc;
	}
	return 0;
}

/* 收满 HELLO 帧（hdr + endpoint desc + 可选可靠性块）后的校验与导入。
 * 纯设备操作，无 socket I/O。 */
static int
nvmf_urma_handshake_apply(struct nvmf_urma_qpair *uqpair)
{
	struct spdk_urma_device *device = uqpair->device;
	struct spdk_urma_msg_hdr *hdr = &uqpair->hs_hdr;
	struct spdk_urma_endpoint_desc *remote = &uqpair->hs_remote;
	struct spdk_urma_msg_hdr *rsp_hdr = &uqpair->hs_rsp.hdr;
	struct spdk_urma_endpoint_desc *local = &uqpair->hs_rsp.local;
	uint16_t expected_version = spdk_urma_wire_version_for(&uqpair->transport->urma_opts);
	uint32_t max_queue_depth;
	size_t offset = 0;
	bool rel = false;
	int rc;

#ifdef SPDK_CONFIG_URMA_RELIABILITY
	rel = uqpair->transport->rel_enabled;
#else
	if (uqpair->transport->urma_opts.reliability_enable) {
		return -ENOTSUP;
	}
#endif
	if (hdr->magic != SPDK_URMA_WIRE_MAGIC ||
	    hdr->version != expected_version || hdr->type != SPDK_URMA_MSG_HELLO) {
		return -EPROTO;
	}
	if (rel) {
		if (uqpair->hs_remote_rel_length == 0 ||
		    uqpair->hs_remote_rjetty_length + uqpair->hs_remote_rel_length !=
		    uqpair->hs_remote_length) {
			return -EPROTO;
		}
	} else if (spdk_urma_hello_data_length(remote, hdr->length,
					       &uqpair->hs_remote_length) != 0) {
		return -EPROTO;
	}
	if (remote->transport_mode != device->opts.transport_mode ||
	    remote->tp_type != device->opts.tp_type) {
		SPDK_ERRLOG("URMA handshake transport mismatch: local mode=%u tp=%u, "
			    "remote mode=%u tp=%u\n",
			    (unsigned)device->opts.transport_mode, (unsigned)device->opts.tp_type,
			    remote->transport_mode, remote->tp_type);
		return -EPROTONOSUPPORT;
	}
	if (remote->max_queue_depth < 2 || remote->max_io_size == 0 ||
	    remote->jetty_count == 0 || remote->jetty_count > SPDK_URMA_MAX_JETTY_PER_EP ||
	    (!rel && remote->jetty_count != uqpair->jetty_count) ||
	    (rel && remote->jetty_count != 1)) {
		return -EPROTO;
	}
	if (remote->capsule_transport != device->opts.capsule_transport) {
		SPDK_ERRLOG("URMA handshake capsule mode mismatch: local=%s remote=%s\n",
			    spdk_urma_capsule_transport_name(device->opts.capsule_transport),
			    spdk_urma_capsule_transport_name(remote->capsule_transport));
		return -EPROTONOSUPPORT;
	}
	if (rel) {
		max_queue_depth = spdk_min(remote->max_queue_depth,
					   uqpair->transport->transport.opts.max_queue_depth);
		uqpair->capsule_rx_width = 0;
	} else {
		max_queue_depth = spdk_urma_qpair_depth_limit(device, uqpair->jettys,
					uqpair->jetty_count, uqpair->jfrs[0]->jfr_cfg.depth,
					&uqpair->capsule_rx_width);
		max_queue_depth = spdk_min(max_queue_depth, remote->max_queue_depth);
		max_queue_depth = spdk_min(max_queue_depth,
					   uqpair->transport->transport.opts.max_queue_depth);
	}
	if (max_queue_depth < 2) {
		SPDK_ERRLOG("Insufficient capsule receive capacity on %s: depth=%u\n",
			    device->dev_name, max_queue_depth);
		return -ENOSPC;
	}
	uqpair->qpair.qid = hdr->qid;
	uqpair->qpair.sq_head_max = max_queue_depth - 1;
	uqpair->max_io_size = spdk_min(uqpair->transport->urma_opts.max_io_size,
				       remote->max_io_size);
	uqpair->capsule_transport = device->opts.capsule_transport;

#ifdef SPDK_CONFIG_URMA_RELIABILITY
	if (rel) {
		const struct spdk_urma_rel_ep_desc *rep;
		const struct spdk_urma_rel_path_desc *rpaths;
		const uint8_t *rrj = NULL, *rprobe = NULL;
		size_t rrjl = 0, rprobel = 0;
		struct urma_rel_peer peer = {};
		struct urma_rel_blob local_rj = {}, local_probe = {};
		struct spdk_urma_rel_path_desc lpath = {};
		uint64_t local_epoch = 0;
		urma_jetty_id_t jid = {};
		urma_seg_t local_probe_seg = {};
		uint8_t *rel_block = NULL;
		size_t rel_len = 0;
		const uint8_t *rjetty_ptrs[1] = { NULL };
		const uint8_t *probe_ptrs[1] = { NULL };

		rc = spdk_urma_rel_parse_ep(
			     uqpair->hs_remote_data + uqpair->hs_remote_rjetty_length,
			     uqpair->hs_remote_rel_length, &rep, &rpaths, &rrj, &rprobe,
			     &rrjl, &rprobel);
		if (rc != 0 || rep->path_count != 1 || rpaths[0].path_id != 1 ||
		    rpaths[0].rjetty_length != remote->rjetty_lengths[0] ||
		    rpaths[0].rjetty_length != rrjl) {
			return -EPROTO;
		}
		if (uqpair->transport->urma_opts.reliability_probe &&
		    rpaths[0].probe_length == 0) {
			SPDK_ERRLOG("URMA reliability peer did not publish a probe area\n");
			return -EPROTO;
		}
		peer.jetty_ctx = rrj;
		peer.jetty_ctx_len = (uint32_t)rrjl;
		peer.probe_ctx = rprobe;
		peer.probe_ctx_len = rpaths[0].probe_length;
		if (rpaths[0].probe_length >= sizeof(peer.probe_segment)) {
			memcpy(&peer.probe_segment, rprobe, sizeof(peer.probe_segment));
		}
		peer.incarnation = rep->incarnation;
		peer.topology_epoch = rpaths[0].topology_epoch;
		peer.target_epoch = rpaths[0].target_epoch;
		peer.local_index = 0;
		if (peer.incarnation == 0 || peer.topology_epoch == 0 ||
		    peer.target_epoch == 0) {
			return -EPROTO;
		}
		uqpair->rel_target = urma_rel_import_jetty(uqpair->rel_dev, &peer, 1);
		if (uqpair->rel_target == NULL) {
			SPDK_ERRLOG("URMA reliability import target failed qid=%u\n",
				    uqpair->qpair.qid);
			return -EIO;
		}
		rc = urma_rel_jetty_id(uqpair->rel_dev, 0, &jid);
		if (rc != 0) {
			return rc;
		}
		rc = urma_rel_export_jetty(uqpair->rel_dev, 0, &local_rj, &local_epoch);
		if (rc != 0 || local_rj.length < sizeof(urma_rjetty_t)) {
			free(local_rj.data);
			return rc != 0 ? rc : -EPROTO;
		}
		if (uqpair->transport->urma_opts.reliability_probe) {
			rc = urma_rel_export_probe(uqpair->rel_dev, 0, &local_probe,
						   &local_probe_seg);
			if (rc != 0 || local_probe.length == 0) {
				free(local_rj.data);
				free(local_probe.data);
				return rc != 0 ? rc : -EPROTO;
			}
		}
		lpath.path_id = 1;
		lpath.rjetty_length = local_rj.length;
		lpath.probe_length = local_probe.length;
		lpath.topology_epoch = 1;
		lpath.target_epoch = local_epoch ? local_epoch : 1;
		rjetty_ptrs[0] = local_rj.data;
		probe_ptrs[0] = local_probe.data;
		rc = spdk_urma_rel_build_ep(urma_rel_incarnation(uqpair->rel_dev), 1,
					    &lpath, rjetty_ptrs, probe_ptrs,
					    &rel_block, &rel_len);
		free(local_rj.data);
		free(local_probe.data);
		if (rc != 0) {
			return rc;
		}
		memset(local, 0, sizeof(*local));
		local->eid = device->eid;
		local->jetty_count = 1;
		local->jetty_ids[0] = jid.id;
		local->rjetty_lengths[0] = lpath.rjetty_length;
		local->transport_mode = device->opts.transport_mode;
		local->tp_type = device->opts.tp_type;
		local->max_queue_depth = max_queue_depth;
		local->max_io_size = uqpair->max_io_size;
		local->capsule_transport = uqpair->capsule_transport;
		uqpair->hs_local_rjetty_length = lpath.rjetty_length;
		uqpair->hs_local_rel_length = rel_len;
		uqpair->hs_local_length = lpath.rjetty_length + rel_len;
		uqpair->hs_local_data = malloc(uqpair->hs_local_length);
		if (uqpair->hs_local_data == NULL) {
			free(rel_block);
			return -ENOMEM;
		}
		rc = urma_rel_export_jetty(uqpair->rel_dev, 0, &local_rj, NULL);
		if (rc != 0 || local_rj.length != lpath.rjetty_length) {
			free(local_rj.data);
			free(rel_block);
			free(uqpair->hs_local_data);
			uqpair->hs_local_data = NULL;
			return rc != 0 ? rc : -EIO;
		}
		memcpy(uqpair->hs_local_data, local_rj.data, local_rj.length);
		memcpy(uqpair->hs_local_data + local_rj.length, rel_block, rel_len);
		free(local_rj.data);
		free(rel_block);
		memset(rsp_hdr, 0, sizeof(*rsp_hdr));
		rsp_hdr->magic = SPDK_URMA_WIRE_MAGIC;
		rsp_hdr->version = expected_version;
		rsp_hdr->type = SPDK_URMA_MSG_HELLO_RSP;
		rsp_hdr->qid = hdr->qid;
		rsp_hdr->length = sizeof(*local) + uqpair->hs_local_length;
		return 0;
	}
#endif
	for (uint32_t i = 0; i < uqpair->jetty_count; i++) {
		urma_status_t status;

		rc = spdk_urma_import_rjetty(device, remote, i, uqpair->hs_remote_data + offset,
					   &uqpair->target_jettys[i]);
		if (rc != 0) {
			return rc;
		}
		offset += remote->rjetty_lengths[i];
		if (device->opts.transport_mode != URMA_TM_RC) {
			continue;
		}
		status = urma_bind_jetty(uqpair->jettys[i], uqpair->target_jettys[i]);
		if (status != URMA_SUCCESS && status != URMA_EEXIST) {
			return -EIO;
		}
	}
	memset(rsp_hdr, 0, sizeof(*rsp_hdr));
	rsp_hdr->magic = SPDK_URMA_WIRE_MAGIC;
	rsp_hdr->version = expected_version;
	rsp_hdr->type = SPDK_URMA_MSG_HELLO_RSP;
	rsp_hdr->qid = hdr->qid;
	memset(local, 0, sizeof(*local));
	local->eid = device->eid;
	local->jetty_count = uqpair->jetty_count;
	for (uint32_t i = 0; i < uqpair->jetty_count; i++) {
		local->jetty_ids[i] = uqpair->jettys[i]->jetty_id.id;
	}
	local->transport_mode = device->opts.transport_mode;
	local->tp_type = device->opts.tp_type;
	local->max_queue_depth = max_queue_depth;
	local->max_io_size = uqpair->max_io_size;
	local->capsule_transport = uqpair->capsule_transport;
	rc = spdk_urma_export_rjettys(device, uqpair->jettys, local, &uqpair->hs_local_data);
	if (rc != 0) {
		return rc;
	}
	uqpair->hs_local_length = 0;
	for (uint32_t i = 0; i < local->jetty_count; i++) {
		uqpair->hs_local_length += local->rjetty_lengths[i];
	}
	rsp_hdr->length = sizeof(*local) + uqpair->hs_local_length;
	return 0;
}

/* 返回 0 = 握手完成，-EAGAIN = 未完成等下轮推进，其余 = 连接作废。 */
static int
nvmf_urma_handshake_progress(struct nvmf_urma_qpair *uqpair)
{
	int rc;

	switch (uqpair->hs_state) {
	case NVMF_URMA_HS_RECV_HELLO:
		if (uqpair->hs_off0 < sizeof(uqpair->hs_hdr)) {
			rc = nvmf_urma_hs_fill(uqpair->fd, &uqpair->hs_hdr,
					       sizeof(uqpair->hs_hdr), &uqpair->hs_off0);
			if (rc != 0) {
				return rc;
			}
		}
		if (uqpair->hs_hdr.magic != SPDK_URMA_WIRE_MAGIC ||
		    uqpair->hs_hdr.version !=
		    spdk_urma_wire_version_for(&uqpair->transport->urma_opts) ||
		    uqpair->hs_hdr.type != SPDK_URMA_MSG_HELLO ||
		    uqpair->hs_hdr.length < sizeof(uqpair->hs_remote) ||
		    uqpair->hs_hdr.length > sizeof(uqpair->hs_remote) +
		    SPDK_URMA_MAX_JETTY_PER_EP * SPDK_URMA_MAX_RJETTY_SIZE +
		    sizeof(struct spdk_urma_rel_ep_desc) +
		    SPDK_URMA_MAX_REL_PATHS * sizeof(struct spdk_urma_rel_path_desc) +
		    SPDK_URMA_MAX_REL_PATHS * SPDK_URMA_MAX_SEG_CTX_SIZE) {
			return -EPROTO;
		}
		rc = nvmf_urma_hs_fill(uqpair->fd, &uqpair->hs_remote,
				       sizeof(uqpair->hs_remote), &uqpair->hs_off1);
		if (rc != 0) {
			return rc;
		}
		if (uqpair->hs_remote_data == NULL) {
			size_t rjetty_len = 0, rel_len = 0;

			rc = spdk_urma_hello_reliable_length(&uqpair->hs_remote,
							     uqpair->hs_hdr.length,
							     &rjetty_len, &rel_len);
			if (rc != 0) {
				return rc;
			}
#ifdef SPDK_CONFIG_URMA_RELIABILITY
			if (uqpair->transport->rel_enabled) {
				if (rel_len == 0) {
					return -EPROTO;
				}
			} else if (rel_len != 0) {
				return -EPROTO;
			}
#else
			if (rel_len != 0) {
				return -EPROTO;
			}
#endif
			uqpair->hs_remote_rjetty_length = rjetty_len;
			uqpair->hs_remote_rel_length = rel_len;
			uqpair->hs_remote_length = rjetty_len + rel_len;
			uqpair->hs_remote_data = malloc(uqpair->hs_remote_length);
			if (uqpair->hs_remote_data == NULL) {
				return -ENOMEM;
			}
		}
		rc = nvmf_urma_hs_fill(uqpair->fd, uqpair->hs_remote_data,
					       uqpair->hs_remote_length, &uqpair->hs_off2);
		if (rc != 0) {
			return rc;
		}
		rc = nvmf_urma_handshake_apply(uqpair);
		if (rc != 0) {
			return rc;
		}
		/* Per-qpair RX readiness guarantee for URMA capsule mode.  At this
		 * point qid/sq_head_max/capsule_transport are negotiated and (RC)
		 * the imported remote jettys are bound, but not one HELLO_RSP byte
		 * has been flushed yet.  Post the command receive WRs NOW: the
		 * initiator cannot send Connect until it has read the complete
		 * HELLO_RSP, so its first SEND always finds a receive buffer.
		 * This is the fix for the RNR status=10 window (doc28 §3/§7).
		 * TCP capsule mode is a no-op inside the helper. */
		rc = nvmf_urma_handshake_rx_barrier(uqpair);
		if (rc != 0) {
			SPDK_ERRLOG("URMA_DIAG role=target stage=rx_ready_failed owner=%p "
				    "peer=%s qid=%u rc=%d\n", uqpair, uqpair->peer_addr,
				    uqpair->qpair.qid, rc);
			return rc;
		}
		uqpair->hs_off0 = 0;
		uqpair->hs_off1 = 0;
		uqpair->hs_off2 = 0;
		uqpair->hs_state = NVMF_URMA_HS_SEND_RSP;
		if (uqpair->capsule_transport == SPDK_URMA_CAPSULE_TRANSPORT_URMA) {
			/* Let the framework install the owner thread and request/TX
			 * pools before the peer can send Connect to a shared JFC. */
			return 0;
		}
		/* fallthrough */
	case NVMF_URMA_HS_SEND_RSP:
		if (uqpair->hs_off0 < sizeof(uqpair->hs_rsp.hdr)) {
			rc = nvmf_urma_hs_flush(uqpair->fd, &uqpair->hs_rsp.hdr,
						sizeof(uqpair->hs_rsp.hdr), &uqpair->hs_off0);
			if (rc != 0) {
				return rc;
			}
		}
		rc = nvmf_urma_hs_flush(uqpair->fd, &uqpair->hs_rsp.local,
					sizeof(uqpair->hs_rsp.local), &uqpair->hs_off1);
		if (rc != 0) {
			return rc;
		}
		rc = nvmf_urma_hs_flush(uqpair->fd, uqpair->hs_local_data,
						uqpair->hs_local_length, &uqpair->hs_off2);
		if (rc != 0) {
			return rc;
		}
		uqpair->hs_state = NVMF_URMA_HS_DONE;
		return 0;
	default:
		return 0;
	}
}

static void
nvmf_urma_handshake_detach(struct nvmf_urma_qpair *uqpair)
{
	if (!uqpair->handshake_linked) {
		return;
	}
	TAILQ_REMOVE(&uqpair->transport->pending_handshakes, uqpair, handshake_link);
	uqpair->handshake_linked = false;
}

static void
nvmf_urma_accept_reject(struct nvmf_urma_qpair *uqpair)
{
	uint32_t i;

	nvmf_urma_handshake_detach(uqpair);
	free(uqpair->hs_remote_data);
	free(uqpair->hs_local_data);
	uqpair->hs_remote_data = NULL;
	uqpair->hs_local_data = NULL;
	if (uqpair->hs_poller != NULL) {
		spdk_poller_unregister(&uqpair->hs_poller);
	}

	/* The HELLO_RSP barrier may already have posted command receive WRs
	 * before the handshake failed (short HELLO_RSP write, peer close,
	 * handshake deadline).  Their flush CRs still carry user_ctx pointing
	 * into capsule_rx_slots, and those CRs land in the device-wide shared
	 * recv JFCs.  Freeing the slots inline here would leave a later poll of
	 * another qpair dereferencing freed memory.  Hand the qpair to the same
	 * drain state machine used by qpair_fini; no framework qpair exists yet,
	 * so the fini callback stays NULL. */
	if (uqpair->capsule_rx_slots != NULL) {
		if (spdk_urma_diag_enabled()) {
			SPDK_NOTICELOG("URMA_DIAG role=target stage=reject_drain owner=%p peer=%s "
				       "qid=%u recv_count=%u\n", uqpair, uqpair->peer_addr,
				       uqpair->qpair.qid, uqpair->capsule_rx_count);
		}
		nvmf_urma_accept_reject_drain(uqpair);
		return;
	}

	for (i = 0; i < uqpair->jetty_count; i++) {
		if (uqpair->target_jettys != NULL && uqpair->target_jettys[i] != NULL) {
			if (uqpair->device->opts.transport_mode == URMA_TM_RC &&
			    uqpair->jettys != NULL && uqpair->jettys[i] != NULL) {
				urma_unbind_jetty(uqpair->jettys[i]);
			}
			urma_unimport_jetty(uqpair->target_jettys[i]);
		}
		if (uqpair->jettys != NULL && uqpair->jettys[i] != NULL) {
			urma_delete_jetty(uqpair->jettys[i]);
		}
	}
	free(uqpair->target_jettys);
	free(uqpair->jettys);
	for (i = 0; i < uqpair->jetty_count; i++) {
		if (uqpair->jfrs != NULL && uqpair->jfrs[i] != NULL) {
			urma_delete_jfr(uqpair->jfrs[i]);
		}
	}
	free(uqpair->jfrs);
	nvmf_urma_capsule_resources_fini(uqpair);
	spdk_urma_device_close(uqpair->device);
	close(uqpair->fd);
	free(uqpair);
}

static void
nvmf_urma_handshake_complete(struct nvmf_urma_qpair *uqpair)
{
	nvmf_urma_handshake_detach(uqpair);
	free(uqpair->hs_remote_data);
	uqpair->hs_remote_data = NULL;
	if (uqpair->hs_state == NVMF_URMA_HS_DONE) {
		int flags = fcntl(uqpair->fd, F_GETFL);

		free(uqpair->hs_local_data);
		uqpair->hs_local_data = NULL;
		if (flags >= 0) {
			fcntl(uqpair->fd, F_SETFL, flags & ~O_NONBLOCK);
		}
	}
	/* Modified By Yida(v3): 每条新连接视作新一轮测量的开始 */
	nvmf_urma_timing_reset();
	spdk_nvmf_tgt_new_qpair(uqpair->transport->transport.tgt, &uqpair->qpair);
}

static int
nvmf_urma_handshake_poll(void *arg)
{
	struct nvmf_urma_qpair *uqpair = arg;
	int rc = nvmf_urma_handshake_progress(uqpair);

	if (rc == -EAGAIN) {
		if (spdk_get_ticks() < uqpair->hs_deadline_tsc) {
			return SPDK_POLLER_BUSY;
		}
		SPDK_ERRLOG("accept: handshake timeout peer=%s service=%s\n",
			    uqpair->peer_addr, uqpair->service);
		rc = -ETIMEDOUT;
	}
	spdk_poller_unregister(&uqpair->hs_poller);
	if (rc != 0) {
		SPDK_ERRLOG("accept: handshake failed rc=%d peer=%s\n", rc, uqpair->peer_addr);
		nvmf_urma_accept_reject(uqpair);
		return SPDK_POLLER_BUSY;
	}
	nvmf_urma_handshake_complete(uqpair);
	return SPDK_POLLER_BUSY;
}

static int
nvmf_urma_get_socket_addresses(int fd, struct nvmf_urma_qpair *uqpair)
{
	struct sockaddr_storage peer = {}, local = {};
	socklen_t peer_len = sizeof(peer), local_len = sizeof(local);
	char service[NI_MAXSERV];

	if (getpeername(fd, (struct sockaddr *)&peer, &peer_len) != 0 ||
	    getsockname(fd, (struct sockaddr *)&local, &local_len) != 0 ||
	    getnameinfo((struct sockaddr *)&peer, peer_len, uqpair->peer_addr,
			sizeof(uqpair->peer_addr), NULL, 0, NI_NUMERICHOST) != 0 ||
	    getnameinfo((struct sockaddr *)&local, local_len, uqpair->local_addr,
			sizeof(uqpair->local_addr), service, sizeof(service),
			NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
		return -errno;
	}
	snprintf(uqpair->service, sizeof(uqpair->service), "%s", service);
	return 0;
}

static int
nvmf_urma_accept(void *arg)
{
	struct nvmf_urma_transport *transport = arg;
	struct nvmf_urma_port *port;
	int accepted = 0;

	if (transport->destroying) {
		return SPDK_POLLER_IDLE;
	}

	TAILQ_FOREACH(port, &transport->ports, link) {
		while (accepted < 16) {
			struct nvmf_urma_qpair *uqpair;
			/* SE_Review #3: 监听 socket 的 nonblocking 不被 Linux 继承，
			 * 必须显式带上 SOCK_NONBLOCK，否则握手 recv 会卡死本线程。 */
			int fd = accept4(port->fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
			if (fd < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
				break;
			}
			if (fd < 0) {
				break;
			}
			/* Keep the bootstrap and optional TCP capsule path low latency. */
			{
				int flag = 1;
				struct timeval tv = {.tv_sec = 2, .tv_usec = 0};

				setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));
				/* SE_Review #3: 握手完成恢复阻塞后，TCP capsule 路径的
				 * read_full/write_full 由这两个超时兜底——对端停止
				 * 读取/发送时最坏阻塞 2s，而不是无限期卡住 poll group。 */
				setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
				setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
			}
			uqpair = calloc(1, sizeof(*uqpair));
			if (uqpair == NULL) {
				close(fd);
				break;
			}
			uqpair->fd = fd;
			uqpair->transport = transport;
			uqpair->qpair.transport = &transport->transport;
			uqpair->qpair.state = SPDK_NVMF_QPAIR_UNINITIALIZED;
			uqpair->capsule_tx_cqe.type = NVMF_URMA_CQE_CAPSULE_TX;
			uqpair->capsule_tx_cqe.owner = uqpair;
			spdk_urma_lifetime_init(&uqpair->lifetime);
			TAILQ_INIT(&uqpair->free_reqs);
			TAILQ_INIT(&uqpair->working_reqs);
			/* Modified by Yin: 拆分 accept 复合条件为独立 rc，逐阶段打错误日志便于定位 */
			uqpair->device = transport->device;
			spdk_urma_device_get(uqpair->device);
			TAILQ_INSERT_TAIL(&transport->pending_handshakes, uqpair, handshake_link);
			uqpair->handshake_linked = true;
			int rc_addr = nvmf_urma_get_socket_addresses(fd, uqpair);
			int rc_jetty = rc_addr ? -1 :
#ifdef SPDK_CONFIG_URMA_RELIABILITY
				(transport->rel_enabled ?
				 nvmf_urma_create_rel_device(uqpair) :
				 nvmf_urma_create_jetty(uqpair));
#else
				nvmf_urma_create_jetty(uqpair);
#endif
			int rc_hs = 0;

			if (rc_addr != 0) {
				SPDK_ERRLOG("accept: get_socket_addresses failed rc=%d\n", rc_addr);
			} else if (rc_jetty != 0) {
				SPDK_ERRLOG("accept: create_jetty failed rc=%d\n", rc_jetty);
			}
			if (rc_addr != 0 || rc_jetty != 0) {
				nvmf_urma_accept_reject(uqpair);
				continue;
			}
			/* Command receive WRs are posted by the HELLO_RSP barrier
			 * inside handshake_progress(), after the queue depth and
			 * capsule transport are negotiated and (RC) the remote
			 * jettys are bound.  Do not post them here: at this point
			 * qid/sq_head_max/capsule_transport are still zero and RC
			 * jettys are not bound yet, so a pre-post would use the
			 * wrong depth and could be rejected by the provider. */
			/* SE_Review #3: 非阻塞增量握手 + 期限。先原地推进一次，没推完
			 * 就交给周期 poller；只连接不发 HELLO 的对端再也卡不住本线程。 */
			uqpair->hs_deadline_tsc = spdk_get_ticks() +
						  (uint64_t)NVMF_URMA_HANDSHAKE_TIMEOUT_S * spdk_get_ticks_hz();
			uqpair->hs_state = NVMF_URMA_HS_RECV_HELLO;
			rc_hs = nvmf_urma_handshake_progress(uqpair);
			if (rc_hs == -EAGAIN) {
				uqpair->hs_poller = SPDK_POLLER_REGISTER(nvmf_urma_handshake_poll, uqpair,
									 NVMF_URMA_HANDSHAKE_POLL_US);
				continue;
			}
			if (rc_hs != 0) {
				SPDK_ERRLOG("accept: handshake failed rc=%d peer=%s\n",
					    rc_hs, uqpair->peer_addr);
				nvmf_urma_accept_reject(uqpair);
				continue;
			}
			nvmf_urma_handshake_complete(uqpair);
			accepted++;
		}
	}
	return accepted != 0 ? SPDK_POLLER_BUSY : SPDK_POLLER_IDLE;
}

static void
nvmf_urma_opts_init(struct spdk_nvmf_transport_opts *opts)
{
	opts->max_queue_depth = 128;
	opts->max_qpairs_per_ctrlr = 128;
	opts->in_capsule_data_size = 0;
	opts->max_io_size = 131072;
	opts->io_unit_size = 131072;
	opts->max_aq_depth = 128;
	opts->iobuf_small_cache_size = UINT32_MAX;
	opts->iobuf_large_cache_size = UINT32_MAX;
	opts->abort_timeout_sec = 1;
	opts->transport_specific = NULL;
}

static int
nvmf_urma_register_iobuf_chunk(void *cb_arg, void *addr, size_t length, int32_t numa_id)
{
	struct nvmf_urma_transport *transport = cb_arg;
	struct nvmf_urma_pool_region *entry;
	int rc;

	entry = calloc(1, sizeof(*entry));
	if (entry == NULL) {
		return -ENOMEM;
	}
	rc = spdk_nvme_urma_register_memory(transport->device->context, addr, length,
					    SPDK_NVME_URMA_MEM_HOST, &entry->region);
	if (rc != 0) {
		free(entry);
		return rc;
	}
	rc = spdk_nvme_urma_region_registry_add(transport->device->context, addr, length, entry->region);
	if (rc != 0) {
		spdk_nvme_urma_unregister_memory(entry->region);
		free(entry);
		return rc;
	}
	TAILQ_INSERT_TAIL(&transport->pool_regions, entry, link);
	SPDK_NOTICELOG("URMA registered iobuf pool chunk addr=%p len=%zu numa=%d\n",
		       addr, length, numa_id);
	return 0;
}

static void
nvmf_urma_unregister_iobuf_pool(struct nvmf_urma_transport *transport)
{
	struct nvmf_urma_pool_region *entry, *tmp;

	TAILQ_FOREACH_SAFE(entry, &transport->pool_regions, link, tmp) {
		TAILQ_REMOVE(&transport->pool_regions, entry, link);
		spdk_nvme_urma_unregister_memory(entry->region);
		free(entry);
	}
}

static void
nvmf_urma_import_cache_fini(struct nvmf_urma_transport *transport)
{
	for (uint32_t i = 0; i < NVMF_URMA_IMPORT_BUCKETS; i++) {
		struct nvmf_urma_import_entry *entry, *tmp;

		LIST_FOREACH_SAFE(entry, &transport->import_cache[i], link, tmp) {
			LIST_REMOVE(entry, link);
			urma_unimport_seg(entry->tseg);
			free(entry->context);
			free(entry);
		}
	}
}

static uint32_t
nvmf_urma_iobuf_max_io_size(uint32_t requested, const struct spdk_iobuf_opts *iobuf)
{
	uint32_t slot = spdk_max(iobuf->small_bufsize, iobuf->large_bufsize);
	uint32_t limit = spdk_min(requested, slot);

	/* The data path uses one local SGE. Pool slot sizes are independently
	 * configured and need not be powers of two (the default large is 132K).
	 * Round down so every advertised command fits one actual slot. */
	return limit < 8192 ? 0 : 1u << spdk_u32log2(limit);
}

static struct spdk_nvmf_transport *
nvmf_urma_create(struct spdk_nvmf_transport_opts *opts)
{
	struct nvmf_urma_transport *transport;
	struct nvmf_urma_json_opts json_opts = {};
	struct spdk_iobuf_opts iobuf = {};
	uint32_t max_io_size;

	spdk_iobuf_get_opts(&iobuf, sizeof(iobuf));
	max_io_size = nvmf_urma_iobuf_max_io_size(opts->max_io_size, &iobuf);
	spdk_diag_async_init();
	if (max_io_size == 0) {
		SPDK_ERRLOG("URMA requires max_io_size and an iobuf slot of at least 8192 bytes\n");
		return NULL;
	}
	transport = calloc(1, sizeof(*transport));
	if (transport == NULL) {
		return NULL;
	}
	transport->transport.opts = *opts;
	TAILQ_INIT(&transport->pool_regions);
	for (uint32_t i = 0; i < NVMF_URMA_IMPORT_BUCKETS; i++) {
		LIST_INIT(&transport->import_cache[i]);
	}
	if (pthread_rwlock_init(&transport->import_cache_lock, NULL) != 0) {
		free(transport);
		return NULL;
	}
	SPDK_NOTICELOG("URMA_FAST_POLL_V1 control_period_us=%u control_qpairs=%u "
		       "retry_qpairs=%u retry_requests=%u\n",
		       NVMF_URMA_CONTROL_POLL_US, NVMF_URMA_CONTROL_QPAIR_BUDGET,
		       NVMF_URMA_RETRY_QPAIR_BUDGET, NVMF_URMA_RETRY_REQ_BUDGET);
	SPDK_NOTICELOG("URMA_TAIL_PROBE_V1 enabled=%u threshold_us=500\n",
		       spdk_urma_tail_probe_enabled());
	spdk_urma_opts_init(&transport->urma_opts);
	json_opts.active_port = transport->urma_opts.active_port;
	json_opts.eid_index = transport->urma_opts.eid_index;
	json_opts.send_jfc_count = transport->urma_opts.send_jfc_count;
	json_opts.recv_jfc_count = transport->urma_opts.recv_jfc_count;
	json_opts.jfc_depth = transport->urma_opts.jfc_depth;
	json_opts.num_jetty_per_ep = transport->urma_opts.num_jetty_per_ep;
	json_opts.jetty_depth = transport->urma_opts.jetty_depth;
	json_opts.priority = transport->urma_opts.priority;
	json_opts.bonding_balance = transport->urma_opts.bonding_balance;
	json_opts.bonding_multipath = transport->urma_opts.bonding_multipath;
	json_opts.numa_affinity = transport->urma_opts.numa_affinity;
	json_opts.reliability_enable = transport->urma_opts.reliability_enable;
	json_opts.reliability_send_jettys = transport->urma_opts.reliability_send_jettys;
	json_opts.reliability_probe = transport->urma_opts.reliability_probe;
	json_opts.reliability_send_timeout_ms = transport->urma_opts.reliability_send_timeout_ms;
	if (opts->transport_specific != NULL &&
	    spdk_json_decode_object_relaxed(opts->transport_specific, g_urma_opts_decoder,
					    SPDK_COUNTOF(g_urma_opts_decoder), &json_opts) != 0) {
		free(json_opts.dev_name);
		free(json_opts.trans_mode);
		free(json_opts.capsule_transport);
		free(json_opts.tp_type);
		pthread_rwlock_destroy(&transport->import_cache_lock);
		free(transport);
		return NULL;
	}
	if (json_opts.dev_name != NULL) {
		snprintf(transport->urma_opts.dev_name, sizeof(transport->urma_opts.dev_name),
			 "%s", json_opts.dev_name);
	}
	if (json_opts.trans_mode != NULL) {
		if (strcasecmp(json_opts.trans_mode, "RC") == 0) {
			transport->urma_opts.transport_mode = URMA_TM_RC;
		} else if (strcasecmp(json_opts.trans_mode, "UM") == 0) {
			transport->urma_opts.transport_mode = URMA_TM_UM;
		} else if (strcasecmp(json_opts.trans_mode, "RM") == 0) {
			transport->urma_opts.transport_mode = URMA_TM_RM;
		} else {
			free(json_opts.dev_name);
			free(json_opts.trans_mode);
			free(json_opts.capsule_transport);
			free(json_opts.tp_type);
			pthread_rwlock_destroy(&transport->import_cache_lock);
			free(transport);
			return NULL;
		}
	}
	if (json_opts.capsule_transport != NULL &&
	    spdk_urma_parse_capsule_transport(json_opts.capsule_transport,
					      &transport->urma_opts.capsule_transport) != 0) {
		SPDK_ERRLOG("Invalid URMA capsule_transport '%s' (expected 'tcp' or 'urma')\n",
			    json_opts.capsule_transport);
		free(json_opts.dev_name);
		free(json_opts.trans_mode);
		free(json_opts.capsule_transport);
		free(json_opts.tp_type);
		pthread_rwlock_destroy(&transport->import_cache_lock);
		free(transport);
		return NULL;
	}
	if (json_opts.jfc_count != 0) {
		json_opts.send_jfc_count = json_opts.jfc_count;
		json_opts.recv_jfc_count = json_opts.jfc_count;
	}
	if (json_opts.jetty_count != 0) {
		json_opts.num_jetty_per_ep = json_opts.jetty_count;
	}
	transport->urma_opts.active_port = json_opts.active_port;
	transport->urma_opts.eid_index = json_opts.eid_index;
	transport->urma_opts.send_jfc_count = json_opts.send_jfc_count;
	transport->urma_opts.recv_jfc_count = json_opts.recv_jfc_count;
	transport->urma_opts.jfc_depth = json_opts.jfc_depth;
	transport->urma_opts.num_jetty_per_ep = json_opts.num_jetty_per_ep;
	transport->urma_opts.jetty_depth = json_opts.jetty_depth;
	transport->urma_opts.priority = json_opts.priority;
	if (json_opts.tp_type != NULL) {
		if (strcasecmp(json_opts.tp_type, "ctp") == 0) {
			transport->urma_opts.tp_type = URMA_CTP;
		} else if (strcasecmp(json_opts.tp_type, "rtp") == 0) {
			transport->urma_opts.tp_type = URMA_RTP;
		} else {
			SPDK_ERRLOG("Invalid URMA tp_type '%s'\n", json_opts.tp_type);
			free(json_opts.dev_name);
			free(json_opts.trans_mode);
			free(json_opts.capsule_transport);
			free(json_opts.tp_type);
			pthread_rwlock_destroy(&transport->import_cache_lock);
			free(transport);
			return NULL;
		}
	}
	transport->urma_opts.bonding_balance = json_opts.bonding_balance;
	transport->urma_opts.bonding_multipath = json_opts.bonding_multipath;
	transport->urma_opts.numa_affinity = json_opts.numa_affinity;
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	if (json_opts.reliability_enable) {
		transport->urma_opts.reliability_enable = true;
	}
	if (json_opts.reliability_send_jettys != 0) {
		transport->urma_opts.reliability_send_jettys = json_opts.reliability_send_jettys;
	}
	if (json_opts.reliability_send_timeout_ms != 0) {
		transport->urma_opts.reliability_send_timeout_ms = json_opts.reliability_send_timeout_ms;
	}
	if (opts->transport_specific != NULL) {
		transport->urma_opts.reliability_probe = json_opts.reliability_probe;
	}
	transport->rel_enabled = transport->urma_opts.reliability_enable;
	if (transport->rel_enabled) {
		if (transport->urma_opts.transport_mode != URMA_TM_RM ||
		    transport->urma_opts.capsule_transport != SPDK_URMA_CAPSULE_TRANSPORT_TCP ||
		    transport->urma_opts.numa_affinity ||
		    transport->urma_opts.reliability_path_count != 1) {
			SPDK_ERRLOG("URMA reliability requires RM, TCP capsule, no NUMA affinity "
				    "and one configured rail (v5)\n");
			free(json_opts.dev_name);
			free(json_opts.trans_mode);
			free(json_opts.capsule_transport);
			free(json_opts.tp_type);
			pthread_rwlock_destroy(&transport->import_cache_lock);
			free(transport);
			return NULL;
		}
	}
#else
	if (json_opts.reliability_enable) {
		SPDK_ERRLOG("reliability requested but CONFIG_URMA_RELIABILITY is disabled\n");
		free(json_opts.dev_name);
		free(json_opts.trans_mode);
		free(json_opts.capsule_transport);
		free(json_opts.tp_type);
		pthread_rwlock_destroy(&transport->import_cache_lock);
		free(transport);
		return NULL;
	}
#endif
	free(json_opts.dev_name);
	free(json_opts.trans_mode);
	free(json_opts.capsule_transport);
	free(json_opts.tp_type);
	transport->urma_opts.max_io_size = max_io_size;
	SPDK_NOTICELOG("URMA iobuf: small=%u large=%u requested_max_io_size=%u "
		       "effective_max_io_size=%u (single buffer)\n",
		       iobuf.small_bufsize, iobuf.large_bufsize, opts->max_io_size, max_io_size);
	if (spdk_urma_device_open(&transport->urma_opts, &transport->device) != 0) {
		/* Modified By Yida(v6): 具体失败阶段由 device_open 内部日志给出，这里带设备名兜底 */
		SPDK_ERRLOG("urma transport create: device open failed for '%s'\n",
			    transport->urma_opts.dev_name);
		pthread_rwlock_destroy(&transport->import_cache_lock);
		free(transport);
		return NULL;
	}
	if (spdk_iobuf_for_each_pool_memory(nvmf_urma_register_iobuf_chunk, transport) != 0) {
		SPDK_ERRLOG("URMA failed to register the complete target iobuf pool\n");
		nvmf_urma_unregister_iobuf_pool(transport);
		spdk_urma_device_close(transport->device);
		pthread_rwlock_destroy(&transport->import_cache_lock);
		free(transport);
		return NULL;
	}
	TAILQ_INIT(&transport->ports);
	TAILQ_INIT(&transport->poll_groups);
	TAILQ_INIT(&transport->pending_handshakes);
	transport->accept_poller = SPDK_POLLER_REGISTER(nvmf_urma_accept, transport, 1000);
	/* Modified By Yida(v3): optional periodic staged-latency dump, e.g.
	 * SPDK_URMA_TARGET_DUMP_SEC=10 ./build/bin/nvmf_tgt ... */
	const char *dump_sec = getenv("SPDK_URMA_TARGET_DUMP_SEC");

	if (dump_sec != NULL || urma_push_profile_enabled()) {
		uint64_t period_us = dump_sec != NULL ? (uint64_t)atoi(dump_sec) * 1000000ULL :
				     10 * 1000000ULL;

		if (period_us > 0) {
			transport->dump_poller = SPDK_POLLER_REGISTER(nvmf_urma_timing_dump_poller,
							transport, period_us);
		}
	}
	return &transport->transport;
}

static void
nvmf_urma_dump_opts(struct spdk_nvmf_transport *base, struct spdk_json_write_ctx *w)
{
	struct nvmf_urma_transport *transport = SPDK_CONTAINEROF(base, struct nvmf_urma_transport, transport);
	struct spdk_iobuf_opts iobuf = {};
	const char *mode = transport->urma_opts.transport_mode == URMA_TM_RC ? "RC" :
			   transport->urma_opts.transport_mode == URMA_TM_UM ? "UM" : "RM";

	spdk_json_write_named_string(w, "dev_name", transport->device->dev_name);
	spdk_json_write_named_string(w, "trans_mode", mode);
	spdk_json_write_named_string(w, "capsule_transport",
				     spdk_urma_capsule_transport_name(
					     transport->urma_opts.capsule_transport));
	spdk_json_write_named_int32(w, "active_port", transport->device->active_port);
	spdk_json_write_named_uint32(w, "eid_index", transport->device->eid_index);
	spdk_json_write_named_uint32(w, "send_jfc_count", transport->device->send_jfc_count);
	spdk_json_write_named_uint32(w, "recv_jfc_count", transport->device->recv_jfc_count);
	spdk_json_write_named_uint32(w, "jfc_depth", transport->urma_opts.jfc_depth);
	spdk_json_write_named_uint32(w, "num_jetty_per_ep", transport->urma_opts.num_jetty_per_ep);
	spdk_json_write_named_uint32(w, "jetty_depth", transport->urma_opts.jetty_depth);
	spdk_json_write_named_int32(w, "priority", transport->device->priority);
	spdk_json_write_named_string(w, "tp_type",
				     transport->urma_opts.tp_type == URMA_CTP ? "ctp" : "rtp");
	spdk_json_write_named_bool(w, "bonding_balance", transport->urma_opts.bonding_balance);
	spdk_json_write_named_bool(w, "bonding_multipath", transport->urma_opts.bonding_multipath);
	spdk_json_write_named_bool(w, "numa_affinity", transport->urma_opts.numa_affinity);
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	spdk_json_write_named_bool(w, "reliability_enable", transport->urma_opts.reliability_enable);
	spdk_json_write_named_uint32(w, "reliability_send_jettys",
				     transport->urma_opts.reliability_send_jettys);
	spdk_json_write_named_bool(w, "reliability_probe", transport->urma_opts.reliability_probe);
	spdk_json_write_named_uint32(w, "reliability_send_timeout_ms",
				     transport->urma_opts.reliability_send_timeout_ms);
#endif
	spdk_json_write_named_uint32(w, "effective_max_io_size", transport->urma_opts.max_io_size);
	spdk_iobuf_get_opts(&iobuf, sizeof(iobuf));
	spdk_json_write_named_uint32(w, "iobuf_small_bufsize", iobuf.small_bufsize);
	spdk_json_write_named_uint32(w, "iobuf_large_bufsize", iobuf.large_bufsize);
}

static void
nvmf_urma_destroy(struct spdk_nvmf_transport *base,
		   spdk_nvmf_transport_destroy_done_cb cb_fn, void *cb_arg)
{
	struct nvmf_urma_transport *transport = SPDK_CONTAINEROF(base, struct nvmf_urma_transport, transport);
	struct nvmf_urma_port *port, *tmp;
	struct nvmf_urma_qpair *uqpair, *qtmp;

	transport->destroying = true;
	spdk_poller_unregister(&transport->accept_poller);
	TAILQ_FOREACH_SAFE(uqpair, &transport->pending_handshakes, handshake_link, qtmp) {
		nvmf_urma_accept_reject(uqpair);
	}
	assert(TAILQ_EMPTY(&transport->pending_handshakes));
	/* Modified By Yida(v3): stop periodic dump and print final staged latencies */
	spdk_poller_unregister(&transport->dump_poller);
	nvmf_urma_timing_dump();
	/* Modified By Yida(v4): final per-I/O rx trace for the last round */
	nvmf_urma_rx_trace_dump();
	TAILQ_FOREACH_SAFE(port, &transport->ports, link, tmp) {
		TAILQ_REMOVE(&transport->ports, port, link);
		close(port->fd);
		free(port);
	}
	nvmf_urma_unregister_iobuf_pool(transport);
	nvmf_urma_import_cache_fini(transport);
	pthread_rwlock_destroy(&transport->import_cache_lock);
	spdk_urma_device_close(transport->device);
	free(transport);
	if (cb_fn != NULL) {
		cb_fn(cb_arg);
	}
}

static int
nvmf_urma_listen(struct spdk_nvmf_transport *base, const struct spdk_nvme_transport_id *trid,
		  struct spdk_nvmf_listen_opts *opts)
{
	struct nvmf_urma_transport *transport = SPDK_CONTAINEROF(base, struct nvmf_urma_transport, transport);
	struct nvmf_urma_port *port;
	struct addrinfo hints = {}, *result = NULL, *it;
	int rc = -EINVAL, one = 1;

	hints.ai_family = trid->adrfam == SPDK_NVMF_ADRFAM_IPV6 ? AF_INET6 : AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_PASSIVE;
	if (getaddrinfo(trid->traddr[0] == '\0' ? NULL : trid->traddr, trid->trsvcid,
			&hints, &result) != 0) {
		return -EINVAL;
	}
	port = calloc(1, sizeof(*port));
	if (port == NULL) {
		freeaddrinfo(result);
		return -ENOMEM;
	}
	port->fd = -1;
	for (it = result; it != NULL; it = it->ai_next) {
		port->fd = socket(it->ai_family, it->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK,
				  it->ai_protocol);
		if (port->fd < 0) {
			continue;
		}
		setsockopt(port->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (bind(port->fd, it->ai_addr, it->ai_addrlen) == 0 && listen(port->fd, 512) == 0) {
			rc = 0;
			break;
		}
		close(port->fd);
		port->fd = -1;
	}
	freeaddrinfo(result);
	if (rc != 0) {
		free(port);
		return rc;
	}
	port->trid = *trid;
	TAILQ_INSERT_TAIL(&transport->ports, port, link);
	return 0;
}

static void
nvmf_urma_stop_listen(struct spdk_nvmf_transport *base, const struct spdk_nvme_transport_id *trid)
{
	struct nvmf_urma_transport *transport = SPDK_CONTAINEROF(base, struct nvmf_urma_transport, transport);
	struct nvmf_urma_port *port, *tmp;
	TAILQ_FOREACH_SAFE(port, &transport->ports, link, tmp) {
		if (spdk_nvme_transport_id_compare(&port->trid, trid) == 0) {
			TAILQ_REMOVE(&transport->ports, port, link);
			close(port->fd);
			free(port);
			return;
		}
	}
}

static struct spdk_nvmf_transport_poll_group *
nvmf_urma_poll_group_create(struct spdk_nvmf_transport *base, struct spdk_nvmf_poll_group *group)
{
	struct nvmf_urma_transport *transport = SPDK_CONTAINEROF(base, struct nvmf_urma_transport, transport);
	struct nvmf_urma_poll_group *ugroup = calloc(1, sizeof(*ugroup));
	if (ugroup == NULL) {
		return NULL;
	}
	if (spdk_urma_tail_probe_enabled()) {
		ugroup->recv_probes = calloc(transport->device->recv_jfc_count,
					    sizeof(*ugroup->recv_probes));
		if (ugroup->recv_probes == NULL) {
			free(ugroup);
			return NULL;
		}
	}
	ugroup->group.transport = base;
	ugroup->group.group = group;
	TAILQ_INIT(&ugroup->qpairs);
	TAILQ_INIT(&ugroup->retry_qpairs);
	if (transport->urma_opts.capsule_transport == SPDK_URMA_CAPSULE_TRANSPORT_URMA) {
		ugroup->control_poller = SPDK_POLLER_REGISTER(nvmf_urma_control_poll, ugroup,
							    NVMF_URMA_CONTROL_POLL_US);
		if (ugroup->control_poller == NULL) {
			free(ugroup->recv_probes);
			free(ugroup);
			return NULL;
		}
	}
	ugroup->worker_index = transport->next_worker_index++;
	transport->worker_count++;
	TAILQ_INSERT_TAIL(&transport->poll_groups, ugroup, link);
	return &ugroup->group;
}

static void
nvmf_urma_poll_group_destroy(struct spdk_nvmf_transport_poll_group *base)
{
	struct nvmf_urma_poll_group *group = SPDK_CONTAINEROF(base, struct nvmf_urma_poll_group, group);
	struct nvmf_urma_transport *transport = SPDK_CONTAINEROF(base->transport,
							 struct nvmf_urma_transport, transport);
	struct nvmf_urma_poll_group *it;

	assert(TAILQ_EMPTY(&group->qpairs));
	assert(TAILQ_EMPTY(&group->retry_qpairs));
	spdk_poller_unregister(&group->control_poller);
	TAILQ_REMOVE(&transport->poll_groups, group, link);
	assert(transport->worker_count > 0);
	transport->worker_count--;
	transport->next_worker_index = 0;
	TAILQ_FOREACH(it, &transport->poll_groups, link) {
		it->worker_index = transport->next_worker_index++;
	}
	free(group->recv_probes);
	free(group);
}

static int
nvmf_urma_poll_group_add(struct spdk_nvmf_transport_poll_group *base, struct spdk_nvmf_qpair *qpair)
{
	struct nvmf_urma_poll_group *group = SPDK_CONTAINEROF(base, struct nvmf_urma_poll_group, group);
	struct nvmf_urma_qpair *uqpair = nvmf_urma_qpair(qpair);
	int rc;

	uqpair->resource_count = base->transport->opts.max_queue_depth;
	uqpair->reqs = calloc(uqpair->resource_count, sizeof(*uqpair->reqs));
	if (uqpair->reqs == NULL) {
		return -ENOMEM;
	}
	for (uint32_t i = 0; i < uqpair->resource_count; i++) {
		struct nvmf_urma_req *ureq = &uqpair->reqs[i];
		ureq->cqe.type = NVMF_URMA_CQE_DATA;
		ureq->cqe.owner = ureq;
		ureq->req.qpair = qpair;
		ureq->req.cmd = &ureq->cmd;
		ureq->req.rsp = &ureq->rsp;
		TAILQ_INSERT_TAIL(&uqpair->free_reqs, ureq, link);
	}
	uqpair->group = group;
	uqpair->thread = spdk_get_thread();
	rc = nvmf_urma_capsule_resources_init(uqpair);
	if (rc != 0) {
		SPDK_ERRLOG("URMA_DIAG role=target stage=rx_init owner=%p peer=%s service=%s "
			    "qid=%u rc=%d\n", uqpair, uqpair->peer_addr, uqpair->service,
			    uqpair->qpair.qid, rc);
		uqpair->thread = NULL;
		uqpair->group = NULL;
		free(uqpair->reqs);
		uqpair->reqs = NULL;
		uqpair->resource_count = 0;
		return rc;
	}
	TAILQ_INSERT_TAIL(&group->qpairs, uqpair, link);
	uqpair->group_linked = true;
	group->qpair_count++;
	if (spdk_urma_diag_enabled()) {
		SPDK_NOTICELOG("URMA_DIAG role=target stage=rx_ready owner=%p peer=%s service=%s "
			       "qid=%u recv_count=%u tx_count=%u\n", uqpair, uqpair->peer_addr,
			       uqpair->service, uqpair->qpair.qid, uqpair->capsule_rx_count,
			       uqpair->capsule_tx_count);
	}
	return 0;
}

/* A detached/draining qpair retains group for buffer release, but must not
 * enqueue work on that group's live scheduling lists. All updates are owner-local. */
static void
nvmf_urma_response_retry_update(struct nvmf_urma_qpair *uqpair)
{
	struct nvmf_urma_poll_group *group = uqpair->group;
	bool pending = uqpair->group_linked && uqpair->pending_responses != 0;

	if (pending && !uqpair->retry_queued) {
		TAILQ_INSERT_TAIL(&group->retry_qpairs, uqpair, retry_link);
		uqpair->retry_queued = true;
		group->retry_qpair_count++;
	} else if (!pending && uqpair->retry_queued) {
		TAILQ_REMOVE(&group->retry_qpairs, uqpair, retry_link);
		uqpair->retry_queued = false;
		assert(group->retry_qpair_count > 0);
		group->retry_qpair_count--;
	}
}

static void
nvmf_urma_response_wait_begin(struct nvmf_urma_req *ureq)
{
	struct nvmf_urma_qpair *uqpair = nvmf_urma_qpair(ureq->req.qpair);

	if (ureq->state != NVMF_URMA_REQ_WAIT_TX) {
		ureq->state = NVMF_URMA_REQ_WAIT_TX;
		uqpair->pending_responses++;
		nvmf_urma_response_retry_update(uqpair);
	}
}

static void
nvmf_urma_response_wait_end(struct nvmf_urma_req *ureq)
{
	struct nvmf_urma_qpair *uqpair = nvmf_urma_qpair(ureq->req.qpair);

	if (ureq->state == NVMF_URMA_REQ_WAIT_TX) {
		assert(uqpair->pending_responses > 0);
		uqpair->pending_responses--;
		ureq->state = NVMF_URMA_REQ_EXECUTING;
		nvmf_urma_response_retry_update(uqpair);
	}
}

static int
nvmf_urma_poll_group_remove(struct spdk_nvmf_transport_poll_group *base, struct spdk_nvmf_qpair *qpair)
{
	struct nvmf_urma_qpair *uqpair = nvmf_urma_qpair(qpair);
	if (uqpair->group_linked) {
		TAILQ_REMOVE(&uqpair->group->qpairs, uqpair, link);
		uqpair->group_linked = false;
		assert(uqpair->group->qpair_count > 0);
		uqpair->group->qpair_count--;
		nvmf_urma_response_retry_update(uqpair);
	}
	return 0;
}

static void nvmf_urma_release_req(struct nvmf_urma_req *ureq);

static void
nvmf_urma_disconnect_qpair_at(struct nvmf_urma_qpair *uqpair, const char *caller, int line)
{
	int rc;

	if (spdk_urma_diag_enabled()) {
		SPDK_ERRLOG("URMA_DIAG role=target stage=disconnect owner=%p peer=%s service=%s "
			    "qid=%u caller=%s:%d active=%d fd=%d\n", uqpair,
			    uqpair->peer_addr, uqpair->service, uqpair->qpair.qid, caller, line,
			    spdk_nvmf_qpair_is_active(&uqpair->qpair), uqpair->fd);
	}
	if (!spdk_nvmf_qpair_is_active(&uqpair->qpair)) {
		return;
	}
	rc = spdk_nvmf_qpair_disconnect(&uqpair->qpair);
	if (rc != 0 && rc != -EINPROGRESS) {
		SPDK_ERRLOG("Failed to disconnect URMA qpair qid=%u, rc=%d\n",
			    uqpair->qpair.qid, rc);
	}
}

#define nvmf_urma_disconnect_qpair(qpair) \
	nvmf_urma_disconnect_qpair_at((qpair), __func__, __LINE__)

#ifdef SPDK_CONFIG_URMA_RELIABILITY
static void nvmf_urma_rel_reap_deferred(struct nvmf_urma_qpair *uqpair);
#endif

/* Every completion-enabled WR owns a lifetime reference before it becomes
 * visible to the device.  A polled CR keeps that same reference while it is in
 * a stack batch or queued to the qpair thread, so neither window is invisible
 * to this drain predicate. */
static bool
nvmf_urma_qpair_drained(struct nvmf_urma_qpair *uqpair)
{
	if (!TAILQ_EMPTY(&uqpair->working_reqs) ||
	    spdk_urma_lifetime_refs(&uqpair->lifetime) != 0) {
		return false;
	}
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	if (uqpair->rel_dev != NULL) {
		nvmf_urma_rel_reap_deferred(uqpair);
		if (!TAILQ_EMPTY(&uqpair->rel_deferred)) {
			return false;
		}
		for (int i = 0; i < NVMF_URMA_REL_CACHE_SIZE; i++) {
			struct nvmf_urma_rel_local_cache *lc = &uqpair->rel_local_cache[i];
			struct nvmf_urma_rel_remote_cache *rc = &uqpair->rel_remote_cache[i];

			if (lc->used) {
				int rc = urma_rel_release_segment(uqpair->rel_dev, lc->handle);

				if (rc == -EBUSY) {
					return false;
				}
				lc->used = false;
				lc->handle = NULL;
			}
			if (rc->used) {
				int rc2 = urma_rel_release_segment(uqpair->rel_dev, rc->handle);

				if (rc2 == -EBUSY) {
					return false;
				}
				rc->used = false;
				rc->handle = NULL;
			}
		}
		if (!uqpair->rel_closed) {
			(void)urma_rel_device_begin_stop(uqpair->rel_dev);
			if (urma_rel_device_close(uqpair->rel_dev) != 0) {
				return false;
			}
			uqpair->rel_closed = true;
		}
	}
#endif
	return true;
}

static bool
nvmf_urma_unimport_transient(struct nvmf_urma_req *ureq)
{
	struct nvmf_urma_qpair *uqpair = nvmf_urma_qpair(ureq->req.qpair);

	if ((ureq->remote_data.flags & SPDK_URMA_DATA_TRANSIENT) == 0 ||
	    ureq->remote_seg == NULL || ureq->remote_seg_cached) {
		return true;
	}
	if (urma_unimport_seg(ureq->remote_seg) != URMA_SUCCESS) {
		/* Preserve provider-owned context bytes and retry on the qpair's
		 * owner thread. This also keeps a closing qpair from being freed. */
		if (ureq->state != NVMF_URMA_REQ_WAIT_TX) {
			SPDK_ERRLOG("URMA transient segment unimport failed; retrying: "
				    "qid=%u cid=%u\n", uqpair->qpair.qid, ureq->cmd.nvme_cmd.cid);
			nvmf_urma_response_wait_begin(ureq);
		}
		return false;
	}
	free(ureq->remote_seg_handle);
	ureq->remote_seg = NULL;
	ureq->remote_seg_handle = NULL;
	return true;
}

#ifdef SPDK_CONFIG_URMA_RELIABILITY
static int nvmf_urma_process_completion(const urma_cr_t *completion);
static int nvmf_urma_send_response(struct nvmf_urma_req *ureq);

static void
nvmf_urma_rel_defer(struct nvmf_urma_qpair *uqpair, urma_target_seg_t *local,
		    urma_target_seg_t *remote)
{
	struct nvmf_urma_rel_deferred *d;

	if (local == NULL && remote == NULL) {
		return;
	}
	d = calloc(1, sizeof(*d));
	if (d == NULL) {
		SPDK_ERRLOG("URMA reliability deferred segment allocation failed\n");
		return;
	}
	d->local = local;
	d->remote = remote;
	TAILQ_INSERT_TAIL(&uqpair->rel_deferred, d, link);
}

static void
nvmf_urma_rel_reap_deferred(struct nvmf_urma_qpair *uqpair)
{
	struct nvmf_urma_rel_deferred *d, *tmp;

	TAILQ_FOREACH_SAFE(d, &uqpair->rel_deferred, link, tmp) {
		bool done = true;

		if (d->local != NULL) {
			int rc = urma_rel_release_segment(uqpair->rel_dev, d->local);

			if (rc == 0) {
				d->local = NULL;
			} else if (rc == -EBUSY) {
				done = false;
			} else {
				SPDK_ERRLOG("URMA reliability local segment release rc=%d\n", rc);
				d->local = NULL;
			}
		}
		if (d->remote != NULL) {
			int rc = urma_rel_release_segment(uqpair->rel_dev, d->remote);

			if (rc == 0) {
				d->remote = NULL;
			} else if (rc == -EBUSY) {
				done = false;
			} else {
				SPDK_ERRLOG("URMA reliability remote segment release rc=%d\n", rc);
				d->remote = NULL;
			}
		}
		if (done) {
			TAILQ_REMOVE(&uqpair->rel_deferred, d, link);
			free(d);
		}
	}
}

static void
nvmf_urma_rel_release_req_segments(struct nvmf_urma_req *ureq)
{
	struct nvmf_urma_qpair *uqpair = nvmf_urma_qpair(ureq->req.qpair);
	urma_target_seg_t *local = ureq->rel_local_seg;
	urma_target_seg_t *remote = ureq->rel_remote_seg;

	if (ureq->rel_local_cached) {
		local = NULL;
	}
	if (ureq->rel_remote_cached) {
		remote = NULL;
	}
	ureq->rel_local_seg = NULL;
	ureq->rel_remote_seg = NULL;
	ureq->rel_local_cached = false;
	ureq->rel_remote_cached = false;
	if (local == NULL && remote == NULL) {
		return;
	}
	nvmf_urma_rel_defer(uqpair, local, remote);
	nvmf_urma_rel_reap_deferred(uqpair);
}

static void
nvmf_urma_rel_wait_remove(struct nvmf_urma_req *ureq)
{
	struct nvmf_urma_qpair *uqpair = nvmf_urma_qpair(ureq->req.qpair);

	if (ureq->rel_waiting) {
		TAILQ_REMOVE(&uqpair->rel_wait, ureq, rel_link);
		ureq->rel_waiting = false;
	}
}

static void
nvmf_urma_rel_wait_enqueue(struct nvmf_urma_req *ureq, bool push)
{
	struct nvmf_urma_qpair *uqpair = nvmf_urma_qpair(ureq->req.qpair);

	if (!ureq->rel_waiting) {
		ureq->rel_push = push;
		ureq->rel_waiting = true;
		TAILQ_INSERT_TAIL(&uqpair->rel_wait, ureq, rel_link);
	}
}

static int
nvmf_urma_rel_post_data(struct nvmf_urma_req *ureq, bool push)
{
	struct nvmf_urma_qpair *uqpair = nvmf_urma_qpair(ureq->req.qpair);
	uint32_t length = ureq->req.length;
	void *local_addr = push && ureq->exchange.dma_source ?
			   ureq->exchange.dma_source : ureq->req.iov[0].iov_base;
	uint32_t lane = 0;
	uint64_t cookie = (uint64_t)(uintptr_t)&ureq->cqe;
	int rc;

	if (uqpair->rel_dev == NULL || uqpair->rel_target == NULL) {
		return -ESHUTDOWN;
	}
	if (ureq->req.iovcnt != 1 || local_addr == NULL || length == 0) {
		return -ENOTSUP;
	}
	if (ureq->rel_local_seg == NULL) {
		urma_target_seg_t *handle = NULL;
		bool cached = false;

		for (int i = 0; i < NVMF_URMA_REL_CACHE_SIZE; i++) {
			struct nvmf_urma_rel_local_cache *e = &uqpair->rel_local_cache[i];

			if (e->used && e->addr == local_addr && e->length == length) {
				handle = e->handle;
				cached = true;
				break;
			}
		}
		if (handle == NULL) {
			handle = urma_rel_register_local(
					 uqpair->rel_dev, local_addr, length,
					 URMA_ACCESS_READ | URMA_ACCESS_WRITE);
			if (handle == NULL) {
				SPDK_ERRLOG("URMA reliability local register failed qid=%u len=%u\n",
					    uqpair->qpair.qid, length);
				return -ENOMEM;
			}
			for (int i = 0; i < NVMF_URMA_REL_CACHE_SIZE; i++) {
				struct nvmf_urma_rel_local_cache *e = &uqpair->rel_local_cache[i];

				if (!e->used) {
					e->used = true;
					e->addr = local_addr;
					e->length = length;
					e->handle = handle;
					cached = true;
					break;
				}
			}
		}
		ureq->rel_local_seg = handle;
		ureq->rel_local_cached = cached;
	}
	if (ureq->rel_remote_seg == NULL) {
		urma_target_seg_t *handle = NULL;
		bool cached = false;

		for (int i = 0; i < NVMF_URMA_REL_CACHE_SIZE; i++) {
			struct nvmf_urma_rel_remote_cache *e = &uqpair->rel_remote_cache[i];

			if (e->used &&
			    memcmp(&e->seg, &ureq->remote_data.seg, sizeof(e->seg)) == 0) {
				handle = e->handle;
				cached = true;
				break;
			}
		}
		if (handle == NULL) {
			handle = urma_rel_import_remote(
					 uqpair->rel_dev, &ureq->remote_data.seg, 1,
					 &lane, URMA_ACCESS_READ | URMA_ACCESS_WRITE);
			if (handle == NULL) {
				SPDK_ERRLOG("URMA reliability remote import failed qid=%u cid=%u\n",
					    uqpair->qpair.qid, ureq->cmd.nvme_cmd.cid);
				nvmf_urma_rel_release_req_segments(ureq);
				return -EIO;
			}
			for (int i = 0; i < NVMF_URMA_REL_CACHE_SIZE; i++) {
				struct nvmf_urma_rel_remote_cache *e = &uqpair->rel_remote_cache[i];

				if (!e->used) {
					e->used = true;
					e->seg = ureq->remote_data.seg;
					e->handle = handle;
					cached = true;
					break;
				}
			}
		}
		ureq->rel_remote_seg = handle;
		ureq->rel_remote_cached = cached;
	}
	if (!spdk_urma_lifetime_try_get(&uqpair->lifetime)) {
		return -ESHUTDOWN;
	}
	ureq->post_tick = spdk_get_ticks();
	rc = urma_rel_post_rw(uqpair->rel_dev, !push, uqpair->rel_target,
			      ureq->rel_local_seg, local_addr, ureq->rel_remote_seg,
			      (void *)(uintptr_t)ureq->remote_data.address, length,
			      cookie, 0);
	if (rc != 0) {
		spdk_urma_lifetime_put(&uqpair->lifetime);
		if (rc == -EAGAIN) {
			return rc;
		}
		SPDK_ERRLOG("URMA reliability data post failed qid=%u cid=%u push=%d rc=%d\n",
			    uqpair->qpair.qid, ureq->cmd.nvme_cmd.cid, push, rc);
		nvmf_urma_rel_release_req_segments(ureq);
		return rc;
	}
	ureq->state = push ? NVMF_URMA_REQ_PUSHING : NVMF_URMA_REQ_PULLING;
	return 0;
}

static void
nvmf_urma_rel_retry_wait(struct nvmf_urma_qpair *uqpair, int *total)
{
	struct nvmf_urma_req *ureq, *tmp;

	TAILQ_FOREACH_SAFE(ureq, &uqpair->rel_wait, rel_link, tmp) {
		bool push = ureq->rel_push;
		int rc;

		if (spdk_urma_lifetime_is_closing(&uqpair->lifetime)) {
			nvmf_urma_rel_wait_remove(ureq);
			nvmf_urma_rel_release_req_segments(ureq);
			nvmf_urma_release_req(ureq);
			continue;
		}
		rc = nvmf_urma_rel_post_data(ureq, push);
		if (rc == -EAGAIN) {
			continue;
		}
		nvmf_urma_rel_wait_remove(ureq);
		if (rc != 0) {
			ureq->rsp.nvme_cpl.status.sct = SPDK_NVME_SCT_GENERIC;
			ureq->rsp.nvme_cpl.status.sc = SPDK_NVME_SC_INTERNAL_DEVICE_ERROR;
			if (nvmf_urma_send_response(ureq) != 0) {
				nvmf_urma_disconnect_qpair(uqpair);
			}
		}
		if (total != NULL) {
			(*total)++;
		}
	}
}

static void
nvmf_urma_rel_poll_qpair(struct nvmf_urma_qpair *uqpair, int *total)
{
	urma_cr_t records[32];
	bool unknown[32];

	if (uqpair->rel_dev == NULL) {
		return;
	}
	nvmf_urma_rel_reap_deferred(uqpair);
	nvmf_urma_rel_retry_wait(uqpair, total);
	for (;;) {
		int n = urma_rel_poll(uqpair->rel_dev, records, unknown,
				      SPDK_COUNTOF(records));
		if (n <= 0) {
			if (n < 0) {
				SPDK_ERRLOG("URMA reliability poll failed qid=%u rc=%d\n",
					    uqpair->qpair.qid, n);
				nvmf_urma_disconnect_qpair(uqpair);
			}
			break;
		}
		for (int i = 0; i < n; i++) {
			urma_cr_t cr = records[i];

			if (unknown[i]) {
				/* Ambiguous DMA completion: never report success and
				 * never replay the WR. */
				cr.status = URMA_CR_WR_FLUSH_ERR;
				cr.completion_len = 0;
				nvmf_urma_disconnect_qpair(uqpair);
			}
			if (nvmf_urma_process_completion(&cr) < 0) {
				nvmf_urma_disconnect_qpair(uqpair);
				break;
			}
			if (total != NULL) {
				(*total)++;
			}
		}
	}
	nvmf_urma_rel_reap_deferred(uqpair);
}
#endif

static int
nvmf_urma_send_response(struct nvmf_urma_req *ureq)
{
	struct nvmf_urma_qpair *uqpair = nvmf_urma_qpair(ureq->req.qpair);
	struct spdk_urma_msg_hdr hdr = {};
	struct spdk_urma_capsule_rsp rsp = {
		.cpl = ureq->rsp.nvme_cpl,
		.stage = ureq->stage_trace,
	};
	int rc;
	uint64_t slot_wait_ticks = 0;
	uint64_t t_rsp0 = spdk_get_ticks(); /* Modified By Yida(v3): W10 start */

	/* All data WRs have completed before a response is sent. The initiator
	 * may ungrant a transient segment as soon as it receives these bytes,
	 * so retire our import first, including on error and TX-backpressure
	 * paths. A retry observes NULL and cannot unimport it twice. */
	if (!nvmf_urma_unimport_transient(ureq)) {
		return 0;
	}
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	nvmf_urma_rel_release_req_segments(ureq);
#endif

	/* SE_Review #2: 错误路径（数据搬运 post 失败、CR 错误）可能在
	 * nvmf_urma_req_complete() 之前直接走响应，而 rsp 在收命令时被清零。
	 * 在所有响应的唯一必经点兜底填身份字段，req_complete 里的赋值是幂等的。 */
	if (ureq->rsp.nvme_cpl.cid != ureq->cmd.nvme_cmd.cid) {
		if (ureq->rsp.nvme_cpl.cid == 0 && ureq->cmd.nvme_cmd.cid != 0) {
			SPDK_WARNLOG("response reached with CID=0 (cmd cid=%u), identity filled late\n",
				     ureq->cmd.nvme_cmd.cid);
		}
		ureq->rsp.nvme_cpl.cid = ureq->cmd.nvme_cmd.cid;
	}
	ureq->rsp.nvme_cpl.sqid = uqpair->qpair.qid;
	rsp.cpl = ureq->rsp.nvme_cpl;

	hdr.magic = SPDK_URMA_WIRE_MAGIC;
	hdr.version = spdk_urma_wire_version_for(&uqpair->transport->urma_opts);
	hdr.type = SPDK_URMA_MSG_CAPSULE_RSP;
	hdr.length = sizeof(rsp);
	hdr.qid = uqpair->qpair.qid;
	/* Keep the wire bytes identical across transports. Raw SEND copies this
	 * stack frame inline; bonding copies it into a registered slot whose
	 * lifetime extends through SEND completion. */
	if (uqpair->capsule_transport == SPDK_URMA_CAPSULE_TRANSPORT_URMA) {
		struct spdk_urma_capsule_rsp_frame frame = {
			.hdr = hdr,
			.capsule = rsp,
		};
		urma_sge_t sge = {
			.addr = (uint64_t)&frame,
			.len = sizeof(frame),
		};
		urma_jfs_wr_t wr = {}, *bad_wr = NULL;
		uint32_t jetty_index;
		urma_status_t post_status;
		struct nvmf_urma_rsp_tx_slot *slot = NULL;

		if (spdk_urma_lifetime_is_closing(&uqpair->lifetime)) {
			nvmf_urma_release_req(ureq);
			return -ESHUTDOWN;
		}
		if (strncmp(uqpair->device->dev_name, "bonding", 7) == 0) {
			slot = nvmf_urma_rsp_tx_acquire(uqpair);
			if (slot == NULL) {
				if ((rsp.stage.flags & SPDK_URMA_STAGE_TRACE_PARENT) && !ureq->first_slot_wait_tick) {
					ureq->first_slot_wait_tick = spdk_get_ticks();
				}
				/* A response may reach the peer before our SEND CR is
				 * polled. Hold this request and retry after TX completions. */
				if (ureq->state != NVMF_URMA_REQ_WAIT_TX) {
					nvmf_urma_response_wait_begin(ureq);
				}
				return 0;
			}
			if (ureq->first_slot_wait_tick) {
				slot_wait_ticks = spdk_get_ticks() - ureq->first_slot_wait_tick;
			}
			slot->frame = frame;
			slot->post_tick = spdk_get_ticks();
			sge.addr = (uint64_t)&slot->frame;
			sge.tseg = spdk_urma_memory_region_get_tseg(uqpair->capsule_tx_region);
		}
		nvmf_urma_response_wait_end(ureq);
		wr.opcode = URMA_OPC_SEND;
		wr.flag.bs.complete_enable = 1;
		wr.flag.bs.inline_flag = slot == NULL;
		jetty_index = nvmf_urma_next_jetty(uqpair);
		wr.tjetty = uqpair->target_jettys[jetty_index];
		wr.user_ctx = slot != NULL ? (uint64_t)&slot->cqe :
			      (uint64_t)&uqpair->capsule_tx_cqe;
		wr.send.src.sge = &sge;
		wr.send.src.num_sge = 1;
		if (!spdk_urma_lifetime_try_get(&uqpair->lifetime)) {
			rc = -ESHUTDOWN;
		} else if ((post_status = urma_post_jetty_send_wr(uqpair->jettys[jetty_index], &wr,
							      &bad_wr)) != URMA_SUCCESS) {
			SPDK_ERRLOG("URMA_DIAG role=target stage=response_send owner=%p "
				    "peer=%s service=%s qid=%u cid=%u provider_status=%d bad_wr=%p\n",
				    uqpair, uqpair->peer_addr, uqpair->service, uqpair->qpair.qid,
				    rsp.cpl.cid, post_status, bad_wr);
			spdk_urma_lifetime_put(&uqpair->lifetime);
			rc = -EIO;
		} else {
			rc = 0;
		}
		if (rc != 0 && slot != NULL) {
			__atomic_store_n(&slot->busy, false, __ATOMIC_RELEASE);
		}
	} else {
		uint8_t msg[sizeof(hdr) + sizeof(rsp)];

		nvmf_urma_response_wait_end(ureq);
		memcpy(msg, &hdr, sizeof(hdr));
		memcpy(msg + sizeof(hdr), &rsp, sizeof(rsp));
		rc = nvmf_urma_write_full(uqpair->fd, msg, sizeof(msg));
	}
	if (rsp.stage.flags & SPDK_URMA_STAGE_TRACE_PARENT) {
		uint64_t post_done = spdk_get_ticks();
		do {
			const struct spdk_diag_field fields[] = {
			    {"trace_seq", (uint64_t)(rsp.stage.trace_seq), false},
			    {"qid", (uint64_t)(uqpair->qpair.qid), false},
			    {"cid", (uint64_t)(rsp.cpl.cid), false},
			    {"nsid", (uint64_t)(ureq->cmd.nvme_cmd.nsid), false},
			    {"target_rx_tick", (uint64_t)(rsp.stage.rx_tick), false},
			    {"target_hz", (uint64_t)(rsp.stage.target_ticks_hz), false},
			    {"data_cpl_tick", (uint64_t)(rsp.stage.data_cpl_tick), false},
			    {"rsp_post_done_tick", (uint64_t)(post_done), false},
			    {"slot_wait_ticks", (uint64_t)(slot_wait_ticks), false},
			    {"cache_wait_ticks", (uint64_t)(ureq->exchange.read_elapsed_ticks),
			     false},
			    {"fill_id", (uint64_t)(ureq->exchange.read_fill_id), false},
			    {"fill_created_ns", (uint64_t)(ureq->exchange.read_fill_created_ns),
			     false},
			    {"fill_ready_ns", (uint64_t)(ureq->exchange.read_fill_ready_ns), false},
			    {"wait_observed_ns", (uint64_t)(ureq->exchange.read_wait_observed_ns),
			     false},
			    {"copy_done_ns", (uint64_t)(ureq->exchange.read_copy_done_ns), false},
			    {"rc", (uint64_t)(rc), true},
			};
			spdk_diag_record(
			    "URMA_CHILD_TARGET", fields, sizeof(fields) / sizeof(fields[0]),
			    "cache_path",
			    ureq->exchange.read_path ? ureq->exchange.read_path : "unknown",
			    "cache",
			    ureq->exchange.read_cache_name ? ureq->exchange.read_cache_name
							   : "unknown");
		} while (0);
	}
	/* Review doc32: rc=0 on a TCP write proves only that bytes entered the
	 * socket, not that master received/parsed/matched the response.  Log the
	 * full send-side correlation for Admin requests too; the initiator now
	 * logs the receiving/matching half. */
	if (SPDK_URMA_DIAG_ADMIN(uqpair->qpair.qid, ureq->cmd.nvme_cmd.opc,
				 ureq->stage_trace.flags)) {
		SPDK_NOTICELOG("URMA_DIAG role=target stage=response_post owner=%p peer=%s service=%s "
			       "qid=%u cid=%u opcode=%u fctype=%u rc=%d sct=%u sc=%u tx_mode=%s\n",
			       uqpair, uqpair->peer_addr, uqpair->service, uqpair->qpair.qid,
			       rsp.cpl.cid, ureq->cmd.nvme_cmd.opc,
			       SPDK_URMA_DIAG_FCTYPE(ureq->cmd.nvme_cmd.opc, &ureq->cmd.nvme_cmd),
			       rc, rsp.cpl.status.sct, rsp.cpl.status.sc,
			       uqpair->capsule_transport == SPDK_URMA_CAPSULE_TRANSPORT_TCP ? "tcp" :
			       (uqpair->capsule_tx_region != NULL ? "registered" : "inline"));
	}
	/* Modified By Yida(v3): W10 send rsp + target service total (parse -> rsp written) */
	if (ureq->start_tick != 0) {
		uint64_t t_rsp1 = spdk_get_ticks();

		NVMF_URMA_TGT_STAGE(rsp, t_rsp1 - t_rsp0);
		NVMF_URMA_TGT_STAGE(total, t_rsp1 - ureq->start_tick);
		ureq->start_tick = 0;
	}
	/* Modified By Yida(v4): close this I/O's rx trace record with the response
	 * completion tick (per-I/O target service time, even for un-timed reqs). */
	if (ureq->trace_idx != UINT32_MAX) {
		uint64_t idx = ureq->trace_idx % NVMF_URMA_RX_TRACE_SIZE;

		__atomic_store_n(&g_rx_trace[idx].rsp_tick, spdk_get_ticks(), __ATOMIC_RELAXED);
		ureq->trace_idx = UINT32_MAX;
	}
	nvmf_urma_release_req(ureq);
	return rc;
}

static int
nvmf_urma_retry_responses_limit(struct nvmf_urma_qpair *uqpair, uint32_t budget)
{
	struct nvmf_urma_req *ureq, *tmp;
	uint32_t before = uqpair->pending_responses;

	if (before == 0) {
		return 0;
	}
	TAILQ_FOREACH_SAFE(ureq, &uqpair->working_reqs, link, tmp) {
		int rc;

		if (ureq->state != NVMF_URMA_REQ_WAIT_TX) {
			continue;
		}
		if (budget == 0) {
			break;
		}
		budget--;
		if (spdk_urma_lifetime_is_closing(&uqpair->lifetime)) {
			nvmf_urma_release_req(ureq);
			continue;
		}
		rc = nvmf_urma_send_response(ureq);
		if (rc != 0) {
			return rc;
		}
		if (ureq->state == NVMF_URMA_REQ_WAIT_TX) {
			break;
		}
	}
	return (int)(before - uqpair->pending_responses);
}

static int
nvmf_urma_retry_responses(struct nvmf_urma_qpair *uqpair)
{
	/* Teardown must drain every pending response, independent of live budgets. */
	return nvmf_urma_retry_responses_limit(uqpair, UINT32_MAX);
}

static int
nvmf_urma_poll_retry_responses(struct nvmf_urma_poll_group *group)
{
	uint32_t count = spdk_min(group->retry_qpair_count, NVMF_URMA_RETRY_QPAIR_BUDGET);
	int total = 0;

	while (count-- && !TAILQ_EMPTY(&group->retry_qpairs)) {
		struct nvmf_urma_qpair *uqpair = TAILQ_FIRST(&group->retry_qpairs);
		int rc;

		/* Rotate before callbacks: a retry can remove this entry or disconnect. */
		TAILQ_REMOVE(&group->retry_qpairs, uqpair, retry_link);
		TAILQ_INSERT_TAIL(&group->retry_qpairs, uqpair, retry_link);
		rc = nvmf_urma_retry_responses_limit(uqpair, NVMF_URMA_RETRY_REQ_BUDGET);
		if (rc < 0) {
			nvmf_urma_disconnect_qpair(uqpair);
			total++;
			continue;
		}
		total += rc;
	}
	return total;
}

/* Modified By Yida(v7): 远端段 import 缓存默认开启；SPDK_URMA_IMPORT_CACHE=0
 * 恢复 per-I/O import/unimport 旧路径（回归对比用）。 */
static int
nvmf_urma_import_cache_enabled(void)
{
	static int enabled = -1;

	if (enabled == -1) {
		const char *v = getenv("SPDK_URMA_IMPORT_CACHE");

		enabled = !(v != NULL && v[0] == '0');
	}
	return enabled;
}

static int
nvmf_urma_post_data(struct nvmf_urma_req *ureq, bool push)
{
	struct nvmf_urma_qpair *uqpair = nvmf_urma_qpair(ureq->req.qpair);
	struct spdk_urma_device *device = uqpair->device;
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	if (uqpair->rel_dev != NULL) {
		return nvmf_urma_rel_post_data(ureq, push);
	}
#endif
	urma_sge_t local_sge = {}, remote_sge = {};
	urma_jfs_wr_t wr = {}, *bad_wr = NULL;
	bondp_jfs_wr_t affinity_wr = {};
	uint32_t jetty_index;
	urma_status_t post_status;
	void *local_addr = push && ureq->exchange.dma_source ?
			   ureq->exchange.dma_source : ureq->req.iov[0].iov_base;
	int rc;

	if (ureq->req.iovcnt != 1) {
		return -ENOTSUP;
	}
	/* Modified By Yida(v7): W5 — 远端段 import 缓存：seg 相同的 I/O 复用已
	 * import 的 tseg，只有首次见到的 seg 才真正调 urma_import_seg。
	 * initiator 整池注册时所有 I/O 共享同一 seg → 每个共享 context 仅 1 次 import。 */
	ureq->remote_seg_cached = false;
	if (nvmf_urma_import_cache_enabled() &&
	    (ureq->remote_data.flags & SPDK_URMA_DATA_TRANSIENT) == 0) {
		struct nvmf_urma_transport *transport = uqpair->transport;
		struct nvmf_urma_import_entry *e;

		pthread_rwlock_rdlock(&transport->import_cache_lock);
		e = nvmf_urma_import_cache_find(transport, &ureq->remote_data.seg,
						ureq->remote_seg_ctx, ureq->remote_seg_ctx_length);
		if (e != NULL) {
			ureq->remote_seg = e->tseg;
			ureq->remote_seg_cached = true;
			pthread_rwlock_unlock(&transport->import_cache_lock);
			NVMF_URMA_TGT_INC(import_hits);
		} else {
			pthread_rwlock_unlock(&transport->import_cache_lock);
			pthread_rwlock_wrlock(&transport->import_cache_lock);
			/* Another worker may have populated the bucket while this worker
			 * upgraded from the shared lookup to the exclusive miss path. */
			e = nvmf_urma_import_cache_find(transport, &ureq->remote_data.seg,
							ureq->remote_seg_ctx,
							ureq->remote_seg_ctx_length);
			if (e != NULL) {
				ureq->remote_seg = e->tseg;
				ureq->remote_seg_cached = true;
				NVMF_URMA_TGT_INC(import_hits);
			} else {
				uint64_t t_import0 = spdk_get_ticks();

				/* Serialize the first import for a segment on this shared context. */
				rc = spdk_urma_import_segment(
				    device, &ureq->remote_data, ureq->remote_seg_ctx,
				    ureq->remote_seg_ctx_length, &ureq->remote_seg,
				    &ureq->remote_seg_handle);
				if (ureq->remote_seg != NULL) {
					NVMF_URMA_TGT_STAGE(import, spdk_get_ticks() - t_import0);
					e = calloc(1, sizeof(*e));
					if (e != NULL) {
						e->seg = ureq->remote_data.seg;
						e->tseg = ureq->remote_seg;
						e->context = ureq->remote_seg_handle;
						e->context_length = ureq->remote_seg_ctx_length;
						ureq->remote_seg_handle = NULL;
						LIST_INSERT_HEAD(&transport->import_cache[
								 nvmf_urma_seg_hash(&e->seg)], e, link);
						ureq->remote_seg_cached = true;
					}
				}
			}
			pthread_rwlock_unlock(&transport->import_cache_lock);
		}
		if (ureq->remote_seg == NULL) {
			return -EIO;
		}
	} else {
		/* Modified By Yida(v3): W5 — urma_import_seg (cache miss only) */
		uint64_t t_import0 = spdk_get_ticks();

		rc = spdk_urma_import_segment(device, &ureq->remote_data, ureq->remote_seg_ctx,
					      ureq->remote_seg_ctx_length, &ureq->remote_seg,
					      &ureq->remote_seg_handle);
		if (ureq->remote_seg == NULL) {
			return -EIO;
		}
		NVMF_URMA_TGT_STAGE(import, spdk_get_ticks() - t_import0);
	}
	/* The iobuf backing allocations are registered once at transport creation. */
	ureq->cache_entry = NULL;
	ureq->local_region_external = false;
	ureq->local_region = spdk_nvme_urma_region_registry_find(device->context,
							    (uint64_t)local_addr,
							    ureq->req.length);
	if (ureq->local_region != NULL) {
		ureq->local_region_external = true;
	}
	for (int i = 0; ureq->local_region == NULL && i < NVMF_URMA_REG_CACHE_SIZE; i++) {
		struct nvmf_urma_reg_entry *e = &uqpair->reg_cache[i];
		if (e->used && e->va == local_addr && e->len == ureq->req.length) {
			ureq->local_region = e->region;
			ureq->cache_entry = e;
			break;
		}
	}
	if (ureq->local_region == NULL) {
		/* Modified By Yida(v3): W6 — register_memory (cache miss only) */
		uint64_t t_reg0 = spdk_get_ticks();

		rc = spdk_nvme_urma_register_memory(device->context, local_addr,
				ureq->req.length, SPDK_NVME_URMA_MEM_HOST, &ureq->local_region);
		if (rc != 0) {
			return rc;
		}
		NVMF_URMA_TGT_ADD(reg_ticks, spdk_get_ticks() - t_reg0);
		NVMF_URMA_TGT_INC(reg_misses);
		/* Insert into cache */
		for (int i = 0; i < NVMF_URMA_REG_CACHE_SIZE; i++) {
			struct nvmf_urma_reg_entry *e = &uqpair->reg_cache[i];
			if (!e->used) {
				e->va = local_addr;
				e->len = ureq->req.length;
				e->region = ureq->local_region;
				e->used = true;
				ureq->cache_entry = e;
				break;
			}
		}
	} else {
		NVMF_URMA_TGT_INC(reg_hits);
	}
	local_sge.addr = (uint64_t)local_addr;
	local_sge.len = ureq->req.length;
	local_sge.tseg = spdk_urma_memory_region_get_tseg(ureq->local_region);
	remote_sge.addr = ureq->remote_data.address;
	remote_sge.len = ureq->req.length;
	remote_sge.tseg = ureq->remote_seg;
	wr.user_ctx = (uint64_t)&ureq->cqe;
	wr.opcode = push ? URMA_OPC_WRITE : URMA_OPC_READ;
	wr.rw.src.sge = push ? &local_sge : &remote_sge;
	wr.rw.src.num_sge = 1;
	wr.rw.dst.sge = push ? &remote_sge : &local_sge;
	wr.rw.dst.num_sge = 1;
	wr.flag.bs.complete_enable = 1;
	jetty_index = nvmf_urma_next_jetty(uqpair);
	wr.tjetty = uqpair->target_jettys[jetty_index];
	ureq->state = push ? NVMF_URMA_REQ_PUSHING : NVMF_URMA_REQ_PULLING;
	/* Modified By Yida(v3): W7 post WR; tick doubles as JFC wait start */
	ureq->post_tick = spdk_get_ticks();
	if (!spdk_urma_lifetime_try_get(&uqpair->lifetime)) {
		return -ESHUTDOWN;
	}
	uint8_t local_chip = device->opts.numa_affinity
				 ? spdk_urma_memory_chip_id(local_addr)
				 : SPDK_URMA_INVALID_CHIP_ID;

	if (device->opts.numa_affinity && strncmp(device->dev_name, "bonding", 7) == 0 &&
	    ureq->remote_data.chip_id != SPDK_URMA_INVALID_CHIP_ID &&
	    (device->opts.electrical_network || local_chip != SPDK_URMA_INVALID_CHIP_ID)) {
		affinity_wr.base = wr;
		affinity_wr.base.flag.bs.has_drv_ext = 1;
		spdk_urma_bonding_chip_ids(device->opts.electrical_network, local_chip,
					   ureq->remote_data.chip_id, &affinity_wr.src_chip_id,
					   &affinity_wr.dst_chip_id);
		post_status = urma_post_jetty_send_wr(uqpair->jettys[jetty_index], &affinity_wr.base,
					       &bad_wr);
		if (post_status != URMA_SUCCESS) {
			SPDK_ERRLOG("URMA_DIAG role=target stage=data_post_affinity owner=%p "
				    "qid=%u provider_status=%d src_chip=%u dst_chip=%u bad_wr=%p\n",
				    uqpair, uqpair->qpair.qid, post_status, affinity_wr.src_chip_id,
				    affinity_wr.dst_chip_id, bad_wr);
			spdk_urma_lifetime_put(&uqpair->lifetime);
			return -EIO;
		}
	} else if ((post_status = urma_post_jetty_send_wr(uqpair->jettys[jetty_index], &wr,
						      &bad_wr)) != URMA_SUCCESS) {
		SPDK_ERRLOG("URMA_DIAG role=target stage=data_post owner=%p qid=%u "
			    "provider_status=%d bad_wr=%p\n", uqpair, uqpair->qpair.qid,
			    post_status, bad_wr);
		spdk_urma_lifetime_put(&uqpair->lifetime);
		return -EIO;
	}
	{
		uint64_t t_post1 = spdk_get_ticks();

		NVMF_URMA_TGT_STAGE(post, t_post1 - ureq->post_tick);
		ureq->post_tick = t_post1;
		if (ureq->stage_trace.flags & SPDK_URMA_STAGE_TRACE_REQUESTED) {
			ureq->stage_trace.data_post_tick = t_post1;
		}
		/* Review priority 2: success-path data WR correlation.  The
		 * failure branches above already log; without this line a
		 * dropped completion is indistinguishable from a WR that was
		 * never posted. */
		if (SPDK_URMA_DIAG_ADMIN(uqpair->qpair.qid, ureq->cmd.nvme_cmd.opc,
					 ureq->stage_trace.flags)) {
			SPDK_NOTICELOG("URMA_DIAG role=target stage=data_posted owner=%p qid=%u "
				       "cid=%u opcode=%u fctype=%u push=%d wr_opcode=%s "
				       "jetty_index=%u len=%u trace_seq=%" PRIu64 "\n",
				       uqpair, uqpair->qpair.qid, ureq->cmd.nvme_cmd.cid,
				       ureq->cmd.nvme_cmd.opc,
				       SPDK_URMA_DIAG_FCTYPE(ureq->cmd.nvme_cmd.opc,
							     &ureq->cmd.nvme_cmd),
				       push, push ? "WRITE(C2H)" : "READ(H2C)", jetty_index,
				       (unsigned)local_sge.len,
				       (uint64_t)ureq->stage_trace.trace_seq);
		}
		return 0;
	}
}

static void
nvmf_urma_buffers_ready(struct nvmf_urma_req *ureq)
{
	uint64_t now = spdk_get_ticks();

	/* Modified By Yida(v3): W4b — capsule parsed -> buffers ready */
	if (ureq->start_tick != 0) {
		NVMF_URMA_TGT_STAGE(buffer, now - ureq->start_tick);
	}
	if (ureq->stage_trace.flags & SPDK_URMA_STAGE_TRACE_REQUESTED) {
		ureq->stage_trace.buffer_tick = now;
	}
	if (spdk_unlikely(spdk_urma_lifetime_is_closing(
				  &nvmf_urma_qpair(ureq->req.qpair)->lifetime))) {
		/* SE_Review #1: 排空期不再发起数据搬运或 exec，直接释放。 */
		nvmf_urma_release_req(ureq);
		return;
	}
	if (ureq->req.data_from_pool && ureq->req.iovcnt == 1) {
		ureq->exchange.original = ureq->req.iov[0];
		ureq->req.iobuf_exchange = &ureq->exchange;
	}
	if (ureq->req.xfer == SPDK_NVME_DATA_HOST_TO_CONTROLLER) {
		int post_rc = nvmf_urma_post_data(ureq, false);

		if (post_rc == -EAGAIN) {
#ifdef SPDK_CONFIG_URMA_RELIABILITY
			nvmf_urma_rel_wait_enqueue(ureq, false);
#endif
			return;
		}
		if (post_rc != 0) {
			struct spdk_nvmf_qpair *qpair = ureq->req.qpair;

			ureq->rsp.nvme_cpl.status.sct = SPDK_NVME_SCT_GENERIC;
			ureq->rsp.nvme_cpl.status.sc = SPDK_NVME_SC_INTERNAL_DEVICE_ERROR;
			if (nvmf_urma_send_response(ureq) != 0) {
				nvmf_urma_disconnect_qpair(nvmf_urma_qpair(qpair));
			}
		}
	} else {
		ureq->state = NVMF_URMA_REQ_EXECUTING;
		ureq->exec_tick = spdk_get_ticks(); /* Modified By Yida(v3): W9 start (C2H, no pull) */
		if (ureq->stage_trace.flags & SPDK_URMA_STAGE_TRACE_REQUESTED) {
			ureq->stage_trace.exec_tick = ureq->exec_tick;
		}
		spdk_nvmf_request_exec(&ureq->req);
	}
}

static void
nvmf_urma_req_get_buffers_done(struct spdk_nvmf_request *req)
{
	nvmf_urma_buffers_ready(nvmf_urma_req(req));
}

static int
nvmf_urma_handle_capsule(struct nvmf_urma_qpair *uqpair,
			 const struct spdk_urma_msg_hdr *hdr,
			 const struct spdk_urma_capsule_cmd *capsule,
			 uint64_t t_peek, uint64_t t_parse0)
{
	struct nvmf_urma_req *ureq;

	if (spdk_urma_validate_cmd(hdr, capsule) != 0) {
		return -EPROTO;
	}
	if (capsule->data.length > uqpair->max_io_size || hdr->qid != uqpair->qpair.qid) {
		return capsule->data.length > uqpair->max_io_size ? -EMSGSIZE : -EPROTO;
	}
	/* Review doc28 §2.1: the old DIAG only fired for opcode == FABRIC, so
	 * Identify and other Admin commands were invisible.  Log every Admin
	 * request (plus explicitly traced I/O) with the fields needed to join
	 * target cmd → data WR → response → initiator match. */
	if (SPDK_URMA_DIAG_ADMIN(hdr->qid, capsule->cmd.opc, capsule->trace_flags)) {
		SPDK_NOTICELOG("URMA_DIAG role=target stage=cmd_received owner=%p peer=%s service=%s "
			       "qid=%u cid=%u opcode=%u fctype=%u data_len=%u capsule_mode=%s "
			       "trace_seq=%" PRIu64 "\n", uqpair, uqpair->peer_addr,
			       uqpair->service, hdr->qid, capsule->cmd.cid, capsule->cmd.opc,
			       SPDK_URMA_DIAG_FCTYPE(capsule->cmd.opc, &capsule->cmd),
			       capsule->data.length,
			       uqpair->capsule_transport == SPDK_URMA_CAPSULE_TRANSPORT_URMA ?
			       "urma" : "tcp", capsule->trace_seq);
	}
	ureq = TAILQ_FIRST(&uqpair->free_reqs);
	if (ureq == NULL) {
		return -ENOBUFS;
	}
	TAILQ_REMOVE(&uqpair->free_reqs, ureq, link);
	TAILQ_INSERT_TAIL(&uqpair->working_reqs, ureq, link);
	memset(&ureq->rsp, 0, sizeof(ureq->rsp));
	ureq->start_tick = 0;
	ureq->exec_tick = 0;
	ureq->trace_idx = UINT32_MAX;
	memset(&ureq->stage_trace, 0, sizeof(ureq->stage_trace));
	ureq->first_slot_wait_tick = 0;
	ureq->req.p99_read_enter_tick = 0;
	ureq->req.p99_read_submit_tick = 0;
	ureq->req.p99_read_submit_return_tick = 0;
	ureq->req.p99_read_callback_tick = 0;
	ureq->req.p99_read_wait_start_tick = 0;
	ureq->req.p99_read_wait_ticks = 0;
	ureq->req.p99_read_enomem_count = 0;
	ureq->req.p99_trace_enabled = 0;
	if ((capsule->trace_flags & SPDK_URMA_STAGE_TRACE_REQUESTED) != 0 &&
	    capsule->trace_seq != 0) {
		ureq->req.p99_trace_enabled = 1;
		ureq->stage_trace.trace_seq = capsule->trace_seq;
		ureq->stage_trace.target_ticks_hz = spdk_get_ticks_hz();
		ureq->stage_trace.rx_tick = t_parse0;
		ureq->stage_trace.target_lcore = spdk_env_get_current_core();
		ureq->stage_trace.flags = SPDK_URMA_STAGE_TRACE_REQUESTED;
		if (capsule->cmd.opc == SPDK_NVME_OPC_READ &&
		    (capsule->trace_flags & SPDK_URMA_STAGE_TRACE_PARENT)) {
			ureq->stage_trace.flags |= SPDK_URMA_STAGE_TRACE_PARENT;
			ureq->exchange.trace_read = true;
		}
	}
	NVMF_URMA_TGT_STAGE(peek_wait, t_parse0 - t_peek);
	if (nvmf_urma_trace_enabled()) {
		uint64_t idx = __atomic_fetch_add(&g_rx_trace_idx, 1, __ATOMIC_RELAXED) %
			       NVMF_URMA_RX_TRACE_SIZE;
		struct nvmf_urma_rx_trace *rec = &g_rx_trace[idx];

		rec->peek_tick = t_peek;
		rec->parse_tick = t_parse0;
		rec->rsp_tick = 0;
		rec->length = capsule->data.length;
		rec->qid = hdr->qid;
		rec->cid = capsule->cmd.cid;
		rec->opcode = capsule->cmd.opc;
		ureq->trace_idx = idx;
	}
	if (spdk_trace_tpoint_enabled(TRACE_URMA_P99_BEGIN) &&
	    capsule->cmd.opc == SPDK_NVME_OPC_READ && ureq->stage_trace.trace_seq != 0) {
		static __thread uint64_t last_clock_tick;
		uint64_t lba = (uint64_t)capsule->cmd.cdw10 | ((uint64_t)capsule->cmd.cdw11 << 32);

		spdk_trace_record_tsc(t_parse0, TRACE_URMA_P99_BEGIN, 0, 0, 0,
				      (uintptr_t)&ureq->req, capsule->trace_seq, hdr->qid,
				      (uint32_t)capsule->cmd.cid, lba,
				      (capsule->cmd.cdw12 & 0xffffu) + 1);
		if (t_parse0 - last_clock_tick >= spdk_get_ticks_hz() / 10) {
			struct timespec mono;
			uint64_t before = spdk_get_ticks(), after;

			clock_gettime(CLOCK_MONOTONIC, &mono);
			after = spdk_get_ticks();
			spdk_trace_record_tsc(before + (after - before) / 2, TRACE_URMA_P99_CLOCK,
					      0, 0, 0, (uint64_t)mono.tv_sec * 1000000000 + mono.tv_nsec,
					      after - before);
			last_clock_tick = after;
		}
	}
	ureq->cmd.nvme_cmd = capsule->cmd;
	ureq->remote_data = capsule->data;
	ureq->remote_seg_ctx_length = capsule->seg_ctx_length;
	ureq->remote_seg_handle = NULL;
	memcpy(ureq->remote_seg_ctx, capsule->seg_ctx, capsule->seg_ctx_length);
	ureq->req.raw = 0;
	ureq->req.zcopy_phase = NVMF_ZCOPY_PHASE_NONE;
	ureq->req.xfer = spdk_nvmf_req_get_xfer(&ureq->req);
	ureq->req.length = capsule->data.length;
	uqpair->qpair.queue_depth++;
	if (ureq->req.xfer == SPDK_NVME_DATA_NONE || ureq->req.length == 0) {
		ureq->state = NVMF_URMA_REQ_EXECUTING;
		spdk_nvmf_request_exec(&ureq->req);
		return 1;
	}
	ureq->state = NVMF_URMA_REQ_NEED_BUFFER;
	ureq->start_tick = spdk_get_ticks();
	if (spdk_nvmf_request_get_buffers(&ureq->req, &uqpair->group->group,
					  &uqpair->transport->transport, ureq->req.length) == 0) {
		nvmf_urma_buffers_ready(ureq);
	}
	return 1;
}

static int
nvmf_urma_receive_capsule(struct nvmf_urma_qpair *uqpair)
{
	struct spdk_urma_msg_hdr hdr;
	struct spdk_urma_capsule_cmd capsule;
	ssize_t rc;

	rc = recv(uqpair->fd, &hdr, sizeof(hdr), MSG_PEEK | MSG_DONTWAIT);
	if (rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
		return 0;
	}
	if (rc <= 0) {
		uqpair->pending_peek_tick = 0;
		return -ECONNRESET;
	}
	if ((size_t)rc < sizeof(hdr)) {
		return 0;
	}
	if (hdr.length < SPDK_URMA_CMD_BASE_SIZE || hdr.length > sizeof(capsule)) {
		return -EPROTO;
	}
	/* Modified By Yida(v4): W4p — stamp when the poller FIRST observed this
	 * capsule in the kernel rcvbuf. If the hdr was already seen on an earlier
	 * poll round (capsule body still in flight), reuse that tick: the capsule
	 * has been queueing ever since. */
	uint64_t t_peek;
	if (uqpair->pending_peek_tick != 0) {
		t_peek = uqpair->pending_peek_tick;
	} else {
		t_peek = spdk_get_ticks();
		uqpair->pending_peek_tick = t_peek;
	}
	{
		int available = 0;

		if (ioctl(uqpair->fd, FIONREAD, &available) != 0) {
			return -errno;
		}
		if ((size_t)available < sizeof(hdr) + hdr.length) {
			/* Capsule split across TCP segments: hdr arrived, body not yet.
			 * Keep pending_peek_tick and retry on a later poll round. */
			NVMF_URMA_TGT_INC(partial_n);
			return 0;
		}
	}
	uqpair->pending_peek_tick = 0; /* full capsule arrived; marker consumed */
	uint64_t t_parse0 = spdk_get_ticks(); /* Modified By Yida(v3): W4a parse start */
	if (nvmf_urma_read_full(uqpair->fd, &hdr, sizeof(hdr)) != 0 ||
	    hdr.magic != SPDK_URMA_WIRE_MAGIC ||
	    hdr.version != spdk_urma_wire_version_for(&uqpair->transport->urma_opts) ||
	    hdr.type != SPDK_URMA_MSG_CAPSULE_CMD ||
	    nvmf_urma_read_full(uqpair->fd, &capsule, hdr.length) != 0) {
		return -EPROTO;
	}
	NVMF_URMA_TGT_STAGE(capsule, spdk_get_ticks() - t_parse0);
	return nvmf_urma_handle_capsule(uqpair, &hdr, &capsule, t_peek, t_parse0);
}

/* The TCP socket remains the lifetime channel even when NVMe capsules use
 * URMA SEND/RECV.  No payload is expected on it after the handshake in that
 * mode, but observing EOF is required to release the target qpair when the
 * initiator exits. */
static int
nvmf_urma_check_lifetime_socket(struct nvmf_urma_qpair *uqpair)
{
	uint8_t byte;
	ssize_t rc;

	rc = recv(uqpair->fd, &byte, sizeof(byte), MSG_PEEK | MSG_DONTWAIT);
	if (rc > 0) {
		/* SEND/RECV mode must not carry capsules on the bootstrap socket. */
		return -EPROTO;
	}
	if (rc == 0) {
		return -ECONNRESET;
	}
	if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
		return 0;
	}
	return -errno;
}

/* Connection health is control work. A bounded rotating scan prevents idle
 * connections from adding one recv syscall each to every DATA/CQ poll. */
static int
nvmf_urma_control_poll(void *arg)
{
	struct nvmf_urma_poll_group *group = arg;
	uint32_t count = spdk_min(group->qpair_count, NVMF_URMA_CONTROL_QPAIR_BUDGET);
	int total = 0;

	while (count-- && !TAILQ_EMPTY(&group->qpairs)) {
		struct nvmf_urma_qpair *uqpair = TAILQ_FIRST(&group->qpairs);
		int rc;

		TAILQ_REMOVE(&group->qpairs, uqpair, link);
		TAILQ_INSERT_TAIL(&group->qpairs, uqpair, link);
		if (uqpair->capsule_transport != SPDK_URMA_CAPSULE_TRANSPORT_URMA) {
			continue;
		}
		if (uqpair->hs_state == NVMF_URMA_HS_SEND_RSP) {
			rc = nvmf_urma_handshake_progress(uqpair);
			if (rc == -EAGAIN && spdk_get_ticks() < uqpair->hs_deadline_tsc) {
				continue;
			}
			free(uqpair->hs_local_data);
			uqpair->hs_local_data = NULL;
			if (rc != 0) {
				nvmf_urma_disconnect_qpair(uqpair);
				total++;
				continue;
			}
			total++;
		}
		rc = nvmf_urma_check_lifetime_socket(uqpair);
		if (rc < 0) {
			SPDK_ERRLOG("URMA_DIAG role=target stage=socket_close qid=%u rc=%d\n",
				    uqpair->qpair.qid, rc);
			/* Disconnect may synchronously unlink and free uqpair. */
			nvmf_urma_disconnect_qpair(uqpair);
			total++;
		}
	}
	return total ? SPDK_POLLER_BUSY : SPDK_POLLER_IDLE;
}

static int
nvmf_urma_process_cmd_receive(struct nvmf_urma_cmd_rx_slot *slot,
			      const urma_cr_t *cr)
{
	struct nvmf_urma_qpair *uqpair = slot->qpair;
	struct spdk_urma_capsule_cmd_frame frame;
	uint64_t t_parse0 = spdk_get_ticks();
	uint64_t polled_tick = slot->polled_tick;
	uint32_t polled_jfc = slot->polled_jfc;
	int rc;

	if (spdk_unlikely(spdk_urma_lifetime_is_closing(&uqpair->lifetime))) {
		/* SE_Review #1: 排空期不再接收新命令，也不重发 RX slot——
		 * 断连后连接作废，slot 随 qpair 一起销毁。 */
		return 0;
	}
	if (cr->flag.bs.s_r == 0 || cr->opcode != URMA_CR_OPC_SEND ||
	    cr->completion_len < SPDK_URMA_CMD_BASE_FRAME_SIZE ||
	    cr->completion_len > sizeof(frame)) {
		return -EPROTO;
	}
	memcpy(&frame, &slot->frame, cr->completion_len);
	rc = nvmf_urma_post_cmd_receive(slot);
	if (rc != 0) {
		return rc;
	}
	if (frame.hdr.magic != SPDK_URMA_WIRE_MAGIC ||
	    frame.hdr.version != SPDK_URMA_WIRE_VERSION ||
	    frame.hdr.type != SPDK_URMA_MSG_CAPSULE_CMD ||
	    frame.hdr.length != cr->completion_len - sizeof(frame.hdr) ||
	    spdk_urma_validate_cmd(&frame.hdr, &frame.capsule) != 0 ||
	    frame.hdr.qid != uqpair->qpair.qid) {
		return -EPROTO;
	}
	if (frame.capsule.trace_flags & SPDK_URMA_STAGE_TRACE_PARENT) {
		do {
			const struct spdk_diag_field fields[] = {
			    {"trace_seq", (uint64_t)(frame.capsule.trace_seq), false},
			    {"qid", (uint64_t)(uqpair->qpair.qid), false},
			    {"cid", (uint64_t)(frame.capsule.cmd.cid), false},
			    {"target_rx_tick", (uint64_t)(t_parse0), false},
			    {"cr_polled_tick", (uint64_t)(polled_tick), false},
			    {"recv_jfc", (uint64_t)(polled_jfc), false},
			    {"repost_done_tick", (uint64_t)(spdk_get_ticks()), false},
			    {"target_hz", (uint64_t)(spdk_get_ticks_hz()), false},
			};
			spdk_diag_record("URMA_CHILD_RX", fields,
					 sizeof(fields) / sizeof(fields[0]), NULL, NULL, NULL,
					 NULL);
		} while (0);
	}
	NVMF_URMA_TGT_STAGE(capsule, spdk_get_ticks() - t_parse0);
	return nvmf_urma_handle_capsule(uqpair, &frame.hdr, &frame.capsule,
				       t_parse0, t_parse0);
}

static void
nvmf_urma_record_push(struct nvmf_urma_req *ureq,
		const struct spdk_urma_completion_timing *timing, uint64_t owner_tick,
		uint64_t done_tick)
{
	struct nvmf_urma_qpair *q = nvmf_urma_qpair(ureq->req.qpair);

	if (!urma_push_profile_enabled()) {
		return;
	}
	struct urma_push_record record = {
		.post_tick = ureq->post_tick, .owner_tick = owner_tick, .done_tick = done_tick,
		.qpair = (uintptr_t)q, .device = (uintptr_t)q->device,
		.qid = q->qpair.qid, .cid = ureq->cmd.nvme_cmd.cid,
		.opcode = ureq->cmd.nvme_cmd.opc, .length = ureq->req.length,
		.trace_seq = ureq->stage_trace.trace_seq,
		.owner_thread = spdk_get_thread() ? spdk_thread_get_id(spdk_get_thread()) : 0,
		.owner_core = spdk_env_get_current_core(),
		.owner_pg = q->group ? q->group->worker_index : UINT32_MAX,
		.poll_core = UINT32_MAX, .poll_pg = UINT32_MAX, .jfc_index = UINT32_MAX,
	};

	if (timing != NULL) {
		record.forwarded = timing->forwarded;
	}
	if (timing != NULL && timing->poll.end_tick != 0) {
		record.poll_tick = timing->poll.end_tick;
		record.poll_start_tick = timing->poll.start_tick;
		record.previous_poll_end_tick = timing->poll.previous_end_tick;
		record.poll_thread = timing->poll_thread;
		record.poll_core = timing->poll_core;
		record.poll_pg = timing->poll_pg;
		record.jfc_index = timing->jfc_index;
		record.batch_count = timing->batch_count;
	}
	if (record.opcode == SPDK_NVME_OPC_READ) {
		record.lba = (uint64_t)ureq->cmd.nvme_cmd.cdw10 |
			     (uint64_t)ureq->cmd.nvme_cmd.cdw11 << 32;
	}
	snprintf(record.peer, sizeof(record.peer), "%.*s",
		 (int)sizeof(record.peer) - 1, q->peer_addr);
	urma_push_profile_record(&record);
}

static int
nvmf_urma_handle_completion_inner(const urma_cr_t *completion,
		const struct spdk_urma_completion_timing *timing, uint64_t owner_tick)
{
	struct nvmf_urma_cqe_ctx *ctx;
	struct nvmf_urma_qpair *uqpair;
	struct nvmf_urma_req *ureq;

	if (spdk_urma_cr_is_fake(completion)) {
		return 0;
	}
	ctx = (void *)completion->user_ctx;
	if (ctx == NULL) {
		return 0;
	}
	if (ctx->type == NVMF_URMA_CQE_CAPSULE_TX) {
		uqpair = ctx->owner;
	} else if (ctx->type == NVMF_URMA_CQE_BUFFERED_TX) {
		uqpair = ((struct nvmf_urma_rsp_tx_slot *)ctx->owner)->qpair;
	} else if (ctx->type == NVMF_URMA_CQE_CAPSULE_RX) {
		uqpair = ((struct nvmf_urma_cmd_rx_slot *)ctx->owner)->qpair;
	} else if (ctx->type == NVMF_URMA_CQE_DATA) {
		ureq = ctx->owner;
		uqpair = nvmf_urma_qpair(ureq->req.qpair);
	} else {
		return -EPROTO;
	}
	if (ctx->type == NVMF_URMA_CQE_BUFFERED_TX) {
		struct nvmf_urma_rsp_tx_slot *slot = ctx->owner;

		/* Read the slot's immutable identity before allowing its reuse. */
		if (slot->frame.capsule.stage.flags & SPDK_URMA_STAGE_TRACE_PARENT) {
			do {
				const struct spdk_diag_field fields[] = {
				    {"trace_seq", (uint64_t)(slot->frame.capsule.stage.trace_seq),
				     false},
				    {"qid", (uint64_t)(uqpair->qpair.qid), false},
				    {"cid", (uint64_t)(slot->frame.capsule.cpl.cid), false},
				    {"target_rx_tick",
				     (uint64_t)(slot->frame.capsule.stage.rx_tick), false},
				    {"rsp_post_tick", (uint64_t)(slot->post_tick), false},
				    {"rsp_cpl_tick", (uint64_t)(spdk_get_ticks()), false},
				    {"target_hz", (uint64_t)(spdk_get_ticks_hz()), false},
				    {"status", (uint64_t)(completion->status), false},
				};
				spdk_diag_record("URMA_CHILD_TX", fields,
						 sizeof(fields) / sizeof(fields[0]), NULL, NULL,
						 NULL, NULL);
			} while (0);
		}
		__atomic_store_n(&slot->busy, false, __ATOMIC_RELEASE);
	}
	if (completion->status != URMA_CR_SUCCESS) {
		SPDK_ERRLOG("URMA_DIAG role=target stage=cr_error owner=%p peer=%s service=%s "
			    "qid=%u ctx_type=%d status=%d flags=0x%x s_r=%u "
			    "opcode_raw=%u len=%u local_id=%u tpn=%u user_ctx=%p\n",
			    uqpair, uqpair->peer_addr, uqpair->service, uqpair->qpair.qid,
			    ctx->type, completion->status, (unsigned)completion->flag.value,
			    (unsigned)completion->flag.bs.s_r, (unsigned)completion->opcode,
			    completion->completion_len, completion->local_id, completion->tpn,
			    (void *)completion->user_ctx);
		SPDK_ERRLOG("poll_group: completion error status=%d type=%d user_ctx=%p\n",
			    completion->status, ctx->type, (void *)completion->user_ctx);
		if (ctx->type != NVMF_URMA_CQE_DATA) {
			nvmf_urma_disconnect_qpair(uqpair);
			return 0;
		}
		ureq = ctx->owner;
		if (spdk_unlikely(spdk_urma_lifetime_is_closing(&uqpair->lifetime))) {
			/* SE_Review #1: 排空期只释放，不再回错误响应。 */
			nvmf_urma_release_req(ureq);
			return 0;
		}
		ureq->rsp.nvme_cpl.status.sct = SPDK_NVME_SCT_GENERIC;
		ureq->rsp.nvme_cpl.status.sc = SPDK_NVME_SC_INTERNAL_DEVICE_ERROR;
		if (nvmf_urma_send_response(ureq) != 0) {
			nvmf_urma_disconnect_qpair(uqpair);
		}
		return 0;
	}
	if (ctx->type == NVMF_URMA_CQE_CAPSULE_TX ||
	    ctx->type == NVMF_URMA_CQE_BUFFERED_TX) {
		if (completion->flag.bs.s_r != 0) {
			SPDK_ERRLOG("URMA_DIAG role=target stage=tx_direction owner=%p peer=%s service=%s "
				    "qid=%u ctx_type=%d status=%d flags=0x%x s_r=%u "
				    "local_id=%u tpn=%u user_ctx=%p\n", uqpair, uqpair->peer_addr,
				    uqpair->service, uqpair->qpair.qid, ctx->type, completion->status,
				    (unsigned)completion->flag.value, (unsigned)completion->flag.bs.s_r,
				    completion->local_id, completion->tpn, (void *)completion->user_ctx);
			nvmf_urma_disconnect_qpair(uqpair);
		}
		return 1;
	}
	if (ctx->type == NVMF_URMA_CQE_CAPSULE_RX) {
		int rc = nvmf_urma_process_cmd_receive(ctx->owner, completion);

		if (rc < 0) {
			SPDK_ERRLOG("URMA_DIAG role=target stage=cmd_receive owner=%p peer=%s service=%s "
				    "qid=%u rc=%d flags=0x%x len=%u\n", uqpair,
				    uqpair->peer_addr, uqpair->service, uqpair->qpair.qid, rc,
				    (unsigned)completion->flag.value, completion->completion_len);
			nvmf_urma_disconnect_qpair(uqpair);
			return 0;
		}
		return rc;
	}
	ureq = ctx->owner;
	if (spdk_unlikely(spdk_urma_lifetime_is_closing(&uqpair->lifetime))) {
		/* SE_Review #1: 排空期收到数据 CR 只释放，不 exec、不回包。 */
		if (ureq->state == NVMF_URMA_REQ_PULLING || ureq->state == NVMF_URMA_REQ_PUSHING) {
			nvmf_urma_release_req(ureq);
		}
		return 1;
	}
	/* Review priority 2: data completion is the missing half of data_posted.
	 * A post without a completion (or vice versa) localizes the loss to the
	 * data WR / JFC path rather than to the capsule SEND/RECV path. */
	if (SPDK_URMA_DIAG_ADMIN(uqpair->qpair.qid, ureq->cmd.nvme_cmd.opc,
				 ureq->stage_trace.flags)) {
		SPDK_NOTICELOG("URMA_DIAG role=target stage=data_completed owner=%p qid=%u "
			       "cid=%u opcode=%u fctype=%u cr_status=%d s_r=%u state=%d "
			       "trace_seq=%" PRIu64 "\n", uqpair, uqpair->qpair.qid,
			       ureq->cmd.nvme_cmd.cid, ureq->cmd.nvme_cmd.opc,
			       SPDK_URMA_DIAG_FCTYPE(ureq->cmd.nvme_cmd.opc,
						     &ureq->cmd.nvme_cmd),
			       completion->status, (unsigned)completion->flag.bs.s_r,
			       ureq->state, (uint64_t)ureq->stage_trace.trace_seq);
	}
	if (ureq->state == NVMF_URMA_REQ_PULLING) {
		/* Modified By Yida(v3): W8 — WR posted -> JFC completion
		 * (includes poller scheduling latency) */
		NVMF_URMA_TGT_STAGE(jfc, spdk_get_ticks() - ureq->post_tick);
		ureq->exec_tick = spdk_get_ticks();
		if (ureq->stage_trace.flags & SPDK_URMA_STAGE_TRACE_REQUESTED) {
			ureq->stage_trace.exec_tick = ureq->exec_tick;
		}
		ureq->state = NVMF_URMA_REQ_EXECUTING;
		spdk_nvmf_request_exec(&ureq->req);
	} else if (ureq->state == NVMF_URMA_REQ_PUSHING) {
		/* Modified By Yida(v3): C2H push — WR posted -> JFC completion */
		uint64_t now = spdk_get_ticks();

		NVMF_URMA_TGT_STAGE(push, now - ureq->post_tick);
		nvmf_urma_record_push(ureq, timing, owner_tick, now);
		if (ureq->stage_trace.flags & SPDK_URMA_STAGE_TRACE_PARENT) {
			do {
				const struct spdk_diag_field fields[] = {
				    {"trace_seq", (uint64_t)(ureq->stage_trace.trace_seq), false},
				    {"qid", (uint64_t)(uqpair->qpair.qid), false},
				    {"cid", (uint64_t)(ureq->cmd.nvme_cmd.cid), false},
				    {"target_rx_tick", (uint64_t)(ureq->stage_trace.rx_tick),
				     false},
				    {"post_tick", (uint64_t)(ureq->stage_trace.data_post_tick),
				     false},
				    {"cr_polled_tick",
				     (uint64_t)(timing ? timing->poll.end_tick : 0), false},
				    {"owner_tick", (uint64_t)(owner_tick), false},
				    {"done_tick", (uint64_t)(now), false},
				    {"target_hz", (uint64_t)(spdk_get_ticks_hz()), false},
				    {"jfc", (uint64_t)(timing ? timing->jfc_index : UINT32_MAX),
				     false},
				    {"batch", (uint64_t)(timing ? timing->batch_count : 0), false},
				    {"forwarded",
				     (uint64_t)((unsigned)(timing && timing->forwarded)), false},
				    {"timing_valid",
				     (uint64_t)((unsigned)(timing && timing->poll.end_tick &&
							   ureq->stage_trace.data_post_tick <=
							       timing->poll.end_tick &&
							   timing->poll.end_tick <= owner_tick &&
							   owner_tick <= now)),
				     false},
				};
				spdk_diag_record("URMA_CHILD_DATA", fields,
						 sizeof(fields) / sizeof(fields[0]), NULL, NULL,
						 NULL, NULL);
			} while (0);
		}
		if (ureq->stage_trace.flags & SPDK_URMA_STAGE_TRACE_REQUESTED) {
			ureq->stage_trace.data_cpl_tick = now;
			ureq->stage_trace.flags |= SPDK_URMA_STAGE_TRACE_COMPLETE;
		}
		if (nvmf_urma_send_response(ureq) != 0) {
			nvmf_urma_disconnect_qpair(uqpair);
		}
	}
	return 1;
}

static int
nvmf_urma_handle_completion_timed(const urma_cr_t *completion,
		const struct spdk_urma_completion_timing *timing)
{
	uint64_t owner_tick = urma_push_profile_enabled() ? spdk_get_ticks() : 0;
	struct nvmf_urma_cqe_ctx *ctx;
	struct nvmf_urma_qpair *uqpair;
	int rc;

	if (spdk_urma_cr_is_fake(completion)) {
		return 0;
	}
	ctx = (void *)completion->user_ctx;
	if (ctx == NULL) {
		return 0;
	}
	if (ctx->type == NVMF_URMA_CQE_CAPSULE_TX) {
		uqpair = ctx->owner;
	} else if (ctx->type == NVMF_URMA_CQE_BUFFERED_TX) {
		uqpair = ((struct nvmf_urma_rsp_tx_slot *)ctx->owner)->qpair;
	} else if (ctx->type == NVMF_URMA_CQE_CAPSULE_RX) {
		uqpair = ((struct nvmf_urma_cmd_rx_slot *)ctx->owner)->qpair;
	} else if (ctx->type == NVMF_URMA_CQE_DATA) {
		uqpair = nvmf_urma_qpair(((struct nvmf_urma_req *)ctx->owner)->req.qpair);
	} else {
		return -EPROTO;
	}
	rc = nvmf_urma_handle_completion_inner(completion, timing, owner_tick);
	spdk_urma_lifetime_put(&uqpair->lifetime);
	return rc;
}

static int
nvmf_urma_handle_completion(const urma_cr_t *completion)
{
	return nvmf_urma_handle_completion_timed(completion, NULL);
}

struct nvmf_urma_completion_msg {
	urma_cr_t completion;
	struct spdk_urma_completion_timing timing;
};

static void
nvmf_urma_completion_msg_fn(void *ctx)
{
	struct nvmf_urma_completion_msg *msg = ctx;
	const urma_cr_t *completion = &msg->completion;

	(void)nvmf_urma_handle_completion_timed(completion, &msg->timing);
	free(msg);
}

/* Claim the posted RX reference before the CR leaves the shared JFC lock.
 * The reference then protects either the direct handler or its cross-thread
 * completion message until nvmf_urma_handle_completion() returns. */
static bool
nvmf_urma_prepare_recv_cr(urma_cr_t *completion, void *ctx_arg)
{
	struct nvmf_urma_cqe_ctx *ctx;
	struct nvmf_urma_cmd_rx_slot *slot;

	if (spdk_urma_cr_is_fake(completion)) {
		return true;
	}
	ctx = (void *)completion->user_ctx;
	if (ctx == NULL || ctx->type != NVMF_URMA_CQE_CAPSULE_RX) {
		return true;
	}
	slot = ctx->owner;
	if (!spdk_urma_rx_ref_claim(&slot->rx_ref)) {
		SPDK_ERRLOG("dropping duplicate/stale capsule receive CR user_ctx=%p\n",
			    (void *)completion->user_ctx);
		return false;
	}
	slot->polled_tick = spdk_get_ticks();
	slot->polled_jfc = ctx_arg ? *(const uint32_t *)ctx_arg : UINT32_MAX;
	return true;
}

static int
nvmf_urma_process_completion_timed(const urma_cr_t *completion,
		const struct spdk_urma_completion_timing *timing)
{
	struct nvmf_urma_cqe_ctx *ctx;
	struct nvmf_urma_qpair *uqpair = NULL;
	struct nvmf_urma_completion_msg *msg;

	if (spdk_urma_cr_is_fake(completion)) {
		return 0;
	}
	ctx = (void *)completion->user_ctx;
	if (ctx == NULL) {
		return 0;
	}
	if (ctx->type == NVMF_URMA_CQE_CAPSULE_TX) {
		uqpair = ctx->owner;
	} else if (ctx->type == NVMF_URMA_CQE_BUFFERED_TX) {
		uqpair = ((struct nvmf_urma_rsp_tx_slot *)ctx->owner)->qpair;
	} else if (ctx->type == NVMF_URMA_CQE_CAPSULE_RX) {
		uqpair = ((struct nvmf_urma_cmd_rx_slot *)ctx->owner)->qpair;
	} else if (ctx->type == NVMF_URMA_CQE_DATA) {
		struct nvmf_urma_req *ureq = ctx->owner;

		uqpair = nvmf_urma_qpair(ureq->req.qpair);
	}
	if (uqpair == NULL || uqpair->thread == NULL || uqpair->thread == spdk_get_thread()) {
		return nvmf_urma_handle_completion_timed(completion, timing);
	}
	msg = malloc(sizeof(*msg));
	if (msg == NULL) {
		nvmf_urma_disconnect_qpair(uqpair);
		return -ENOMEM;
	}
	msg->completion = *completion;
	msg->timing = timing != NULL ? *timing : (struct spdk_urma_completion_timing){};
	msg->timing.forwarded = true;
	if (spdk_thread_send_msg(uqpair->thread, nvmf_urma_completion_msg_fn, msg) != 0) {
		free(msg);
		/* The WR reference deliberately remains held.  The owner thread is no
		 * longer accepting work, so quarantining this qpair is safer than
		 * freeing memory still named by the completion context. */
		SPDK_ERRLOG("qpair qid=%u completion handoff failed; quarantining\n",
			    uqpair->qpair.qid);
		nvmf_urma_disconnect_qpair(uqpair);
		return -EIO;
	}
	return 0;
}

static int
nvmf_urma_process_completion(const urma_cr_t *completion)
{
	return nvmf_urma_process_completion_timed(completion, NULL);
}

/* Only anomalous intervals are enqueued. This records local software service,
 * not the time a CR became visible to hardware. The first poll has no gap. */
static void
nvmf_urma_record_recv_poll(struct nvmf_urma_poll_group *group, uint32_t jfc,
		const struct spdk_urma_jfc_poll_timing *timing, int count)
{
	struct nvmf_urma_recv_probe *probe = &group->recv_probes[jfc];
	uint64_t hz = spdk_get_ticks_hz();
	uint64_t threshold = spdk_max(hz / 2000, 1u);
	uint64_t previous = probe->previous_end_tick;
	uint64_t busy_start = probe->busy_start_tick;
	uint64_t busy_attempts = probe->busy_attempts;
	bool gap = previous != 0 && timing->start_tick >= previous &&
		   timing->start_tick - previous >= threshold;
	bool slow = timing->end_tick >= timing->start_tick &&
		    timing->end_tick - timing->start_tick >= threshold;
	bool busy_end = !timing->busy && busy_start != 0 &&
			timing->end_tick >= busy_start && timing->end_tick - busy_start >= threshold;

	if (timing->busy) {
		if (probe->busy_start_tick == 0) {
			probe->busy_start_tick = timing->start_tick;
		}
		probe->busy_attempts++;
	} else {
		probe->busy_start_tick = 0;
		probe->busy_attempts = 0;
	}
	probe->previous_end_tick = timing->end_tick;
	if (gap || slow || busy_end) {
		const struct spdk_diag_field fields[] = {
			{"pg", group->worker_index, false},
			{"recv_jfc", jfc, false},
			{"previous_end_tick", previous, false},
			{"start_tick", timing->start_tick, false},
			{"end_tick", timing->end_tick, false},
			{"busy_start_tick", busy_start, false},
			{"busy_attempts", busy_attempts, false},
			{"busy", timing->busy, false},
			{"gap", gap, false},
			{"slow", slow, false},
			{"busy_end", busy_end, false},
			{"count", (uint64_t)(int64_t)count, true},
			{"target_hz", hz, false},
			{"core", spdk_env_get_current_core(), false},
		};
		spdk_diag_record("URMA_RECV_POLL", fields, SPDK_COUNTOF(fields), NULL, NULL, NULL, NULL);
	}
}

static int
nvmf_urma_poll_group_poll(struct spdk_nvmf_transport_poll_group *base)
{
	struct nvmf_urma_poll_group *group = SPDK_CONTAINEROF(base, struct nvmf_urma_poll_group, group);
	struct nvmf_urma_transport *transport = SPDK_CONTAINEROF(base->transport,
							 struct nvmf_urma_transport, transport);
	struct nvmf_urma_qpair *uqpair, *tmp;
	urma_cr_t completions[64];
	uint32_t stride = spdk_max(transport->worker_count, 1u);
	int total = 0;
	int hard_err = 0;

	/* SE_Review #1/#5: 批内出错不再立即 return——剩余已取出的 CR 照常处理，
	 * 错误记到最后返回，避免连带丢弃其他 qpair 的成功完成。 */
	for (uint32_t j = group->worker_index; j < transport->device->send_jfc_count && hard_err == 0; j += stride) {
		struct spdk_urma_completion_timing timing = {};
		bool profiled = urma_push_profile_enabled();
		bool slow_poll = false;
		int count;

		if (profiled) {
			count = spdk_urma_device_poll_send_jfc_timed(transport->device, j,
					SPDK_COUNTOF(completions), completions, &timing.poll);
			slow_poll = urma_push_profile_poll(
				    timing.poll.start_tick, timing.poll.end_tick,
				    timing.poll.previous_end_tick, timing.poll.busy, count,
				    (uint32_t)((uintptr_t)transport->device >> 7) ^ j);
		} else {
			count = spdk_urma_device_poll_send_jfc(transport->device, j,
					SPDK_COUNTOF(completions), completions);
		}
		if (count < 0) {
			hard_err = hard_err != 0 ? hard_err : -EIO;
			break;
		}
		if (profiled && (count > 0 || slow_poll)) {
			timing.jfc_index = j;
			timing.batch_count = count;
			timing.poll_pg = group->worker_index;
			timing.poll_core = spdk_env_get_current_core();
			timing.poll_thread = spdk_get_thread() ?
					     spdk_thread_get_id(spdk_get_thread()) : 0;
			if (slow_poll) {
				struct urma_push_poll_record poll = {
					.start = timing.poll.start_tick,
					.end = timing.poll.end_tick,
					.previous = timing.poll.previous_end_tick,
					.device = (uintptr_t)transport->device, .jfc = j,
					.pg = timing.poll_pg, .core = timing.poll_core,
					.thread = timing.poll_thread, .count = count,
				};

				urma_push_profile_poll_record(&poll);
			}
		}
		for (int i = 0; i < count; i++) {
			int rc = nvmf_urma_process_completion_timed(&completions[i],
							 profiled ? &timing : NULL);
			if (rc < 0) {
				hard_err = hard_err != 0 ? hard_err : rc;
				continue;
			}
			total += rc;
		}
	}
	for (uint32_t j = group->worker_index; j < transport->device->recv_jfc_count && hard_err == 0; j += stride) {
		int count;

		if (group->recv_probes != NULL) {
			struct spdk_urma_jfc_poll_timing timing;
			count = spdk_urma_device_poll_recv_jfc_timed(transport->device, j,
					SPDK_COUNTOF(completions), completions,
					nvmf_urma_prepare_recv_cr, &j, &timing);
			nvmf_urma_record_recv_poll(group, j, &timing, count);
		} else {
			count = spdk_urma_device_poll_recv_jfc(transport->device, j,
					SPDK_COUNTOF(completions), completions,
					nvmf_urma_prepare_recv_cr, &j);
		}
		if (count < 0) {
			hard_err = hard_err != 0 ? hard_err : -EIO;
			break;
		}
		for (int i = 0; i < count; i++) {
			int rc = nvmf_urma_process_completion(&completions[i]);
			if (rc < 0) {
				hard_err = hard_err != 0 ? hard_err : rc;
				continue;
			}
			total += rc;
		}
	}

#ifdef SPDK_CONFIG_URMA_RELIABILITY
	TAILQ_FOREACH_SAFE(uqpair, &group->qpairs, link, tmp) {
		if (uqpair->rel_dev != NULL) {
			nvmf_urma_rel_poll_qpair(uqpair, &total);
		}
	}
#endif
	total += nvmf_urma_poll_retry_responses(group);
	if (transport->urma_opts.capsule_transport == SPDK_URMA_CAPSULE_TRANSPORT_URMA) {
		return hard_err != 0 ? hard_err : total;
	}

	TAILQ_FOREACH_SAFE(uqpair, &group->qpairs, link, tmp) {
		/* Modified By Yida(v4): drain every fully-arrived capsule instead of
		 * one per poll round — bursty submitters used to back up one capsule
		 * per round in the rcvbuf. Capped at NVMF_URMA_CAPSULE_BATCH so JFC
		 * completions for in-flight data still get polled promptly. */
		for (int n = 0;
		     uqpair->capsule_transport == SPDK_URMA_CAPSULE_TRANSPORT_TCP &&
		     n < NVMF_URMA_CAPSULE_BATCH; n++) {
			int rc = nvmf_urma_receive_capsule(uqpair);

			if (rc < 0) {
				nvmf_urma_disconnect_qpair(uqpair);
				total++;
				break;
			}
			if (rc == 0) {
				break;
			}
			total += rc;
		}
	}
	return hard_err != 0 ? hard_err : total;
}

static void
nvmf_urma_release_req(struct nvmf_urma_req *ureq)
{
	struct nvmf_urma_qpair *uqpair = nvmf_urma_qpair(ureq->req.qpair);
	uint64_t t_rel0 = spdk_get_ticks(); /* Modified By Yida(v3): release start */
	const struct spdk_urma_stage_trace *stage = &ureq->stage_trace;
	const struct spdk_nvmf_request *req = &ureq->req;
	uint64_t hz = stage->target_ticks_hz;

	if (!nvmf_urma_unimport_transient(ureq)) {
		return;
	}
	if (req->cmd->nvme_cmd.opc == SPDK_NVME_OPC_READ && req->p99_trace_enabled) {
		spdk_trace_record(TRACE_URMA_P99_END, 0, 0, 0,
				  (uintptr_t)req, stage->trace_seq, stage->flags);
	}

	nvmf_urma_response_wait_end(ureq);

	/* Log after data completion, outside this request's measured bdev/data path.
	 * These durations include SPDK scheduling; they are not pure SSD service time. */
	if (req->p99_trace_enabled && req->cmd->nvme_cmd.opc == SPDK_NVME_OPC_READ &&
	    (stage->flags & SPDK_URMA_STAGE_TRACE_COMPLETE) && hz != 0 &&
	    stage->exec_tick != 0 && req->p99_read_callback_tick != 0 &&
	    stage->exec_tick <= req->p99_read_enter_tick &&
	    req->p99_read_enter_tick <= req->p99_read_submit_tick &&
	    req->p99_read_submit_tick <= req->p99_read_submit_return_tick &&
	    req->p99_read_submit_tick <= req->p99_read_callback_tick &&
	    req->p99_read_callback_tick <= stage->bdev_cpl_tick &&
	    (urma_stage_mode() == URMA_STAGE_BUFFER ||
	     (urma_stage_mode() == URMA_STAGE_LEGACY &&
	      (stage->bdev_cpl_tick - stage->exec_tick) >= (hz / 2500)))) {
		if (urma_stage_mode() == URMA_STAGE_LEGACY) {
			do {
				const struct spdk_diag_field fields[] = {
				    {"trace_seq", (uint64_t)(stage->trace_seq), false},
				    {"qid", (uint64_t)(uqpair->qpair.qid), false},
				    {"cid", (uint64_t)(req->cmd->nvme_cmd.cid), false},
				    {"bdev_us",
				     (uint64_t)((stage->bdev_cpl_tick - stage->exec_tick) *
						1000000 / hz),
				     false},
				    {"exec_to_read_us",
				     (uint64_t)((req->p99_read_enter_tick - stage->exec_tick) *
						1000000 / hz),
				     false},
				    {"read_to_submit_us",
				     (uint64_t)((req->p99_read_submit_tick -
						 req->p99_read_enter_tick) *
						1000000 / hz),
				     false},
				    {"submit_call_us",
				     (uint64_t)((req->p99_read_submit_return_tick -
						 req->p99_read_submit_tick) *
						1000000 / hz),
				     false},
				    {"submit_to_callback_us",
				     (uint64_t)((req->p99_read_callback_tick -
						 req->p99_read_submit_tick) *
						1000000 / hz),
				     false},
				    {"callback_to_complete_us",
				     (uint64_t)((stage->bdev_cpl_tick -
						 req->p99_read_callback_tick) *
						1000000 / hz),
				     false},
				    {"enomem_wait_us",
				     (uint64_t)(req->p99_read_wait_ticks * 1000000 / hz), false},
				    {"enomem_count", (uint64_t)(req->p99_read_enomem_count), false},
				};
				spdk_diag_record("URMA_BDEV_DETAIL", fields,
						 sizeof(fields) / sizeof(fields[0]), NULL, NULL,
						 NULL, NULL);
			} while (0);
		} else {
			const struct spdk_nvme_cmd *cmd = &req->cmd->nvme_cmd;
			const struct urma_stage_record record = { .v = {
				stage->trace_seq, uqpair->qpair.qid, cmd->cid,
				(uint64_t)cmd->cdw10 | ((uint64_t)cmd->cdw11 << 32),
				(cmd->cdw12 & 0xffffu) + 1, hz, stage->exec_tick,
				req->p99_read_enter_tick, req->p99_read_submit_tick,
				req->p99_read_submit_return_tick, req->p99_read_callback_tick,
				req->p99_read_wait_ticks, req->p99_read_enomem_count,
				stage->rx_tick, stage->buffer_tick, stage->bdev_cpl_tick,
				stage->data_post_tick, stage->data_cpl_tick, t_rel0,
				stage->target_lcore, stage->flags, 0, 0, 0
			} };
			urma_stage_append(&record);
		}

	}
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	nvmf_urma_rel_wait_remove(ureq);
	nvmf_urma_rel_release_req_segments(ureq);
#endif
	/* Modified By Yida: if local_region was cached, keep it cached for future I/O reuse */
	if (ureq->local_region != NULL && ureq->cache_entry == NULL &&
	    !ureq->local_region_external) {
		spdk_nvme_urma_unregister_memory(ureq->local_region);
	}
	ureq->local_region = NULL;
	ureq->cache_entry = NULL;
	ureq->local_region_external = false;
	/* Modified By Yida(v7): import 缓存保活的段留在缓存里，不 unimport */
	if (ureq->remote_seg != NULL && !ureq->remote_seg_cached) {
		urma_unimport_seg(ureq->remote_seg);
		free(ureq->remote_seg_handle);
	}
	ureq->remote_seg_handle = NULL;
	ureq->remote_seg = NULL;
	ureq->remote_seg_cached = false;
	/* Modified By Yida(v3): release — unregister (uncached) + urma_unimport_seg */
	NVMF_URMA_TGT_STAGE(release, spdk_get_ticks() - t_rel0);
	spdk_iobuf_exchange_finish(&ureq->exchange, ureq->req.iov);
	ureq->req.iobuf_exchange = NULL;
	if (ureq->req.data_from_pool) {
		spdk_nvmf_request_free_buffers(&ureq->req, &uqpair->group->group,
					       &uqpair->transport->transport);
	}
	ureq->req.iovcnt = 0;
	ureq->state = NVMF_URMA_REQ_FREE;
	TAILQ_REMOVE(&uqpair->working_reqs, ureq, link);
	TAILQ_INSERT_TAIL(&uqpair->free_reqs, ureq, link);
	uqpair->qpair.queue_depth--;
}

static void
nvmf_urma_req_free(struct spdk_nvmf_request *req)
{
	nvmf_urma_release_req(nvmf_urma_req(req));
}

static void
nvmf_urma_req_complete(struct spdk_nvmf_request *req)
{
	struct nvmf_urma_req *ureq = nvmf_urma_req(req);
	struct spdk_nvmf_qpair *qpair = req->qpair;
	struct nvmf_urma_qpair *uqpair = nvmf_urma_qpair(qpair);
	uint64_t now = spdk_get_ticks();

	/* Modified By Yida(v3): W9 — spdk_nvmf_request_exec -> target request completion */
	if (ureq->exec_tick != 0) {
		NVMF_URMA_TGT_STAGE(exec, now - ureq->exec_tick);
		ureq->exec_tick = 0;
	}
	if (ureq->stage_trace.flags & SPDK_URMA_STAGE_TRACE_REQUESTED) {
		ureq->stage_trace.bdev_cpl_tick = now;
		if (req->cmd->nvme_cmd.opc == SPDK_NVME_OPC_READ) {
			spdk_trace_record_tsc(now, TRACE_URMA_P99_BDEV_DONE, 0, 0, 0,
					      (uintptr_t)req, ureq->stage_trace.trace_seq);
		}
	}
	if (spdk_unlikely(spdk_urma_lifetime_is_closing(&uqpair->lifetime))) {
		nvmf_urma_release_req(ureq);
		return;
	}

	ureq->rsp.nvme_cpl.cid = ureq->cmd.nvme_cmd.cid;
	ureq->rsp.nvme_cpl.sqid = qpair->qid;
	if (qpair->ctrlr == NULL || !qpair->ctrlr->sq_flow_control_disabled) {
		qpair->sq_head = qpair->sq_head == qpair->sq_head_max ? 0 : qpair->sq_head + 1;
		ureq->rsp.nvme_cpl.sqhd = qpair->sq_head;
	}
	if (spdk_nvme_cpl_is_success(&ureq->rsp.nvme_cpl) &&
	    req->xfer == SPDK_NVME_DATA_CONTROLLER_TO_HOST && req->length != 0) {
		int post_rc = nvmf_urma_post_data(ureq, true);

		if (post_rc == 0) {
			return;
		}
		if (post_rc == -EAGAIN) {
#ifdef SPDK_CONFIG_URMA_RELIABILITY
			nvmf_urma_rel_wait_enqueue(ureq, true);
			return;
#endif
		}
		ureq->rsp.nvme_cpl.status.sct = SPDK_NVME_SCT_GENERIC;
		ureq->rsp.nvme_cpl.status.sc = SPDK_NVME_SC_INTERNAL_DEVICE_ERROR;
	}
	if (nvmf_urma_send_response(ureq) != 0) {
		nvmf_urma_disconnect_qpair(uqpair);
	}
}

static bool
nvmf_urma_qpair_destroy_endpoints(struct nvmf_urma_qpair *uqpair)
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
			if (uqpair->device != NULL &&
			    uqpair->device->opts.transport_mode == URMA_TM_RC &&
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
nvmf_urma_qpair_flush(struct nvmf_urma_qpair *uqpair)
{
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	struct nvmf_urma_req *wait_req, *wait_tmp;

	TAILQ_FOREACH_SAFE(wait_req, &uqpair->rel_wait, rel_link, wait_tmp) {
		nvmf_urma_rel_wait_remove(wait_req);
		nvmf_urma_rel_release_req_segments(wait_req);
		nvmf_urma_release_req(wait_req);
	}
#endif
	urma_jetty_attr_t attr = {
		.mask = JETTY_STATE,
		.state = URMA_JETTY_STATE_ERROR,
	};
	urma_cr_t completions[64];

	for (uint32_t i = 0; i < uqpair->jetty_count; i++) {
		int count;

		if (uqpair->jettys == NULL || uqpair->jettys[i] == NULL) {
			continue;
		}
		(void)urma_modify_jetty(uqpair->jettys[i], &attr);
		do {
			count = urma_flush_jetty(uqpair->jettys[i], SPDK_COUNTOF(completions),
						 completions);
			for (int j = 0; j < count; j++) {
				(void)nvmf_urma_process_completion(&completions[j]);
			}
		} while (count == SPDK_COUNTOF(completions));
	}
}

static void
nvmf_urma_recv_drain_unlock(struct nvmf_urma_qpair *uqpair, uint64_t begin,
		uint64_t acquired, uint64_t destroy_begin, uint64_t destroy_end)
{
	uint64_t end = begin ? spdk_get_ticks() : 0;

	spdk_urma_device_unlock_recv_jfcs(uqpair->device);
	uint64_t unlock_end = begin ? spdk_get_ticks() : 0;
	if (begin != 0) {
		uint64_t hz = spdk_get_ticks_hz();
		if (unlock_end >= begin && unlock_end - begin >= spdk_max(hz / 2000, 1u)) {
			const struct spdk_diag_field fields[] = {
				{"qid", uqpair->qpair.qid, false},
				{"qpair", (uintptr_t)uqpair, false},
				{"begin_tick", begin, false},
				{"acquired_tick", acquired, false},
				{"destroy_begin_tick", destroy_begin, false},
				{"destroy_end_tick", destroy_end, false},
				{"unlock_begin_tick", end, false},
				{"unlock_end_tick", unlock_end, false},
				{"recv_jfc_count", uqpair->device->recv_jfc_count, false},
				{"target_hz", hz, false},
				{"core", spdk_env_get_current_core(), false},
			};
			spdk_diag_record("URMA_RECV_DRAIN", fields, SPDK_COUNTOF(fields), NULL, NULL, NULL, NULL);
		}
	}
}

static bool
nvmf_urma_qpair_quiesce_receives(struct nvmf_urma_qpair *uqpair)
{
	urma_cr_t completions[64];
	uint32_t polled = 0;
	uint64_t posted = 0;
	bool probe = spdk_urma_tail_probe_enabled();
	bool destroyed;
	uint64_t begin = 0, acquired = 0, destroy_begin = 0, destroy_end = 0;

	if (uqpair->capsule_transport != SPDK_URMA_CAPSULE_TRANSPORT_URMA ||
	    uqpair->device == NULL || uqpair->capsule_rx_slots == NULL) {
		return nvmf_urma_qpair_drained(uqpair);
	}

	for (;;) {
		int count = 0;

		begin = probe ? spdk_get_ticks() : 0;
		spdk_urma_device_lock_recv_jfcs(uqpair->device);
		acquired = probe ? spdk_get_ticks() : 0;
		for (uint32_t i = 0; i < uqpair->device->recv_jfc_count && count == 0; i++) {
			count = spdk_urma_device_poll_recv_jfc_locked(uqpair->device, i,
					SPDK_COUNTOF(completions), completions,
					nvmf_urma_prepare_recv_cr, &i);
		}
		if (count == 0) {
			break;
		}
		nvmf_urma_recv_drain_unlock(uqpair, begin, acquired, destroy_begin, destroy_end);
		for (int i = 0; i < count; i++) {
			(void)nvmf_urma_process_completion(&completions[i]);
		}
		polled += count;
		if (polled >= SPDK_URMA_RX_QUIESCE_BUDGET) {
			return false;
		}
	}

	for (uint32_t i = 0; i < uqpair->capsule_rx_count; i++) {
		posted += spdk_urma_rx_ref_is_posted(&uqpair->capsule_rx_slots[i].rx_ref);
	}
	if (!TAILQ_EMPTY(&uqpair->working_reqs) ||
	    spdk_urma_lifetime_refs(&uqpair->lifetime) != posted) {
		nvmf_urma_recv_drain_unlock(uqpair, begin, acquired, destroy_begin, destroy_end);
		return false;
	}

	destroy_begin = probe ? spdk_get_ticks() : 0;
	destroyed = nvmf_urma_qpair_destroy_endpoints(uqpair);
	destroy_end = probe ? spdk_get_ticks() : 0;
	if (!destroyed) {
		nvmf_urma_recv_drain_unlock(uqpair, begin, acquired, destroy_begin, destroy_end);
		return false;
	}
	for (uint32_t i = 0; i < uqpair->capsule_rx_count; i++) {
		(void)spdk_urma_rx_ref_retire(&uqpair->capsule_rx_slots[i].rx_ref,
					      &uqpair->lifetime);
	}
	nvmf_urma_recv_drain_unlock(uqpair, begin, acquired, destroy_begin, destroy_end);
	return nvmf_urma_qpair_drained(uqpair);
}

/* Teardown is legal only after every posted WR completion has finished and
 * every framework request has returned. */
static void
nvmf_urma_qpair_drain_finish(struct nvmf_urma_qpair *uqpair)
{
	spdk_nvmf_transport_qpair_fini_cb cb_fn = uqpair->fini_cb;
	void *cb_arg = uqpair->fini_arg;

	if (uqpair->drain_poller != NULL) {
		spdk_poller_unregister(&uqpair->drain_poller);
	}

	assert(nvmf_urma_qpair_drained(uqpair));

	(void)nvmf_urma_qpair_destroy_endpoints(uqpair);
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	if (uqpair->rel_dev != NULL) {
		nvmf_urma_rel_reap_deferred(uqpair);
		/* Device::close() releases imported targets and segments. */
		uqpair->rel_target = NULL;
		urma_rel_device_destroy(uqpair->rel_dev);
		uqpair->rel_dev = NULL;
		uqpair->rel_closed = false;
	}
#endif
	free(uqpair->target_jettys);
	free(uqpair->jettys);
	free(uqpair->jfrs);
	nvmf_urma_capsule_resources_fini(uqpair);
	/* Modified By Yida: unregister all cached target-side memory regions before freeing qpair */
	for (int i = 0; i < NVMF_URMA_REG_CACHE_SIZE; i++) {
		struct nvmf_urma_reg_entry *e = &uqpair->reg_cache[i];
		if (e->used) {
			spdk_nvme_urma_unregister_memory(e->region);
			e->used = false;
			e->region = NULL;
		}
	}
	spdk_urma_device_close(uqpair->device);
	if (uqpair->fd >= 0) {
		close(uqpair->fd);
	}
	free(uqpair->hs_local_data);
	free(uqpair->reqs);
	free(uqpair);
	if (cb_fn != NULL) {
		cb_fn(cb_arg);
	}
}

static int
nvmf_urma_drain_poll(void *arg)
{
	struct nvmf_urma_qpair *uqpair = arg;

	/* The qpair may already be absent from its transport poll group. */
#ifdef SPDK_CONFIG_URMA_RELIABILITY
	if (uqpair->rel_dev != NULL) {
		nvmf_urma_rel_poll_qpair(uqpair, NULL);
	}
#endif
	(void)nvmf_urma_retry_responses(uqpair);
	(void)nvmf_urma_qpair_quiesce_receives(uqpair);
	if (nvmf_urma_qpair_drained(uqpair)) {
		nvmf_urma_qpair_drain_finish(uqpair);
		return SPDK_POLLER_BUSY;
	}
	if (spdk_get_ticks() >= uqpair->drain_deadline_tsc) {
		SPDK_ERRLOG("qpair qid=%u remains quarantined: refs=%" PRIu64
			    " working_reqs=%u; retrying jetty flush\n",
			    uqpair->qpair.qid, spdk_urma_lifetime_refs(&uqpair->lifetime),
			    uqpair->qpair.queue_depth);
		nvmf_urma_qpair_flush(uqpair);
		uqpair->drain_deadline_tsc = spdk_get_ticks() +
					     NVMF_URMA_DRAIN_TIMEOUT_S * spdk_get_ticks_hz();
	}
	return SPDK_POLLER_BUSY;
}

static void
nvmf_urma_qpair_fini(struct spdk_nvmf_qpair *qpair,
		     spdk_nvmf_transport_qpair_fini_cb cb_fn, void *cb_arg)
{
	struct nvmf_urma_qpair *uqpair = nvmf_urma_qpair(qpair);

	if (uqpair->draining) {
		/* 通用层不应重复 fini；防御性兜底，避免双注册 poller / 双回调。 */
		SPDK_ERRLOG("qpair qid=%u fini called while already draining\n", qpair->qid);
		return;
	}

	/* Modified By Yida(v8): 断连时在途资源可能还没落完 —— PULLING/PUSHING 的
	 * 数据 WR 需要等 JFC CR，转发到 owner thread 的完成消息需要等它被执行。
	 * 先把这些引用排干，再走 drain_finish 的 teardown。 */
	uqpair->fini_cb = cb_fn;
	uqpair->fini_arg = cb_arg;
	uqpair->draining = true;
	spdk_urma_lifetime_close(&uqpair->lifetime);
	(void)nvmf_urma_retry_responses(uqpair);
	nvmf_urma_qpair_flush(uqpair);
	(void)nvmf_urma_qpair_quiesce_receives(uqpair);
	uqpair->drain_deadline_tsc = spdk_get_ticks() +
				     NVMF_URMA_DRAIN_TIMEOUT_S * spdk_get_ticks_hz();

	if (nvmf_urma_qpair_drained(uqpair)) {
		nvmf_urma_qpair_drain_finish(uqpair);
		return;
	}
	uqpair->drain_poller = SPDK_POLLER_REGISTER(nvmf_urma_drain_poll, uqpair,
			       NVMF_URMA_DRAIN_POLL_US);
}

/* A rejected handshake that already passed the HELLO_RSP RX-readiness barrier
 * has posted command receive WRs whose flush CRs live in the device-wide shared
 * recv JFCs.  Reuse qpair_fini()'s drain state machine so teardown waits for
 * those CRs.  No framework qpair exists yet, so the fini callback is NULL;
 * drain_finish() guards it, and the qpair state is still UNINITIALIZED so a
 * flush CR cannot trigger a spurious spdk_nvmf_qpair_disconnect(). */
static void
nvmf_urma_accept_reject_drain(struct nvmf_urma_qpair *uqpair)
{
	nvmf_urma_qpair_fini(&uqpair->qpair, NULL, NULL);
}

static int
nvmf_urma_fill_trid(struct nvmf_urma_qpair *uqpair, struct spdk_nvme_transport_id *trid,
		    bool peer)
{
	memset(trid, 0, sizeof(*trid));
	spdk_nvme_trid_populate_transport(trid, SPDK_NVME_TRANSPORT_URMA);
	trid->adrfam = strchr(peer ? uqpair->peer_addr : uqpair->local_addr, ':') != NULL ?
			 SPDK_NVMF_ADRFAM_IPV6 : SPDK_NVMF_ADRFAM_IPV4;
	snprintf(trid->traddr, sizeof(trid->traddr), "%s", peer ? uqpair->peer_addr : uqpair->local_addr);
	snprintf(trid->trsvcid, sizeof(trid->trsvcid), "%s", uqpair->service);
	return 0;
}

static int nvmf_urma_qpair_get_peer_trid(struct spdk_nvmf_qpair *qpair,
		struct spdk_nvme_transport_id *trid)
{
	return nvmf_urma_fill_trid(nvmf_urma_qpair(qpair), trid, true);
}
static int nvmf_urma_qpair_get_local_trid(struct spdk_nvmf_qpair *qpair,
		struct spdk_nvme_transport_id *trid)
{
	return nvmf_urma_fill_trid(nvmf_urma_qpair(qpair), trid, false);
}
static int nvmf_urma_qpair_get_listen_trid(struct spdk_nvmf_qpair *qpair,
		struct spdk_nvme_transport_id *trid)
{
	return nvmf_urma_fill_trid(nvmf_urma_qpair(qpair), trid, false);
}

static void
nvmf_urma_discover(struct spdk_nvmf_transport *transport,
		    struct spdk_nvme_transport_id *trid,
		    struct spdk_nvmf_discovery_log_page_entry *entry)
{
	/* URMA does not have an assigned 8-bit NVMe-oF TRTYPE yet.  Use the
	 * vendor-specific/reserved value until the standards allocation lands. */
	entry->trtype = 0xff;
	entry->adrfam = trid->adrfam;
	spdk_strcpy_pad(entry->trsvcid, trid->trsvcid, sizeof(entry->trsvcid), ' ');
	spdk_strcpy_pad(entry->traddr, trid->traddr, sizeof(entry->traddr), ' ');
	memcpy(entry->tsas.raw, "URMA", 4);
}
static void nvmf_urma_qpair_abort_request(struct spdk_nvmf_qpair *qpair,
		struct spdk_nvmf_request *req)
{
	req->rsp->nvme_cpl.status.sct = SPDK_NVME_SCT_GENERIC;
	req->rsp->nvme_cpl.status.sc = SPDK_NVME_SC_ABORTED_BY_REQUEST;
	spdk_nvmf_request_complete(req);
}

const struct spdk_nvmf_transport_ops spdk_nvmf_transport_urma = {
	.name = "URMA",
	.type = SPDK_NVME_TRANSPORT_URMA,
	.opts_init = nvmf_urma_opts_init,
	.create = nvmf_urma_create,
	.dump_opts = nvmf_urma_dump_opts,
	.destroy = nvmf_urma_destroy,
	.listen = nvmf_urma_listen,
	.stop_listen = nvmf_urma_stop_listen,
	.listener_discover = nvmf_urma_discover,
	.poll_group_create = nvmf_urma_poll_group_create,
	.poll_group_destroy = nvmf_urma_poll_group_destroy,
	.poll_group_add = nvmf_urma_poll_group_add,
	.poll_group_remove = nvmf_urma_poll_group_remove,
	.poll_group_poll = nvmf_urma_poll_group_poll,
	.req_free = nvmf_urma_req_free,
	.req_complete = nvmf_urma_req_complete,
	.req_get_buffers_done = nvmf_urma_req_get_buffers_done,
	.qpair_fini = nvmf_urma_qpair_fini,
	.qpair_get_local_trid = nvmf_urma_qpair_get_local_trid,
	.qpair_get_peer_trid = nvmf_urma_qpair_get_peer_trid,
	.qpair_get_listen_trid = nvmf_urma_qpair_get_listen_trid,
	.qpair_abort_request = nvmf_urma_qpair_abort_request,
};

SPDK_NVMF_TRANSPORT_REGISTER(urma, &spdk_nvmf_transport_urma);
SPDK_LOG_REGISTER_COMPONENT(nvmf_urma)

static void
nvmf_urma_p99_trace(void)
{
	struct spdk_trace_tpoint_opts opts[] = {
		{ "URMA_P99_BEGIN", TRACE_URMA_P99_BEGIN, OWNER_TYPE_NONE, OBJECT_NONE, 0,
		  {{ "req", SPDK_TRACE_ARG_TYPE_PTR, 8 }, { "seq", SPDK_TRACE_ARG_TYPE_INT, 8 },
		   { "qid", SPDK_TRACE_ARG_TYPE_INT, 4 }, { "cid", SPDK_TRACE_ARG_TYPE_INT, 4 },
		   { "lba", SPDK_TRACE_ARG_TYPE_INT, 8 }, { "blocks", SPDK_TRACE_ARG_TYPE_INT, 4 }} },
		{ "URMA_P99_BDEV_DONE", TRACE_URMA_P99_BDEV_DONE, OWNER_TYPE_NONE, OBJECT_NONE, 0,
		  {{ "req", SPDK_TRACE_ARG_TYPE_PTR, 8 }, { "seq", SPDK_TRACE_ARG_TYPE_INT, 8 }} },
		{ "URMA_P99_END", TRACE_URMA_P99_END, OWNER_TYPE_NONE, OBJECT_NONE, 0,
		  {{ "req", SPDK_TRACE_ARG_TYPE_PTR, 8 }, { "seq", SPDK_TRACE_ARG_TYPE_INT, 8 },
		   { "flags", SPDK_TRACE_ARG_TYPE_INT, 4 }} },
		{ "URMA_P99_CLOCK", TRACE_URMA_P99_CLOCK, OWNER_TYPE_NONE, OBJECT_NONE, 0,
		  {{ "mono_ns", SPDK_TRACE_ARG_TYPE_INT, 8 }, { "bracket_ticks", SPDK_TRACE_ARG_TYPE_INT, 8 }} },
	};

	spdk_trace_register_description_ext(opts, SPDK_COUNTOF(opts));
}
SPDK_TRACE_REGISTER_FN(nvmf_urma_p99_trace, "urma_p99", TRACE_GROUP_URMA_P99)
