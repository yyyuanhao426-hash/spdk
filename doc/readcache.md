# Target host read cache

`readcache` is an optional bdev placed above a single NVMe bdev or a RAID bdev.
It shares cached data and in-flight reads across the bdev's channels. Nothing is
cached unless a readcache bdev is explicitly created and exported.

On `urma_enable_v4`, CLEAN and dirty payloads occupy slots in the target's
registered iobuf pools. A successful cold READ or warm WRITE exchanges the
whole request buffer for an empty slot of the same size class and NUMA pool.
The transport returns the replacement to its PG, servicing ordinary iobuf
waiters. On a hit or coalesced read the transport posts URMA WRITE from the
pinned cached address (including the offset for a contained read). Each
request still obtains a foreground iobuf for fallback. Split bdev requests,
bounce buffers, and callers without the whole-slot contract use normal iovs.
The default backend-complete write policy and the W2 read barrier both apply.

The NoF master checks completion, replica references, pins and lease expiry
before reclaiming metadata. Here the corresponding lifetime is local: LRU or
SLRU selects an idle CLEAN entry and the last DMA reference releases its slot.
An overwrite or clear immediately removes a range from lookup. A reader of
the old range can finish DMA. Dirty writes remain owned through SSD completion.

The shared allocator limits leases to one quarter of each NUMA pool's small
and large slot counts across all namespaces. It also declines admission when
the free ring has at most half that quota. With 1024 large slots of 1 MiB,
at most 256 MiB of large slots can be retained, including dirty and in-flight
references. Cache admission charges full slot capacity plus metadata. A miss
that cannot get a slot goes to the backend. To enable the cache in the
ReadCache Service v2 target, set `NOF_READ_CACHE_MIB` above its default of zero.
The paired MP's 8 MiB submit ceiling is independent of slot ownership.

In `bdev_readcache_get_stats`, `direct_fills` counts cold read slot transfers,
`direct_hits` includes followers served by pinned address, and `direct_warms`
counts write payloads published without copying. Compare their deltas with
read/write fills and hit/coalesced counts over the same workload interval.

## Create and inspect

After creating a base bdev, before exporting it as an NVMe-oF namespace:

```bash
scripts/rpc.py -s /var/tmp/spdk.sock bdev_readcache_create \
  URMA_RAID0 NoFReadCache1 536870912
scripts/rpc.py -s /var/tmp/spdk.sock nvmf_subsystem_add_ns \
  nqn.2026-01.io.spdk:urma-gpu-test NoFReadCache1 -n 1
scripts/rpc.py -s /var/tmp/spdk.sock bdev_readcache_get_stats NoFReadCache1
```

This allocates entries lazily within a 512 MiB budget. `max_io_bytes` defaults to
**auto**: the wrapper derives the ceiling from the base bdev's
`optimal_io_boundary` (RAID strip) with an 8 MiB floor, so an unsplit object or
a strip-sized child is cacheable without a hand-matched env var. In the current
rank/recall deployment an 8 MiB GET arrives as ~8 strip-sized 1 MiB READ
children; the old 256 KiB default bypassed every one of them. Set
`--max-io-bytes` explicitly only for a controlled comparison. A ready or
loading entry may also satisfy a fully contained subrange. The module does not
stitch several entries into one hit or expand a backend read.
Add `--populate-on-write` only when measuring write-warmed caching separately.
This option alone does not enable early write acknowledgement.

Real NVMf READ commands carry NLB in CDW12 bits 15:0, and this fork does not
store CDW12/CDW13 on READ `bdev_io` objects at all (they are recycled mempool
contents). The wrapper therefore decides cache admission from the fields the
bdev layer really sets for reads: non-host memory domains, accel sequences and
metadata buffers bypass, while ordinary host-buffer reads are cacheable. It
never forwards the stale CDW12/CDW13 to the base device. Cached data stays
coherent because every mutating command invalidates overlapping entries before
it reaches the backend.

The base bdev is claimed exclusively. Create the wrapper before exporting the
namespace; do not retain a separately writable export of the underlying device.
To delete, first detach its consumers/remove its namespace, then use
`bdev_readcache_delete NoFReadCache1`. Deletion does not switch an existing
namespace back to the base device. Restart without the cache to restore baseline.

## NoF takeover script

The existing `target_nvme_takeover.sh` honors:

| Variable | Default | Meaning |
|---|---:|---|
| `NOF_READ_CACHE_MIB` | `0` | Off; positive value is one target's cache budget in MiB |
| `NOF_READ_CACHE_MAX_IO_KIB` | `0` | `0` derives the request ceiling from the base bdev split boundary; `4..65536` sets it in KiB |
| `NOF_READ_CACHE_ENABLED` | `1` | `0` creates an explicitly bypassed wrapper when MIB is positive |
| `NOF_READ_CACHE_POPULATE_ON_WRITE` | `0` | `1`: warm after successful, non-conflicting backend WRITE |
| `NOF_READ_CACHE_POLICY` | `lru` | `slru` enables segmented LRU (see below) |
| `NOF_READ_CACHE_PROTECTED_PCT` | `50` | SLRU protected segment as a percentage of capacity (0..100) |

Use these as additional environment variables with your existing, reviewed
takeover invocation. The script wraps the base as `NoFReadCache1` and exports the
wrapper. It accepts caching only for a single namespace: one real SSD or a RAID
aggregate. Null mode and multiple independent namespaces are rejected when
caching is enabled. With the default `0`, RPC export commands remain unchanged.

Rebuild SPDK and the runtime image to include the new bdev library, RPC handler,
CLI and takeover script. Kubernetes configuration must pass these variables to
the target container; setting them only in an MP client does not enable caching.
No workload JSON or Mooncake C++ change is required. Budget hugepages for the configured iobuf pools. Entry metadata and the
scheduler use ordinary memory.

## Counters and limits

- `read_requests` and `read_bytes`: all reads received by the wrapper after buffer acquisition, including external/accel/special-flag bypasses. Buffer acquisition failures are separately reflected in `io_errors`.
- `hits`: ready entries; `coalesced`: followers of a loading entry;
  `miss_leaders`: reads elected to issue a backend request.
- `bypasses`: oversize requests, active overlapping mutations, allocation failure
  or a full pinned budget. Bypass is a normal backend request, not an I/O failure.
- `read_fills`, `write_fills`, `fill_errors`, `invalidations`, `evictions` expose
  admission and invalidation behavior.
- `promotions`, `demotions`, `max_waiters`, `inflight_bytes`, `protected_bytes`,
  `protected_entries`, `probation_entries`, `read_size_hist` expose the SLRU
  split, in-flight merge depth and observed request-size distribution.
- `eviction_policy`, `protected_pct` report the active policy; they are
  preserved across `reset_stats`.
- `allocated_bytes` includes the fixed cache/index, entries and retained data,
  including invalidated entries pinned by readers. `peak_bytes` is the high-water mark since the last stats reset and may exceed the current capacity after a successful shrink. Live `allocated_bytes` stays within `capacity_bytes`. These are requested live allocation sizes, not total process
  RSS: libc allocator metadata, fragmentation and retained arenas are additional.

Use `stats_epoch` and `generation` to detect resets and configuration/clear boundaries. Compare counter deltas around each run, and use the base NVMe/RAID iostat for
physical read reduction. A wrapper's read I/O count still includes cache hits;
it must not be interpreted as SSD read IOPS.

WRITE, UNMAP, WRITE_ZEROES, RESET and resize invalidate overlapping data before
new reads can hit it. A loading read invalidated by a write cannot later
republish its old data. New reads during overlapping mutations bypass both ready
and loading entries. Overlapping writes are never warmed, because completion
order does not establish the final media value. In the default write policy,
FLUSH is forwarded unchanged. W2 adds ordering before this path.

Only host buffers, metadata-free conventional bdevs and READ/WRITE/UNMAP/
WRITE_ZEROES/FLUSH/RESET are supported. COPY, fused compare/write, ZCOPY, ABORT
and NVMe passthrough are not advertised. A failed merged read fails its
followers; errors are not cached. Completion occurs on each reader's own SPDK
thread. In-flight teardown relies on SPDK channel/I/O draining; a simulated
framework regression is included, but real transport disconnect testing remains
part of deployment validation.

## Eviction policy for one write / ten reads

`--eviction-policy` (also `bdev_readcache_set_options`) selects `lru` (default)
or `slru`; both are online-switchable, so the same run can be A/B compared
without recreating the bdev. SLRU is segmented LRU: new entries enter a
probation list, and an entry is promoted to the protected list only after a
second lookup. Eviction drains probation first, so one-hit-wonder traffic
(single-reader recall, probe reads, scan/pressure traffic) cannot evict a
range that a fan-out is about to read again. `protected_pct` (0..100, default
50) caps the protected segment; overflow demotes the oldest reclaimable
protected entry. Pinned and loading entries are never demoted or evicted.

For the rank workload a duplicated range is looked up ~10 times within a few
milliseconds, so it is promoted immediately; a range read once never is. Note
that on a *pure* rank target almost all traffic is fan-out, so LRU and SLRU
will be close: the dominant levers are `max_io_bytes`, `populate_on_write` and
capacity covering the fan-out window. SLRU matters mainly when rank shares a
target with single-reader traffic or under cluster pressure. `promotions`,
`demotions`, `protected_bytes`, `protected_entries` and `probation_entries`
expose the split.

## In-flight reads and parallel fills

Every cold miss installs a `loading` entry pinned by its leader. Later reads of
a fully contained range attach to that entry's waiter list instead of issuing
another backend read; each waiter completes on its own SPDK thread poller. A
failed fill wakes all waiters with failure and unpublishes the entry. This is
the "one client reads the SSD, the others wait and then read the cache" mode.

Ranges that differ do **not** share a loading entry: each becomes its own
leader and its own backend read. In the v4 rank scenario one 8 MiB GET is split
into ~8 ascending 1 MiB READ children that are all in flight on a qpair, and
ten readers produce ~80 reads of those same eight ranges. The cache therefore
creates eight distinct loading entries concurrently (eight parallel SSD reads,
not one), with the other readers coalescing onto each one; the next cold GET
hits the ready entries. This is the "no-wait, alternating" mode, and it needs
no extra scheduler: the loading-entry table already is the in-flight state
table. `loading_entries`, `inflight_bytes`, `max_waiters`, `coalesced` and
`miss_leaders` show how much was merged.

## Choosing the cache size

`capacity_bytes` is adjustable online (`bdev_readcache_set_options
--capacity-bytes ...`); shrinking below pinned allocations returns `EBUSY` with
the old value preserved. In the deployed workflow the size is set per run from
the Services WebUI: `NOF_READ_CACHE_MIB` is a `service.json` variable of the
rank and recall services, so change it on the service's variable form (or pass
a task override) before starting rank+recall, then run the mp-yh client. One
run per size (e.g. 0 / 64 / 128 / 256 / 512 / 1024 MiB) gives the size/hit
curve; no standalone sweep script is needed. Keep QPS, object size, strip,
disk count and policy fixed across runs, and do not mix batches across a
restart, clear or stats reset.

`read_size_hist[i]` counts reads of length <= 4 KiB << i (last bucket is the
overflow), which confirms the real NVMe request sizes before trusting a
hit-rate curve. `accounted_read_avoidance = (hit_bytes + coalesced_bytes) /
read_bytes` and `physical_read_ratio = (miss_bytes + bypass_bytes) /
read_bytes` are the cache-level measures; always compare them against the base
NVMe/RAID iostat, because a wrapper's read I/O count includes hits.

## Online control and measurement

```bash
scripts/rpc.py bdev_readcache_set_options NoFReadCache1 --no-enabled --clear
scripts/rpc.py bdev_readcache_set_options NoFReadCache1 --enabled --clear --reset-stats
scripts/rpc.py bdev_readcache_set_options NoFReadCache1 --populate-on-write
scripts/rpc.py bdev_readcache_set_options NoFReadCache1 --capacity-bytes 268435456
scripts/rpc.py bdev_readcache_set_options NoFReadCache1 --eviction-policy slru --protected-pct 50
```

All options in one request are validated before applying changes. Shrinking below
pinned allocations returns EBUSY, with the old options preserved. Clearing and
disabling unpublish old entries; existing readers keep their references, and
pre-clear writes cannot warm the new generation. Disable does not detach the
wrapper or bypass SSD writes. Reset statistics after stopping a test and take a
new before snapshot; in-flight completions can otherwise cross the reset epoch.

The module reports byte counters, per-reason bypass counters, pinned/ready/loading
gauges and logical `io_errors`, including failed merged readers. A small 1 ms
owner-thread cleanup poller is reserved at create time so asynchronous destruction
can close the descriptor on its owner without allocating a message during
teardown. The bdev delete completion is delivered only after channels drain.

Kubernetes Service parameters, MP v2 snapshots and the read-only experiment tool
are documented in `~/GDR/mooncake-logs/6.mooncake-vesegment/k8s_deploy/Bare_Nof_Without_Vsegment/READCACHE_V3_VALIDATION.md`.

## Local regression

```bash
python3 test/readcache/run.py
python3 test/readcache/run.py --sanitize
make -C module/bdev/readcache -j2
```

Tests use the production core and bdev adapter with a controlled local backend;
they do not access disks or remote nodes. RPC handlers additionally use the actual SPDK JSON parser, decoder and writer, with only the framework and response envelope mocked. They cover ten-way fanout, actual byte
comparisons, late stale completions, overlapping writes, budget exhaustion,
allocation failure, failed reads, resource-wait retry, mutations, lifecycle and
20,000 seeded read/overwrite operations. Full target/image compilation and real
SSD/URMA P99 measurements are separate validation steps.

## W2: volatile early ACK with read barriers

W2 targets the rank workload's one write followed by ten or more readers. It
takes ownership of an eligible URMA WRITE slot before acknowledging the write.
Other callers copy the payload once into an owned iobuf. A channel poller
submits that slot to the base bdev. After backend success it can publish the
same slot into CLEAN, including when ordinary write warming is disabled.

```bash
scripts/rpc.py bdev_readcache_create URMA_RAID0 NoFReadCache1 536870912 \
  --write-ack-policy volatile_early_ack_wait_read \
  --dirty-capacity-bytes 67108864 --max-pending-writes 1024 \
  --max-dirty-age-us 1000000
```

These are starting budgets, not measured recommendations. For takeover, pass:

```bash
NOF_READ_CACHE_MIB=512
NOF_WRITE_ACK_POLICY=volatile_early_ack_wait_read
NOF_DIRTY_MIB=64
NOF_MAX_PENDING_WRITES=1024
NOF_MAX_DIRTY_AGE_US=1000000
```

The write policy and dirty limits are immutable until device recreation. The
default is `backend_complete`, with no dirty allocation. Service v3 rank/recall
wiring is captured in [the deployment patch](readcache_service_v3_writeback.patch).
The Service variables, `start.sh` export/validation/envsubst, target Pod env, and
old-image check must all be updated together. The patch defaults to synchronous
writes. MP workload JSON, QPS, object size and SSD count do not change.

All reads enter a shared range queue before acquiring buffers or consulting
CLEAN cache. This includes disabled-cache, oversize, flagged and external-memory
reads. A read waits for every earlier overlapping mutation and reserves its
range until its data is copied/read into the original request buffer. Younger
overlapping writes wait for that read; disjoint operations may run concurrently.
Consequently a stream of later writes cannot extend a read's dependency set.
For cacheable ranges, concurrent cold readers still share one backend fill.

FUA and other flagged writes use synchronous completion, preserving flags and
backend status. In this fork, the NVMe bdev maps directive bits but does not map
the incoming CDW12 FUA bit into its hardware write flags; RAID may drop it too.
W2 therefore follows a successful FUA write with a real base Flush and holds the
mutation/range reservation until Flush succeeds, including resource retries.
Failed Flush fails that FUA request. Ordinary writes ignore CDW12's low 16 NLB
bits for admission, since NVMf passes the full command word for multi-block writes.
Flush and Reset reserve the entire namespace, including earlier
accepted writes still waiting in software; later operations wait until the
barrier completes. UNMAP and WRITE_ZEROES use range ordering. W2 advertises bdev
write cache even if the base does not: NVMf derives VWC from this property. This
fork's existing Set Features handler rejects WCE=0 as Feature Not Changeable.
Ordinary backend completion does not promise power-loss durability.

Dirty quota charges a full iobuf slot and per-operation metadata before ACK.
CLEAN and dirty allocations share the target iobuf lease limit. At the hard byte/slot limit, after reaching
the 90% watermark (resuming at 70%), or while an accepted write exceeds the age
limit, new eligible writes fall back to ordered synchronous completion. Allocation
failure has the same fallback. Age pressure never frees or cancels an ACKed write.
If the backend stops making progress, operations remain pending and visible;
the module does not free active DMA or invent a successful timeout.

Any background write failure latches **the entire wrapper** as poisoned. Queued
ACKed operations fail and release their payloads with explicit failed counters;
inflight operations retain their DMA until the backend callback. Waiting and new
reads fail instead of reading old SSD contents; subsequent writes and Flush also
fail. Strict mutation failures, base removal and resize poison W2 too. CLEAN
clear/disable/resize and stats reset cannot erase this latch or the writeback
counters. Recovery requires stopping the batch, invalidating its upper-layer
segment/locations, and recreating the wrapper for a new batch. Automatic segment
recovery after a target crash is not implemented. Never re-advertise the old SSD
contents as the previously ACKed data after a crash.

`bdev_readcache_get_stats` adds `write_ack_policy`, `read_commit_level` and a
`writeback` object. Its counters last for the bdev lifetime, independently of
CLEAN `stats_epoch`; their unit is one accepted bdev request, not one 8 MiB object:

```text
accepted = committed + failed + pending
accepted_bytes = committed_bytes + failed_bytes + pending_bytes
```

`allocated_bytes`, `peak_bytes`, pending byte/count peaks, `oldest_age_us`,
`backpressure`, `read_waits`, summed `read_wait_us`, summed `commit_latency_us` and
`max_commit_latency_us` expose pressure and delays. Commit latency is measured
from range admission through background completion processing, including queue
and cache-publication costs; it is not a transport ACK timestamp or a P99.
Both successful and failed background outcomes contribute to latency counters.
Synchronous fallback writes are absent from accepted/committed counters and remain
visible through normal bdev iostat and `io_errors`. A delete retains the base
claim, descriptor and independent channel references until background work drains.
`active_operations` includes foreground reads, synchronous fallback writes, FUA
and namespace barriers as well as background writes; a drained endpoint has zero.

Use MP v3's `readcache_experiment.py snapshot` before starting writers
and after stopping writers/readers and draining the target. Validate those local
snapshot files with:

```bash
python3 scripts/readcache_writeback_check.py before.json after.json
```

The checker rejects undrained endpoints, asynchronous errors, counter mismatch,
budget violations, target/bdev replacement and windows without early-ACK activity.
MP v3 comparison measures CLEAN read avoidance; add `--writeback` to also
validate W2 drain and accounting using its bundled checker. Neither checker
proves object contents, per-object commit, actual network ACK timing, or end-to-end
performance. Compare R0/R1/W2 using version-varying payloads and full verification,
then measure writer-to-all-selected-readers latency. Keep the original official
JSON as a baseline: `verify_level=size` cannot detect stale contents.

Local W2 regression covers ten and 64 readers, request/buffer destruction after
ACK, multi-range and partial-overlap ordering, ten OS threads/10,000 reservations,
strict FUA, queued Flush, UNMAP/zeroes/Reset, all read bypasses, resource retries,
DMA/slot/age backpressure, fail-closed errors and asynchronous teardown/removal.
It uses a simulated backend. Real NVMe DMA, URMA disconnects, target termination,
crash generation isolation, object verification and performance remain deployment
acceptance work.

## Sampled R0 profiling and measurement windows

`bdev_readcache_get_stats` now includes an additive `profiling` object (schema 1).
Each channel independently samples approximately one in 1024 synchronous core
calls using a PRNG, avoiding aliasing with repeated acquire/fill/release patterns.
Unsampled calls do not read a clock or update shared profiling counters. Samples
use monotonic wall nanoseconds, so descheduling and mutex waits are included;
these durations are not CPU execution time. There is no per-request logging.

Stages are `lock_wait`, `lock_hold`, `lookup`, `mutation_scan`, `invalidate`,
`allocate`, `evict`, `free`, `fill_copy`, `hit_copy`, and `warm_copy`. Every stage
reports `samples`, `total_ns`, `max_ns`, `units`, and a 16-bin histogram. Histogram
bucket i covers durations <= 1024 ns << i; the last bucket is overflow (>16.78 ms).
Units are sampled requested bytes for allocation/free/copies, examined entries
for lookup/mutation/invalidation scans, reclaimed entries for eviction, and zero
for locks. Byte counts on failed copies/allocations are requested, not successful
bytes. `hit_copy` includes coalesced-reader copies too. `allocate` measures entry
and payload allocation, excluding preceding eviction; `free` measures allocator
calls. Lookup excludes LRU promotion/touch; these still contribute to lock hold.

Stages overlap: lock hold includes locked work, eviction includes free, and
invalidation can include free. Do not sum stage totals into an I/O latency or
interpret sampled histogram quantiles as application P99. They compare sampled
stage averages/tails. `max_ns` is a bdev-lifetime sampled maximum; subtracting two
maxima does not produce a window maximum. Window histogram/counter deltas do.

Profiling is accumulated for the bdev lifetime independently of CLEAN
`reset_stats`; retiring a channel merges its counters instead of losing them.
RPC snapshots can observe concurrent atomic counter updates; take quiesced
endpoints for exact histogram accounting. The small fixed profiling state and
per-channel counters are diagnostic overhead outside the CLEAN quota, preserving
its original admission/eviction budget. Account for this additional process
memory separately. No dirty budget, write policy or cache algorithm is changed.

The ReadCache MP workflow automatically captures RPC-only endpoints before its
parallel start barrier and after all benchmark processes exit, before checking
reader failures or removing keys. Under each scenario log directory it writes
`target_windows/<size>/before.json`, `after.json`, raw endpoint files and
`compare.json`. Reports contain cache byte deltas, profiling sample/histogram
deltas, CPU throttling deltas and reactor/thread busy fractions for this window.
They reject changed identities, CLEAN epochs/configuration, decreasing counters,
collection errors and endpoints whose processes did not all exit. They do not
replace the benchmark's reader verification/success checks. Capture is sequential,
with UTC collection bounds in each endpoint; it is not a simultaneous cluster
snapshot. No target counters are reset by collection. The existing end-of-run
`target_logs` remains available separately.

Rebuild the target runtime image to expose `profiling`. Keep the 512 MiB R0
parameters, CPU/memory limits, QPS and workload fixed for the next measurement;
Service variables need no change. Old targets still yield cache/CPU windows, but
reports mark profiling as unavailable. Keep Windows output paths short.
