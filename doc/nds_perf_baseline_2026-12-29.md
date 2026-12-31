# NDS / NDR 性能基线汇总（2026-12-29）

> 用途：集中记录截至 2026-12-29 测得的全部关键性能数据、口径、对照边界与未决项。
> 原始批次回执/指令见 `doc/agents/nds_company_validation_task.md`；完整排查过程见 `doc/nds_p2p_kernel_notes.md`；
> 长尾修复专文见 `doc/nds_long_tail_fix_2026-12-29.md`；三层软件栈图见 `doc/nds_test_stack_layers.md`。

## 0. 一句话结论

- **NDR（裸 URMA，4MB 1/1）**：
  - HBM 直连（P3-48）：seq avg **85.635µs** / rand avg **85.969µs**（p99.99 92.8 / 93.3µs）≈ 400G 线速 98%；
  - host 目的（P3-55）：seq **97.890** / rand **97.894µs**（比 HBM 直连 +~12µs/+14%）；
  - staged（P3-55）：读 97.6~98.1µs + aclrtMemcpy H2D 4MB copy 457~1480µs（波动大）→ total 555~1578µs。
- **NDS（裸 SPDK，4MB 1/1）**：avg **1168.6µs**，其中单盘 SSD 裸读就 **912.6µs**，软件+线仅 **+256µs（+28%）**；8MB 同理 1324.9 → 1687（+362µs）。
- **与 GDR 旧“裸 SPDK 4MB 213/168.7µs”不可直比**：168.7µs≈24.8GB/s 只能是 5 盘 RAID0+strip128 口径（HANDOVER E3-BO）；我们 node3 是单盘 `/dev/nvme0n1`。
- **NDS 小/中 IO（4KB~128KB）软件开销几乎固定 ~+68~80µs**（P3-54 同配置：4KB 90.290 / 64KB 89.188 / 128KB 103.426µs；target 内 22/28/39µs，client−target ~61~68µs）。

## 1. 测试环境与固定口径

### 1.1 机器与角色
| 节点 | 角色 | 关键配置 |
|---|---|---|
| node3 | NDS target / NDR server（数据源） | 308 核、4 NUMA（每节点 ~567GiB，总 2261GiB）；`/dev/nvme0n1` 单盘（S.M.A.R.T. 健康：critical_warning 0、37–42°C、media_errors 0、percentage_used 0%）；`udmac0d1e2` 在 **NUMA node1**（distance node0/1=15、node2/3=15、跨组=20） |
| node5 | NDS initiator / NDR client（目的端） | Ascend 950PR（PCIe 5.0 x16，lspci 32GT/s x16，理论单向 63GB/s）；HBM 经 `udma.ko`+`udma_npu_bridge.ko` peer-memory 直通；`udmac0d1e2` eid_index=6 |

### 1.2 固定约定
- **target 启动**：`-m [17,49]`（0% busy 且核号 <128；DPDK `RTE_MAX_LCORE=128`）；无 `SPDK_URMA_TRACE`；
  `p308_tgt.json`（aio0=/dev/nvme0n1、block 512、eid 6、listener 141.61.84.149:4420、subnqn `nqn.2026-01.io.spdk:urma-gpu-test`）。
- **4MB/8MB NDS 的 target 额外要求（P3-50/51）**：
  - `p308_tgt.json` 的 `nvmf_create_transport` URMA 项加 `"max_io_size": 8388608`（P3-50 改，备份 `p308_tgt.json.p349bak` md5 `4d9b9d0d…`，新 md5 `f6a275d2…`）；
  - 必须用 startup RPC 流程起 target（`target_nvme_takeover.sh` 同款）：
    `nvmf_tgt -m [17,49] -r /tmp/p308_rpc.sock --wait-for-rpc` →
    `iobuf_set_options --small-pool-count 8192 --small-bufsize 8192 --large-pool-count 1024 --large-bufsize 8388608` →
    `framework_start_init` → `load_config -j run/p308_tgt.json`
    （原因：`nvmf_urma_post_data` 要求 `iovcnt==1`（lib/nvmf/urma.c:1515），iobuf 默认 large_bufsize=132KiB（lib/thread/iobuf.c:24）会把 >132KiB 拆多 iov → `-ENOTSUP`；`iobuf_set_options` 仅 STARTUP 可调）。
- **initiator 环境**：`SPDK_URMA_EID_INDEX=6`、`SPDK_URMA_DEV_NAME=udmac0d1e2`、`LD_LIBRARY_PATH=/root/nds_work/deps/usr/lib64`、`source /etc/profile.d/ascend_cann.sh`；**4MB/8MB 必须带 `SPDK_URMA_MAX_IO_SIZE=8388608`**（client 默认 131072 且被 `min(本地,远端MDTS)` 压制）。
- **测试二进制**：`./build/examples/urma_perf`（node5，非 .../urma_perf/urma_perf）；NDR 探针 `p346_ndr_keys_probe`（自写，裸 liburma）；裸盘 `p339_disk_probe`（自写 O_DIRECT 只读）。
- **口径**：1/1 = `-T 1 -b 1`；正式数据 `-t 10` 或 60s（`-t 1` 短跑明显偏高，禁用）；只报时延，不报带宽/IOPS；
  多轮汇总按 GDR 口径：**avg=各轮均值，P50/P90/P99/P99.9/P99.99=各轮中位数，不记 min/max**。
- **汇报纪律**：只列时延字段（µs）；**node3 与 node5 均为本项目独占（用户 2026-12-31 口径）**：干扰进程先记录 PID/cmdline 再停；可调系统项但记录原值可回退；不卸基础驱动模块、不重启机器；node5 直通态保持。

## 2. 三层软件栈与 GDR 场景对应

| 层 | 栈 | 本侧工具 | GDR/GDS 类比 | 4MB 1/1 现状 |
|---|---|---|---|---|
| ① 裸 URMA | 用户态直接调 liburma，单边 READ，无 SPDK/盘 | `p346_ndr_keys_probe` | GDR 场景 a（远端内存→HBM）/ `urma_perftest --gpu-mode=peermem` | ✅ 85.6µs（=400G 线速 98%） |
| ② 裸 SPDK | `urma_perf`(NVMe/URMA initiator) + `nvmf_tgt`(SSD→HBM) | NDS 工具链 | GDR 旧“裸 SPDK 基线”（E3-BK/BN/BO，4MB b1T1 213/168.7µs，**5 盘 RAID0**） | 1170µs（单盘，含 SSD 912µs） |
| ③ Mooncake 应用栈 | `stress_cluster_bench` + Mooncake client/NoF/UB transport + key 查表/128KiB chunk/1MiB slice | 未适配 NPU（不经过） | GDR/GDS a/b/c/d 4MB：a 278 / b 384 / c 353 / d 443µs（8MB a 437 / b 633 / c 563 / d 776µs） | 不同层，不可直比 |

## 3. NDR（裸 URMA）数据

### 3.1 小包 4KB / 64KB（node3 DRAM 源 → node5 目的端；single-outstanding；µs，avg/p50/p99/p99.99）

| 目的端（P3-36/37） | 4KB 读 | 64KB 读 |
|---|---|---|
| node5 host DRAM（对照） | 2.893 / 2.890 / 3.290 / 22.969 | 4.188 / 4.170 / 4.630 / 29.399 |
| node5 HBM 1MB | 2.836 / 2.840 / 3.209 / 15.340 | 3.627 / 3.610 / 4.040 / 14.750 |
| node5 HBM 2MB（64KB 切块 entries=32） | 2.398 / 2.400 / 2.590 / 12.889 | 4.096 / 4.090 / 4.310 / 18.419 |
| node5 HBM 16MB（entries=256） | 2.344 / 2.330 / 2.520 / 34.869 | 4.171 / 4.160 / 4.350 / 13.529 |
| node5 HBM 1MB，64KB 回归（4KB 切块） | — | 3.702 / 3.690 / 3.930 / 13.750 |

- urma_perftest host↔host 基线（P3-35）：读 4K avg 2.59 / p99.99 11.81；读 64K 3.91 / 15.09。
- 结论：HBM 目的端与 host DRAM 持平（甚至略低），peer-memory 映射无额外时延代价；小包已在 URMA 地板（2~4µs）。

### 3.2 4MB 1/1 顺序/随机读（GDR `shuffle_seed` 口径，正式定稿 P3-48）

**最终口径（P3-48）**：server 缓冲 = **私有 anon（MAP_PRIVATE|MAP_ANONYMOUS）**；`N/3 = 134,200 keys`（key i ↔ i×4MB），
dataset 562,875,596,800 B = **524.2 GiB**，`numactl --cpunodebind=1 --membind=1` 全落 NUMA node1；
pthread 32 线程填充 fill_sec 6.192s；`shuffle_seed=0` 顺序 / `1` 随机（MT19937-64 + Fisher-Yates）；1/1 单在途；60s/轮，
wrap_count=5/轮；verify=ok（preflight+首末抽样，不计入计时）。

**3 轮汇总（GDR 整合口径：avg=3 轮均值，其余=3 轮中位数；µs）**

| 模式 | avg | P50 | P90 | P99 | P99.9 | P99.99 |
|---|---:|---:|---:|---:|---:|---:|
| 顺序（shuffle_seed=0） | **85.635** | 85.627 | 85.767 | 85.958 | 87.047 | 92.808 |
| 随机（shuffle_seed=1） | **85.969** | 85.797 | 85.948 | 86.188 | 87.128 | 93.297 |

逐轮极值参考：3 轮 seq avg 85.622/85.640/85.642；rand avg 85.807/85.792/86.309；max ≤333µs（seq r2）、≤116µs（rand）。
**≈400G 线速 98%**（4MiB/85.6µs≈49GB/s）。

### 3.3 NDR 4MB 1/1 三条本地目的路线对照（P3-48 / P3-55；GDR 3 轮均值/中位数口径；µs）

| 路线 | 口径/数据源 | seq avg（P50/P99/P99.9/P99.99） | rand avg（P50/P99/P99.9/P99.99） | 备注 |
|---|---|---|---|---|
| HBM 直连（peer-memory） | P3-48：私有 anon，N=134,200（524.2GiB），N1，3 轮×60s | **85.635**（85.627/85.958/87.047/92.808） | **85.969**（85.797/86.188/87.128/93.297） | 400G 线速 98% |
| host DRAM 目的 | P3-55：同上但 `--local-mem host`，N=125,000（488.3GiB），3 轮×60s，wrap 4 | **97.890**（97.908/100.147/103.637/107.407） | **97.894**（98.017/100.187/103.427/106.647） | 比 HBM 直连 +~12µs（+14%），原因未单独验证 |
| staged（读入 host → H2D 到 HBM） | P3-55：`--staged --local-mem host`，N=125,000，6 轮（seq 3 + rand 3）×60s | read 97.59~98.07（稳定）；copy avg 457.2~1479.7（seq 均值 1071.4 / rand 597.3）；total avg 555.1~1577.7（seq 均值 1169.4 / rand 695.2） | 同左 | `aclrtMemcpy` 4MB H2D 轮间波动大（与 iters 反向），原因未验证；p99.99 total 887~2265 |

| **GDR 裸 URMA（host↔host 4MiB，E3-U，2026-10-29，node2/4，`urma_perftest` 4 MiB Q1 J=1）** | — | read **86.34~86.39µs**（45.1 GiB/s）；write 86.07~86.50µs | 同左 | host 内存（非 GPU/HBM）；与 NDR HBM 直连 85.6µs 同量级（≈400G 线速） |
| **GDR 裸 URMA peermem（GPU 显存，E3-CF，2026-11-12，`urma_perftest write_lat_gpu --gpu-mode=peermem`）** | 仅测 **100 KiB**（`-s 102400`，50000 次）：write avg **9.91µs** / median 9.94µs（双向一致、无错） | — | **4MB GPU 裸 URMA 未测**；当时 SPDK peermem 单 IO 上限 ~1MB（E3-CG：8KB~1MB PASS、2MB/4MB FAIL，4MB 靠 Mooncake 128KB chunk） |
口径说明：P3-55 因 node3 他人进程（mooncake_client ≈130GiB）占内存，node1 free 520.5GiB < 524.2GiB 数据集而 OOM，按 #170 补充把 N 缩为 125,000（488.3GiB），仍 `--membind=1` 全落 node1（numa_maps/move_pages 证实）；其余同 P3-48。

**124µs 偏差的归因（P3-46/47）**：
| 组别 | avg（µs） | 说明 |
|---|---:|---|
| shmem（`mmap MAP_SHARED\|ANON`） | 118~140 | P3-46 的 1.54TiB 数据集（64 子进程填充）→ 124µs；同节点 N2 对照 140.031 |
| 私有 anon（`posix_memalign`/`MAP_PRIVATE`） | 85.4~86.0 | 同节点 N2 对照 85.603；P3-48 正式口径 85.6~86.3 |
| shmem local N1 / far N2 | 120.04 / 129.14 | NUMA 次要（+9µs），但主因是内存类型 |
| anon local N1 / far N2（4GiB） | 85.658 / 85.839 | 私有 anon 下 NUMA 影响 <0.2µs |
| anon 4GiB 落远端 N3 | 85.973 | 同上 |
| --hbm-len 4MB vs 64MB | 119.99 vs 119.78 | client HBM 缓冲大小无关 |
| 数据集 4GiB vs 256GiB（shmem） | 119.99 vs 117.56 | 数据集大小无关 |

## 4. NDS（裸 SPDK）数据

### 4.1 长尾修复前后（P3-32 → P3-43，4KB 读 T1 b1）
- 根因：node3 target reactor 线程（默认 `-m 0x3` 落 core0/1）与平台组件共享核被抢占（nonvoluntary ctxt_switches +15k/+24k）；
- 修复：target 启动绑 0% busy 且 <128 的空闲核 **`-m [17,49]`**（P3-42/43）；完整记录见 `doc/nds_long_tail_fix_2026-12-29.md`。
- 效果：读 4KB 1/1 t10 的 p99.99 从 4.1~4.4ms → 273~410µs，max 从 12~187ms → 0.44~1.02ms。

### 4.2 干净基线（P3-43：target `-m [17,49]`、无 trace、旧配置 iobuf 默认 132KiB；1/1；µs）

| 用例（`-M npu`，除注明） | avg | p50 | p99 | p99.9 | p99.99 | max |
|---|---:|---:|---:|---:|---:|---:|
| 4KB t10 第1次 | 92.561 | 78.080 | 345.600 | 368.640 | 409.600 | 436.590 |
| 4KB t10 第2次 | 87.605 | 77.760 | 252.160 | 263.680 | 272.640 | 1015.620 |
| 4KB t30 | 82.276 | 78.080 | 327.680 | 350.720 | 386.560 | 563.180 |
| 64KB t10 | 95.749 | 88.320 | 345.600 | 465.920 | 737.280 | 923.110 |
| `-M cpu` 4KB t10（对照） | 92.286 | 77.760 | 343.040 | 366.080 | 450.560 | 674.710 |
| b8 4KB t10 | 156.842 | 149.760 | 225.280 | 325.120 | 442.880 | **509682.940** |
| b8 64KB t10 | 176.353 | 171.520 | 225.280 | 320.000 | 532.480 | **514212.130** |

### 4.3 大包 4MB / 8MB 1/1（P3-51，新配置 iobuf large=8MiB + max_io_size=8388608 + client env；t10；µs）

| 格 | avg | min | p50 | p99 | p99.9 | p99.99 | max |
|---|---:|---:|---:|---:|---:|---:|---:|
| `-M npu` 4MB（第1次） | 1170.631 | 771.760 | 1136.640 | 1546.240 | 1689.600 | 2119.680 | 2109.880 |
| `-M npu` 4MB（第2次） | 1175.978 | 761.260 | 1141.760 | 1536.000 | 1658.880 | 1720.320 | 1710.120 |
| `-M npu` 8MB | 1686.859 | 1376.220 | 1689.600 | 1894.400 | 1966.080 | 4710.400 | 4703.180 |
| `-M npu-staged` 4MB | 1179.185 | 771.090 | 1141.760 | 1546.240 | 1710.080 | 2007.040 | 2000.510 |
| `-M cpu` 4MB | 1180.016 | 788.310 | 1146.880 | 1536.000 | 1689.600 | 1935.360 | 1930.530 |
| `-M cpu` 8MB | 1712.979 | 1388.420 | 1710.080 | 1914.880 | 1976.320 | 2007.040 | 1997.140 |

（`-M npu-staged` 另有 staged_copy HtoD（post-read）n=6459 avg 367.862µs。）

### 4.3b 小/中 IO 新配置复测（P3-54，同 P3-51 配置：iobuf 8MiB + max_io_size 8388608；t10；1/1；µs）

| io_size | avg | min | p50 | p99 | p99.9 | p99.99 | max | target TOTAL | W9 exec | push | W10 rsp |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 4KB | 90.290 | 72.090 | 78.080 | 343.040 | 360.960 | 409.600 | 480.510 | 22µs | 12.710（57.3%） | 2.160（9.7%） | 7.020（31.7%） |
| 64KB | 89.188 | 81.930 | 88.320 | 108.160 | 250.880 | 264.960 | 3824.720 | 28µs | 18.080（62.5%） | 3.530（12.2%） | 7.000（24.2%） |
| 128KB | 103.426 | 92.670 | 99.200 | 332.800 | 514.560 | 814.080 | 1916.660 | 39µs | 27.530（69.8%） | 4.800（12.2%） | 6.810（17.3%） |

- 全部 Preflight passed、errors=0；与 P3-43 旧配置 4KB（87.6~92.6µs）一致 → 新 iobuf/max_io_size 配置未改变小 IO 结果。
- client−target：4KB ~68µs、64KB ~61µs、128KB ~64µs（固定 ~61~68µs）。
- target 内 W9 随尺寸线性（12.7→27.5µs）；W10 rsp 固定 ~7µs；push 2.2→4.8µs。

### 4.4 target 内部分段（P3-52，4MB npu t10，DUMP_SEC=5；target n=8556，TOTAL avg 913µs）
| 阶段 | 值 |
|---|---:|
| W4p peek→parse | 0.35µs |
| W4a parse capsule | 1.990µs |
| W4b iobuf alloc | 10ns |
| W7 post WR | 0.08µs |
| W9 exec→cpl（SSD 等待） | **820.110µs（89.8%）** |
| push JFC wait（C2H） | **85.550µs（9.4%）**（≈400G 线速） |
| W10 send rsp | 7.470µs（0.8%） |
| import/register | 全 cache hit（8554~8556/8556） |
| 客户端 urma_perf | avg 1168.619 / p50 1136.640 / p99.99 1720.320 |

128KB 同配置（P3-52）：target TOTAL 39µs（W9 27.6=69.5%、W10 6.8=17.1%、push 4.97=12.5%、parse 1.9=4.8%）；
client avg 108.732 / p50 99.200 / p99.99 803.840 / max 1056.210。
（4KB target 分段见 P3-41：W9 avg 59.8 / p50 57.5µs，占 target ~85%，push 2.4、W10 7.7、W4 2.3；per-IO 长尾归因见长尾文档。）

### 4.5 裸盘本底：node3 `/dev/nvme0n1` O_DIRECT 单在途读（p339_disk_probe，errors=0；µs）

| 尺寸 | 时长 | iters | avg | min | p50 | p99 | p99.99 | max | 来源 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| 4KB | 10s | 1,012,970 / 1,021,655 | 9.812 / 9.728 | 9.160 / 9.040 | 9.300 / 9.229 | 17.600 / 16.890 | 68.578 / 68.359 | 6478.104（冷启动首笔）/ 537.806 | P3-39 |
| 4KB | 5s | 486,221 | 10.222 | 9.049 | 9.219 | 57.449 | 69.348 | 628.134 | P3-53 |
| 64KB | 10s | 467,220 | 21.341 | 20.089 | 21.079 | 23.080 | 186.235 | 5924.006 | P3-53 |
| 128KB | 10s | 295,604 | 33.768 | 29.869 | 32.949 | 67.718 | 258.444 | 572.655 | P3-53 |
| 4MB | 10s | 10,958 | 912.572 | 631.893 | 886.476 | 1233.268 | 1409.123 | 1528.059 | P3-52 |
| 8MB | 10s | 7,548 | 1324.920 | 1075.231 | 1325.345 | 1601.008 | 1784.273 | 1837.651 | P3-52 |

### 4.6 “裸盘 vs NDS”软件开销表（NDS 均 `-M npu`，1/1；µs）

| 尺寸 | 裸盘 avg | NDS avg（`-M npu`，新配置） | 软件+线增量 | 倍数 | target TOTAL / client−target | 来源 |
|---|---:|---:|---:|---:|---|---|
| 4KB | 10.222 | 90.290 | +80.07 | 8.8× | 22µs / ~68µs | P3-54 |
| 64KB | 21.341 | 89.188 | +67.85 | 4.2× | 28µs / ~61µs | P3-54 |
| 128KB | 33.768 | 103.426 | +69.66 | 3.1× | 39µs / ~64µs | P3-52/54 |
| 4MB | 912.572 | 1168.619 | **+256.0（+28%）** | 1.28× | 913µs / ~256µs | P3-51/52 |
| 8MB | 1324.920 | 1686.859 | **+362.0（+27%）** | 1.27× | — / ~362µs | P3-51 |

（P3-43 旧配置参考：4KB 87.6~92.6、64KB 95.7、`-M cpu` 4KB 92.3µs；与 P3-54 新配置 4KB 90.290 一致。）

解读：4MB/8MB 时 SSD 单笔服务时间占 78%（target 内 W9 89.8%），URMA C2H 已 400G 线速；
小 IO 时软件固定开销 ~75~80µs 是大头（其中 target bdev_aio 等待 ~58µs vs 裸盘 10µs；其余在客户端/线）。

## 5. 与 GDR/GDS 的对照边界（必须说明）

- **GDR/GDS 应用栈层（Mooncake，4MB/8MB，1/1，avg µs，S/R）**：a 278.07/279.64（8MB 436.80/440.40）、
  b 383.90/382.99（633.05/637.28）、c 352.86/524.75（562.61/702.29）、d 442.73/669.27（775.52/964.01）。
  → 包含 Mooncake 元数据/切片/NoF 等开销；我们未接入 Mooncake，不可直比绝对数。
- **GDR 旧“裸 SPDK”层（同一支 `urma_perf`+`nvmf_tgt`，4MB b1T1 -M cpu）**：avg 213.26µs（旧盘组）/ 168.7µs（5 盘全 N0+strip128，HANDOVER E3-BK/BN/BO）。
  → 168.7µs≈24.8GB/s 只能是多盘 RAID0 口径；node3 单盘裸读 4MB 本身 912.6µs，绝对数不可比；只能比软件增量或同盘配置。
- **待向 GDR dev agent 索取（同层裸 GPU 数据）**：旧项目 E3-CF/CG 的 `urma_perftest --gpu-mode=peermem` 4MB/8MB/4KB/64KB read/write_lat 与版本；
  4MB/8MB 顺序/随机表是否有百分位；旧 4MB 1/1 时延拆解分项。
- **GDR 裸 URMA 数据（已从 HANDOVER 翻到）**：① host↔host 4MiB `urma_perftest`（E3-U，node2/4，Q1 J=1）：read 86.34~86.39µs / write 86.07~86.50µs（45.1 GiB/s）——与 NDR 4MB HBM 直连 85.6µs 同量级（都≈400G 线速）；② GPU peermem `write_lat_gpu --gpu-mode=peermem`（E3-CF）只有 100 KiB 数据：write avg 9.91µs（median 9.94µs，双向一致无错）；无 4MB GPU 裸 URMA 数据（当时 SPDK peermem 单 IO 上限 ~1MB，E3-CG 2MB/4MB FAIL，4MB 靠 Mooncake 128KB chunk 拆分）。
- **硬件平台差异**：GDR 4090D（PCIe 4.0、Mooncake+NoF/UB、5 盘 RAID0）；本侧 950PR（PCIe 5.0 x16，理论 63GB/s）+ node3 单盘；UB 侧 400G（50GB/s）。

## 6. 方法论与坑（复用要点）
- `-t 1` 短跑明显偏高（avg 205~318µs vs `-t 10` 84~99µs）；正式数据用 `-t 10` 或 60s。之前误以为 trace 导致变慢，实为短跑效应。
- trace 环形缓冲 8192 条：b8（~48k IOPS）只覆盖 0.17s，抓不到罕见事件；用 `SPDK_URMA_SLOW_US` per-I/O SLOW_IO 日志（已加在 `lib/nvmf/urma.c`/`lib/nvme/nvme_urma.c`，提交 918b32880）。
- DPDK `RTE_MAX_LCORE=128`：`-m` 只能选 <128 的核，支持 `[c1,c2]` 列表语法；选核需 0% busy 且线程最少。
- 内存类型：shmem（`mmap MAP_SHARED|ANON`）远程读比私有 anon 慢 ~35~42µs（118~140 vs 85.4~86）；NUMA 对私有 anon <0.2µs；大规模数据集填充用 pthread（同地址空间），fork 子进程写私有页会 COW 导致 verify 失败。
- 多轮汇总：avg=各轮均值、分位=各轮中位数、不记 min/max（GDR 口径）。
- 大 IO NDS 三件套：target `max_io_size=8388608` + startup RPC `iobuf_set_options --large-bufsize 8388608 --large-pool-count 1024` + client `SPDK_URMA_MAX_IO_SIZE=8388608`；缺一不可。
- 读测试不需要清数据/重写（读不改数据）；NDR 数据集一次性填好后 seq/rand 复用。
- 汇报口径：只给时延（µs），不给带宽/IOPS；用户要求的整体总结必须附在回执处理之后。

## 7. 未决事项（截至 2026-12-29）
1. **P3-44（#159）未回执**：-b8 ~510ms 单点归因（SLOW_IO + TCP RetransSegs）；历史 b8/T4 max 也是 505~513ms（T4 2.17s）。
2. **P3-54 已完成（2026-12-29 回执）**：新配置 4KB/64KB/128KB NDS 复测 90.290/89.188/103.426µs；target TOTAL 22/28/39µs；软件固定开销 +80/+68/+70µs（已并入 §4.3b / §4.6）。
3. **target 外（client 侧+wire）差额未拆**：小/中 IO 固定 ~61~68µs（4KB ~68、64KB ~61、128KB ~64）；4MB ~256µs、8MB ~362µs（client 自带 breakdown submit 8.5 + completion_wait 13.5µs 与 TOTAL 对不上，需 dev 打点才能拆）。
4. **NDS 随机读未做**：`urma_perf` 目前只支持顺序 LBA，需要给 initiator 加 shuffle/random LBA 模式（代码改动）。
5. **node3 dmesg 他人的 URMA import-jetty 失败行**（12 条，19:24 与 19:31，`Failed to import jetty ex.`，含 udmac0d1e2/udmac1d1e2 eid_idx:1 jetty_id:2；target 日志 0 错，停 target 后仍出现）→ 非本侧进程，未验证，仅记录。
6. **node5 周期性 UB port6 link down + mami RAS 日志**（何时起：早于 86526s；未影响时延）→ 未验证，仅记录。
7. GDR 同层裸 URMA 数字：已从 HANDOVER 找到 host↔host 4MiB read 86.4µs 与 GPU peermem 100KiB write 9.91µs；**仍缺 4MB 的 GPU 裸 URMA**（GDR 当时未测，SPDK peermem ≤1MB）。
8. NDR 4MB host 目的比 HBM 直连 +~12µs（+14%）原因未验证；staged 的 `aclrtMemcpy` 4MB H2D copy 轮间波动大（457~1480µs）原因未验证；NDR 8MB 未测。
9. NDS 随机读（urma_perf shuffle LBA）、client−target ~61~68µs（小 IO）拆解，均待定优先级。

## 8. 批次与提交索引
| 批次 | 内容 | 提交（spdk-urma `nds_v2`） |
|---|---|---|
| P3-32~P3-43 | NDS 读长尾排查与修复（target reactor 绑空闲核 [17,49]）+ 干净基线 | 003f30fd2 等（见长尾文档） |
| P3-44 | SLOW_IO 插桩（代码）+ b8 510ms 归因（未回执） | 918b32880 |
| P3-35~P3-37 | NDR 探针打通 + npu_bridge 2MB/16MB HAL 大页 | 7fb890036 等 |
| P3-45/46/47/48 | NDR 4MB 1/1 GDR 口径定稿（私有 anon、shuffle_seed、3 轮） | f6ab4a3ce / 99ecb34a3 / 7ea6856f5 / db1541793 |
| P3-49/50/51/52/53/54 | NDS 4MB/8MB 打通（max_io_size + iobuf 8MiB）+ 拆解 + 裸盘本底 + 小/中 IO 同配置对照 | af9b07745 / aa35375ce / 271233f9c / eebc63ee5 / ba904a75a / e7ece487a |
| P3-55 | NDR 4MB 1/1 host 目的 + staged 两条路线 | b192fa696 后回执 |

## 8. PCIe 代际与带宽：对 GDR/NDR/NDS 时延的影响（2026-12-31 补充）

### 8.1 三平台 PCIe 与 4MiB 理论传输时间

| 平台 | PCIe | 理论单向带宽（x16） | 4MiB 理论最短传输时间 | 实测参照（Mooncake 4MB 1/1，avg） |
|---|---|---:|---:|---|
| node4 V100（第一组 node2&4） | **Gen3 x16** | 15.75 GB/s（128/130 编码后；实际 ~12~13） | ~270~330µs | a 424.84 / b 531.60µs |
| node1 4090D（当前阶段 node1&3） | **Gen4 x16** | 31.5 GB/s（实际 ~26~28） | ~150~160µs | a 278.07 / b 383.90µs |
| node5 Ascend 950PR（本项目） | **Gen5 x16** | 63 GB/s（实际 ~55~60） | ~67~75µs | a 304.11 / b 678~684µs |

- V100 a 慢（~425µs）很大一部分是 PCIe 3.0 串行化（~300µs+）；4090D a 278µs ≈ PCIe4 ~150µs + query ~100µs。
- 我们 NPU 的 URMA 数据面 4MB 实测 ~86µs（≈49GB/s，400G UB 线速 98%），**PCIe 5.0 不是瓶颈**；当前 a 304µs 与 GDR 278µs 的差距在 query（~184µs 均值/双峰）与线程唤醒（~66µs），属软件开销而非 PCIe。
- 高并发下 V100 组被 PCIe 3.0 x16 的 HBM 写带宽 12.69 GiB/s 卡住（E3-I）；4090D 当前阶段可更高；node5 理论上不受此限（未测 16/16）。
- 我们之前引用的 GDR 基准统一取**当前阶段 4090D（node1&3，PCIe 4.0）**：4MB a 278.07 / b 383.90 / c 352.86 / d 442.73µs；V100 组（a 424.84 / b 531.60）因 PCIe 3.0 代际与旧代码/盘数差异，仅作趋势交叉验证。

#### 8.1.1 4MiB 单包 PCIe 传输时间（x16，Gen3+ 为 128b/130b 编码）

| 链路 | 每通道速率 | 理论单向带宽（编码后） | 4MiB 理论传输时间 | 含协议开销后（约 85~95%） |
|---|---:|---:|---:|---:|
| Gen3 x16 | 8 GT/s | 15.75 GB/s | **266µs** | ~280~315µs |
| Gen4 x16 | 16 GT/s | 31.5 GB/s | **133µs** | ~140~160µs |
| Gen5 x16 | 32 GT/s | 63.0 GB/s | **66.7µs** | ~70~80µs |

（按十进制 4MB=4,000,000 字节算分别为 254 / 127 / 63.5µs。4MiB=4,194,304B；理论值=4MiB/带宽。）

- 实测对照：V100（Gen3）a 425µs ≈ 数据面 ~300µs + query/栈 ~100µs；4090D（Gen4）a 278µs ≈ 数据面 ~150µs + query/栈 ~100µs；node5（Gen5）4MiB URMA 实测 86µs（≈49GB/s），受 400G UB 线速 50GB/s（4MiB/50GB/s=83.9µs）限制，PCIe5 的理论 66.7µs 还有富余。
- b 的 H2D copy：4MiB pinned copy 实测 ~336µs（GDR Gen4），远高于 Gen4 纯理论 133µs，说明 copy 引擎/DMA 效率而非 PCIe 线速是瓶颈。

### 8.2 PCIe 影响哪一段

- **a（GDR/NDR，远端内存→HBM 直读）**：数据面 NIC 收到远端数据后经 PCIe 以 P2P/peer-memory 直接写入 GPU/NPU HBM → 大包时延 ≈ 包大小 / PCIe 有效带宽 + 固定开销；PCIe 代际直接决定下限（Gen3 ~300µs、Gen4 ~150µs、Gen5 ~70µs）。query（Master RPC，走以太网/TCP）与 read 的唤醒开销不经过 PCIe，小包（4KB~64KB）也以固定开销为主。
- **b（staging 中转）**：数据走两段 PCIe——NIC→host DRAM（写），再 host DRAM→HBM（`aclrtMemcpy` H2D，读+写）；PCIe 带宽压力约为 a 的 2 倍（大包时间 ≈ 读+写一份数据）。我们 b read 451µs ≈ URMA 150 + H2D copy 300（pinned 2GiB 后）；GDR b 比 a 慢 ~100µs（copy 336µs 是 PCIe4 上限）。
- **c/d（NoF，SSD→HBM）**：多一条 SSD 侧 PCIe（NVMe→host DRAM，再经网络/NIC→node5 HBM 侧 PCIe）；4MB 时 SSD 本身 ~820µs 占大头（NDS 实测 SSD 占 ~90%），PCIe 影响相对次要。

### 8.3 判读

- 带宽/大包/高并发：PCIe5 + 400G UB > Gen4 + 400G > Gen3，NPU 理应更快；
- 1/1 时延：软件栈开销（query RPC/网络 RTT、线程唤醒、copy）占比大；若消除 query 慢档与唤醒开销，a 理论下限 ~200µs 级（受 400G 线速 83.9µs + 开销约束），可明显快于 4090D 278µs。
