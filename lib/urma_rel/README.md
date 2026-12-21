# urma_rel: SPDK C bridge to ub_reliability::Device

`lib/urma_rel` is a thin C interface over the standalone
`mooncake::ub_reliability::Device` (URMA RM) used by the NVMe/URMA transport
when `CONFIG_URMA_RELIABILITY=y`.

## Build

Build `ub_reliability_device` and `ub_reliability_core` from the Mooncake
`ubfault_dev` branch (or install them under a prefix), then configure SPDK:

```sh
./configure --with-urma=/path/to/umdk \
    --with-urma-reliability=/path/to/ub_reliability_prefix
```

The directory must provide `include/ub_reliability/device.h` (source-tree
layouts `ub-reliability/include` and `ub-reliability-core/include` are also
accepted) and `libub_reliability_device.a` / `libub_reliability_portable.a`
in `lib` or `lib64`.

## Runtime options

Target (JSON transport options; environment equivalents are parsed by
`spdk_urma_opts_init`):

```json
{
  "trans_mode": "RM",
  "capsule_transport": "tcp",
  "reliability_enable": true,
  "reliability_send_jettys": 6,
  "reliability_probe": true,
  "reliability_send_timeout_ms": 5000
}
```

Initiator (environment, no transport_specific JSON):

```sh
SPDK_URMA_TRANS_MODE=RM
SPDK_URMA_CAPSULE_TRANSPORT=tcp
SPDK_URMA_RELIABILITY_ENABLE=1
SPDK_URMA_RELIABILITY_SEND_JETTYS=6
SPDK_URMA_RELIABILITY_PROBE=1
SPDK_URMA_RELIABILITY_SEND_TIMEOUT_MS=5000
```

`SPDK_URMA_RELIABILITY_DEVS` accepts a comma-separated device list; the v5
implementation validates and operates a single physical rail per qpair
(multi-rail routing can be layered on the same wrapper/API).

## Scope implemented on urma_enable_v5

- Wire version 8: v7 HELLO layout is preserved and an optional reliability
  endpoint block (incarnation, path id, epochs, provider rjetty context,
  probe area) is appended. Native peers continue to use v7.
- One `ub_reliability::Device` per qpair on both initiator and target.
  Target owns a send pool and publishes only slot 0; initiator owns the
  advertised endpoint and probe area.
- Target data READ/WRITE goes through `Device::postJettySendWr`; completions
  are drained by `Device::pollJfc` from the qpair owner thread and delivered
  through the existing NVMe phase machine. `ureq->cqe` remains the cookie.
- `EAGAIN` from the pool/quota is queued per qpair and retried on the poll
  group; ambiguous completions (`unknown=true`) never report success and are
  quarantined for drain.
- Per-qpair local/remote segment caches avoid provider register/import on the
  steady-state path.
- Teardown calls `beginStop`/`close`; deferred segment releases retry on
  `EBUSY` until the Device reports drained.

Not in this first cut: URMA capsule through Device (capsule stays TCP),
multi-rail routing/failover, ordered connection migration, `has_drv_ext`
NUMA affinity WRs, and a `drained` provider-proof callback (ambiguous
operations retain Device ownership until the provider flush proof is wired).
