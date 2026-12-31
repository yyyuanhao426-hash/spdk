# Mooncake NPU 场景 a/b 优化梳理（2026-12-31）

范围：Mooncake 栈、NPU 950PR（node5 reader ↔ node3 memory provider/master）、4MB 1/1、GDR 官方口径（10k keys，60s×3，顺序/随机，avg=3 轮均值、分位=3 轮中位数）。所有结论来自实测日志（任务书指令 #171~#188 各批回执）。

## 一、结果对比（avg µs）

| 阶段 | a 直读（npu-peermem） | b 中转（npu-staging） |
|---|---:|---:|
| 首次冒烟/跑通 | 806~926（10s 冒烟，200 keys） | 2491（10k keys，10s，未 pin） |
| 正式基线（#178/#182，未绑核） | 644.40 | — |
| 绑核后（#183） | 468.74 | — |
| 最优配置正式（#188，60s×3） | **304.11（顺序）/ 312.50（随机）** | **683.97（顺序）/ 678.21（随机）** |
| GDR/GDS 同层参照（4090D，当前阶段） | 278.07 / 279.64 | 383.90 / 382.99 |

- a：从正式口径 644µs → **304µs**，降低 **53%**；为 GDR 的 **1.09~1.12×**，基本追平。
- b：从 2491µs → **678~684µs**，降低 **73%**；为 GDR 的 **1.77~1.78×**。
- a 比 b 时延低 **55.5%（顺序）/ 53.9%（随机）**；吞吐 a **~13.1 GiB/s** vs b **~5.8 GiB/s**。
- 对照第一组 V100（node2&4，PCIe 3.0）：a 424.84 / b 531.60µs → 我们 a 已更快。
- 说明：主参照统一使用 4090D（node1&3，PCIe 4.0，当前阶段 NOF-268/269）；V100 组因 PCIe 3.0（高并发 12.69 GiB/s 上限）与旧代码/盘数差异，只作趋势交叉验证。

### 正式口径分位（#188，µs）

| 组 | Avg | P50 | P90 | P99 | P99.9 | P99.99 | 吞吐 MiB/s |
|---|---:|---:|---:|---:|---:|---:|---:|
| a 顺序 | 304.11 | 182.27 | 606.21 | 819.20 | 942.08 | 1277.95 | 13163.65 |
| a 随机 | 312.50 | 184.32 | 647.17 | 819.20 | 925.70 | 1163.26 | 12871.69 |
| b 顺序 | 683.97 | 688.13 | 917.50 | 1163.26 | 1343.49 | 1687.55 | 5847.32 |
| b 随机 | 678.21 | 688.13 | 909.31 | 1130.49 | 1343.49 | 1753.09 | 5899.41 |

## 二、主要优化（按杠杆从大到小）

### 1. NPU 适配：从不可用到可用
- 补丁 0001/0002/0003：HBM 用 `aclrtMalloc` 分配、`is_gpu_seg=1` 注册给 UDMA（npu_bridge peer-memory 直写）；设备指针识别/拷贝改 ACL；CMake 增加 `USE_ASCEND_HCCL=OFF` 去掉 HCCL/MPI 依赖；bench 填充/校验 ACL 化。
- 补丁 0007：给 bench 校验/填充 worker 线程补 ACL context，修复 `aclError 107002`（ACL_ERROR_RT_CONTEXT_NULL）。
- 环境：依赖离线搬运到 node5、`LD_PRELOAD` 真驱动 `libascend_hal.so`、`MC_EID_INDEX=6` 等。

### 2. URMA 数据面修正：修复 rc=22 post 失败
- 补丁 0005/0006：Mooncake 硬编码 `priority=15`（本端 jetty 绑到 RTP）却用 CTP 导入，UDMA 报 `tp_type unmatched`（`urma_post_jetty_send_wr` rc=22）；改为按设备能力选 **CTP priority=1**，两端一致后数据面打通。

### 3. CPU 亲和绑定：对 query 最关键
- node5 网卡 enp38s0 在 **NUMA2**、唯一中断 IRQ39 绑在 **CPU239**；
- reader 统一 `taskset -c 192-195,239`（NUMA2 四核 + IRQ 核）：query mean 348 → 164µs（p50 89µs），a 592 → 468µs；
- 对照：扩到 16 核（192-207,239）或去掉 IRQ 核 239 均明显变差。

### 4. workers 配置：`MC_WORKERS_PER_CTX=1`
- 让 post/poll（b 还有 copy）尽量在同一线程，减少跨线程唤醒；
- a 10s 筛选 447 → 366µs（-18%）；b 800 → 631µs（-21%）；正式配置已纳入。

### 5. b 中转专用：staging 池 pin（补丁 0009）+ 2GiB 池 + 4MB slice
- 参照 GDR E3-N/NOF-269：staging 池从 pageable（`numa_alloc_local`）改为 `aclrtMallocHost` pinned（`MC_UB_STAGING_POOL_PIN=1`，`MC_UB_STAGING_POOL_SIZE=2147483648`），消除每次 H2D 的临时 pin/unpin；
- 对照：无 pin 1372.62µs → pin 586.76µs（**2.34×**，10s 筛查）；正式配置 b 用 `w1 + 4MB slice + PIN`，取得 678~684µs；
- 切片：a 用 1MiB 最优（256K/4M 更差）；b 用 4MB 最优（减少 copy 次数）。

### 6. 测量口径对齐 GDR
- `MC_HIFREQ_LOG_SAMPLE_RATE=0`、`MC_STORE_UB_POLL_SLEEP_US=0`、`MC_STORE_LOCAL_HOT_CACHE_SIZE=0`、`MC_SLICE_SIZE=1MiB`（b 正式 4MB）、`--local_buffer_size=2147483648`、`--segments / --global_segment_size=0 / --replica_num=1 --nof_replica_num=0 / --key_include_value_size=true`、`warmup=45 / statis=5 / 60s×3`；顺序/随机（shuffle_seed）。
- `--global_segment_size=0` 解决 staging reader 自段污染（不再需要手动 `--segments` 规避 ret=-704）。

## 三、当前剩余差距（下一步）

- **a**：304µs vs GDR 278µs（差 ~26µs）；分项 query 184µs（p50 96µs，均值受网络 RTT 抖动拉高）、read 152µs（裸 URMA 86µs + 唤醒 ~66µs）。
- **b**：678~684µs vs GDR 384µs；分项 read 452µs（URMA ~150 + H2D copy ~300µs）、query 286µs（比 a 高 ~100µs，疑与 5 核内 copy/worker/RPC 竞争有关）。
- #189 正在做细筛：b 扩 cpuset / 池 4GiB / 2M slice；a 4M slice / GRO off / 热缓存等。
- **c/d**：NoF/SSD 源尚未 NPU 实现，参照 GDR 当前阶段 c 352.86 / d 442.73µs。

## 四、证据与记录

- 可行性/实测总文档：`doc/mooncake_npu_feasibility_2026-12-29.md`（§7.1~§7.17）
- 任务书：`doc/agents/nds_company_validation_task.md`（指令 #171~#189、各批回执）
- 补丁：`doc/agents/patches/mooncake-npu/`（0001~0009）
