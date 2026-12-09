/* SPDX-License-Identifier: BSD-3-Clause */
/* Deterministic replay of receive lock contention and delayed endpoint destroy. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/queue.h>
#define SPDK_COUNTOF(a) (sizeof(a)/sizeof((a)[0]))
#define spdk_max(a,b) ((a)>(b)?(a):(b))
#define SPDK_URMA_CAPSULE_TRANSPORT_URMA 1
#define SPDK_URMA_RX_QUIESCE_BUDGET 4096
struct spdk_diag_field { const char *name; uint64_t value; bool signed_value; };
struct spdk_urma_jfc_poll_timing { uint64_t start_tick, end_tick, previous_end_tick; bool busy; };
struct nvmf_urma_recv_probe { uint64_t previous_end_tick, busy_start_tick, busy_attempts; };
struct nvmf_urma_poll_group { struct nvmf_urma_recv_probe *recv_probes; unsigned worker_index; };
struct spdk_urma_device { unsigned recv_jfc_count; };
struct rx_ref { bool posted; };
struct rx_slot { struct rx_ref rx_ref; };
struct life { unsigned refs; };
struct nvmf_urma_qpair {
 int capsule_transport;
 struct spdk_urma_device *device;
 struct rx_slot *capsule_rx_slots;
 unsigned capsule_rx_count;
 struct { unsigned qid; } qpair;
 TAILQ_HEAD(,unused) working_reqs;
 struct life lifetime;
};
typedef struct { int unused; } urma_cr_t;
static uint64_t ticks, wait_delay, destroy_delay;
static bool enabled=true, locked, destroy_ok=true;
static unsigned records, destroy_calls, poll_count;
static const char *record_kind;
static struct spdk_diag_field saved[32];
static size_t saved_n;
static uint64_t spdk_get_ticks(void) { return ticks; }
static uint64_t spdk_get_ticks_hz(void) { return 1000000; }
static unsigned spdk_env_get_current_core(void) { return 3; }
static bool spdk_urma_tail_probe_enabled(void) { return enabled; }
static void spdk_diag_record(const char *kind,const struct spdk_diag_field *f,size_t n,
 void *a,void *b,void *c,void *d) {
 assert(!locked); assert(n <= SPDK_COUNTOF(saved));
 memcpy(saved,f,n*sizeof(*f)); saved_n=n;record_kind=kind;records++;
}
static uint64_t value(const char *name) {
 for(size_t i=0;i<saved_n;i++) if(!strcmp(saved[i].name,name)) return saved[i].value;
 assert(false);return 0;
}
static void spdk_urma_device_lock_recv_jfcs(struct spdk_urma_device *d) {
 assert(!locked); ticks+=wait_delay; locked=true;
}
static void spdk_urma_device_unlock_recv_jfcs(struct spdk_urma_device *d) { assert(locked);locked=false; }
static int spdk_urma_device_poll_recv_jfc_locked(struct spdk_urma_device *d,unsigned j,
 int n,urma_cr_t *cr,void *cb,void *ctx) { assert(locked);poll_count++;return 0; }
#define nvmf_urma_prepare_recv_cr NULL
static int nvmf_urma_process_completion(urma_cr_t *c) { return 0; }
static bool spdk_urma_rx_ref_is_posted(struct rx_ref *r) { return r->posted; }
static unsigned spdk_urma_lifetime_refs(struct life *l) { return l->refs; }
static bool spdk_urma_rx_ref_retire(struct rx_ref *r,struct life *l) {
 if(!r->posted)return false; r->posted=false;assert(l->refs);l->refs--;return true;
}
static bool nvmf_urma_qpair_destroy_endpoints(struct nvmf_urma_qpair *q) {
 assert(locked);destroy_calls++;ticks+=destroy_delay;return destroy_ok;
}
static bool nvmf_urma_qpair_drained(struct nvmf_urma_qpair *q) { return !q->lifetime.refs; }
/* REAL_FUNCTIONS */
int main(void) {
 struct nvmf_urma_recv_probe state={0};
 struct nvmf_urma_poll_group group={.recv_probes=&state,.worker_index=2};
 struct spdk_urma_jfc_poll_timing t={.start_tick=10,.end_tick=11};
 nvmf_urma_record_recv_poll(&group,0,&t,0); assert(!records);
 /* An empty successful poll is distinct from 2 ms of lock-busy attempts. */
 t=(struct spdk_urma_jfc_poll_timing){.start_tick=20,.end_tick=21,.busy=true};
 nvmf_urma_record_recv_poll(&group,0,&t,0);
 t.start_tick=25;t.end_tick=26;nvmf_urma_record_recv_poll(&group,0,&t,0);
 t=(struct spdk_urma_jfc_poll_timing){.start_tick=2020,.end_tick=2021};
 nvmf_urma_record_recv_poll(&group,0,&t,8);
 assert(records==1 && value("busy_start_tick")==20 && value("busy_attempts")==2);
 assert(value("busy_end")==1 && value("count")==8 && value("recv_jfc")==0);
 assert(state.busy_start_tick==0 && state.busy_attempts==0);
 /* No polling for 3 ms, then a quick empty poll: report gap, not a slow SDK call. */
 t.start_tick=5021;t.end_tick=5022;nvmf_urma_record_recv_poll(&group,0,&t,0);
 assert(records==2 && value("gap")==1 && value("slow")==0 && value("busy_end")==0);
 assert(value("previous_end_tick")==2021);
 t.start_tick=5023;t.end_tick=6023;nvmf_urma_record_recv_poll(&group,0,&t,0);
 assert(records==3 && value("gap")==0 && value("slow")==1);
 struct spdk_urma_device dev={.recv_jfc_count=6};
 struct rx_slot slot={.rx_ref={.posted=true}};
 struct nvmf_urma_qpair q={.device=&dev,.capsule_transport=1,
  .capsule_rx_slots=&slot,.capsule_rx_count=1,.lifetime={.refs=1}};
 TAILQ_INIT(&q.working_reqs);
 ticks=10000;wait_delay=1000;destroy_delay=3000;
 assert(nvmf_urma_qpair_quiesce_receives(&q));
 assert(!locked && !slot.rx_ref.posted && !q.lifetime.refs && destroy_calls==1 && poll_count==6);
 assert(records==4 && !strcmp(record_kind,"URMA_RECV_DRAIN"));
 assert(value("begin_tick")==10000 && value("acquired_tick")==11000);
 assert(value("destroy_begin_tick")==11000 && value("destroy_end_tick")==14000);
 assert(value("unlock_begin_tick")==14000 && value("recv_jfc_count")==6);
 /* Failed provider destruction and unrelated framework refs retain RX ownership. */
 slot.rx_ref.posted=true;q.lifetime.refs=1;destroy_ok=false;
 assert(!nvmf_urma_qpair_quiesce_receives(&q));
 assert(!locked && slot.rx_ref.posted && q.lifetime.refs==1 && destroy_calls==2);
 q.lifetime.refs=2;unsigned before=records;
 assert(!nvmf_urma_qpair_quiesce_receives(&q));
 assert(!locked && destroy_calls==2 && records==before+1);
 /* Disabled diagnostics preserve the exact lock/reclaim flow without records. */
 enabled=false;destroy_ok=true;q.lifetime.refs=1;before=records;
 assert(nvmf_urma_qpair_quiesce_receives(&q));
 assert(!locked && records==before && !q.lifetime.refs);
 puts("PASS real receive probe: busy/empty/gap/slow distinction, drain-lock timing, failed destroy and RX lifetime");
}
