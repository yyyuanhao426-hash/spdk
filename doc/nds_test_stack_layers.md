# NDS/NDR 测试栈分层示意：Mooncake / 裸 SPDK / 裸 URMA

> 2026-12-29。用于说明“经过 Mooncake”“裸 SPDK”“裸 URMA”三层测试的区别与对应关系。

## 一、三层软件栈

```
读请求从哪来 → 走的软件层 → 硬件
┌──────────────────────────────────────────────────────────────────┐
│ ① 经过 Mooncake（GDR/GDS 项目的 a/b/c/d 测试，278~443µs@4MB）     │
│   stress_cluster_bench → Mooncake client（查 master 元数据、按     │
│   key 定位、切 128KiB chunk / 1MiB slice、重试、统计）→ Mooncake   │
│   的 NoF/UB transport → SPDK/URMA → SSD/内存 → GPU                │
├──────────────────────────────────────────────────────────────────┤
│ ② 裸 SPDK（我们的 NDS；GDR 旧项目的"裸 SPDK 基线"）                │
│   urma_perf（发一条 NVMe READ）→ SPDK nvme_urma initiator →      │
│   URMA → node3 的 nvmf_tgt（收 capsule、读盘、推数据）→ HBM       │
│   没有 Mooncake：没有 key、没有查表、没有切片拼装                   │
├──────────────────────────────────────────────────────────────────┤
│ ③ 裸 URMA（我们的 NDR 探针；GDR 的 urma_perftest peermem）         │
│   探针直接调 liburma：对端内存 → 本地内存 的单边 RDMA READ        │
│   连 SPDK/NVMe/盘都没有                                           │
└──────────────────────────────────────────────────────────────────┘
```

- **经过 Mooncake**：一次读包含 Mooncake 层的查表、分片（128KiB/1MiB）、调度、NoF/UB transport 等全部开销；
  `MC_SLICE_SIZE` / `MC_NOF_*` 都是这一层的参数。
- **裸 SPDK**：node3 跑 SPDK `nvmf_tgt`（NVMe-oF target，暴露 `/dev/nvme0n1`），node5 跑 SPDK
  `urma_perf`（NVMe/URMA 性能工具，`-M npu` 直接把数据读进 HBM）；一条命令要多大就是多大，没有 key/查表/切片。
- **裸 URMA**：自写探针直接调 `liburma`，只测 URMA 库 + 内核驱动 + 硬件链路本身的时延。

## 二、NDR 探针（裸 URMA）工作流程

```
server（node3）                                client（node5）
────────────────────────                       ────────────────────────────
malloc 一块 DRAM（N×4MB 数据集）               aclrtMalloc 一块 HBM 接收缓冲
urma_register_seg(这块DRAM)                     urma_register_seg(这块HBM)  ← 走 peer-memory 桥
得到一个“段”坐标：                             urma_import_seg(server 的段)  ← 从 TCP 拿到 server 的段信息
  {eid, va, len, token_id}                      urma_import_jetty(server 的 jetty)
把坐标通过 TCP 发给 client ──────────────►      创建 jetty / JFC
                                               循环每笔 I/O：
                                                 urma_post_jetty_send_wr(
                                                   op = READ,
                                                   远端地址 = server 段基址 + key×4MB,
                                                   本地地址 = HBM buffer,
                                                   len = 4MB)
                                                 轮询 JFC 等完成 → 记录 clock_gettime 差值
                                              最后打印 avg/p50/p90/p99/p99.9/p99.99
```

## 三、场景对应关系（GDR 场景 ↔ 我们的对应物）

| GDR 场景 | 我们的对应物 | 层 |
|---|---|---|
| a：远端内存 → HBM 直读 | NDR 探针（node3 DRAM → node5 HBM） | 裸 URMA |
| b：staging（内存 → host → HBM） | NDR 探针 + H2D copy（待补） | 裸 URMA + copy |
| c：SSD → HBM 直写 | NDS（SPDK `urma_perf -M npu` + `nvmf_tgt`） | 裸 SPDK |
| d：SSD → host → HBM | NDS `-M npu-staged` | 裸 SPDK |

> 注：GDR 的 a/b/c/d 表是 Mooncake 应用栈的数字（4MB 1/1 顺序：a 278 / b 384 / c 353 / d 443 µs），
> 只有和我们同层的裸数据才能直接对比：GDR 旧裸 SPDK 4MB b1T1 约 168~213µs；NDR 裸 URMA 4MB 1/1
> 实测 avg 85.6µs（≈49GB/s ≈ 400G 线速 98%）。
