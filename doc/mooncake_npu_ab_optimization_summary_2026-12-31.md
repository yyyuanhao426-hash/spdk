# Mooncake NPU 场景 a/b 优化梳理（2026-12-31，含最终正式数据）

范围：Mooncake 栈、NPU 950PR（node5 reader ↔ node3 memory provider/master）、4MB 1/1、GDR 官方口径（10k keys，60s×3，顺序/随机，avg=3 轮均值、分位=3 轮中位数）。LPI-1 禁用仅测试期间生效、结束已恢复。

## 一、结果对比（avg µs）

| 阶段 | a 直读（npu-peermem） | b 中转（npu-staging） |
|---|---:|---:|
| 首次冒烟/跑通 | 806~926（10s 冒烟，200 keys） | 2491（10k keys，10s，未 pin） |
| 正式基线（#178/#182，未绑核） | 644.40 | — |
| 绑核后（#183） | 468.74 | — |
| 最优配置正式（#188，未禁 LPI-1） | 304.11（顺序）/ 312.50（随机） | 683.97（顺序）/ 678.21（随机） |
| **最终正式（#191，禁 LPI-1，60s×3）** | **175.43（顺序）/ 176.94（随机）** | **487.23（顺序）/ 487.29（随机）** |
| GDR/GDS 同层参照（4090D，当前阶段） | 278.07 / 279.64 | 383.90 / 382.99 |

- **a：从 644µs → 175.43µs（降低 73%）**；是 GDR 的 **0.631×（快 36.9%）**。
- **b：从 2491µs → 487.23µs（降低 80%）**；是 GDR 的 **1.269×**。
- **a 比 b 时延低 64.0%（顺序）/ 63.7%（随机）**；吞吐 a **~22.8 GiB/s** vs b **~8.2 GiB/s**。
- 对照第一组 V100（node2&4，PCIe 3.0）：a 424.84 / b 531.60µs → 我们 a 快 2.4×。
- 说明：主参照统一用 4090D（node1&3，PCIe 4.0，当前阶段 NOF-268/269）；V100 组因 PCIe 3.0（高并发 12.69 GiB/s 上限）与旧代码/盘数差异，只作趋势交叉验证。

### 最终分位（#191，µs）

| 组 | Avg | P50 | P90 | P99 | P99.9 | P99.99 | 吞吐 MiB/s |
|---|---:|---:|---:|---:|---:|---:|---:|
| a 顺序 | 175.43 | 178.18 | 186.37 | 198.66 | 221.18 | 688.13 | 22784.71 |
| a 随机 | 176.94 | 178.18 | 184.32 | 196.61 | 215.04 | 647.17 | 22586.87 |
| b 顺序 | 487.23 | 491.52 | 507.90 | 524.29 | 606.21 | 1114.11 | 8206.71 |
| b 随机 | 487.29 | 491.52 | 507.90 | 524.29 | 606.21 | 1097.73 | 8205.41 |

## 二、主要优化（按杠杆从大到小）

### 1. 禁用 CPU 深睡 LPI-1（query 双峰根因；最大单点收益）
- 现象：query_us 双峰——快档 ~90µs vs 慢档 290~500µs，每轮快档占比决定 Avg（a 44~68%、b 8~33%）。
- 根因：node5 cpuidle `state2/LPI-1 latency=300µs`，RPC/唤醒线程落深睡后被唤醒多花 ~200~300µs。
- 做法：测量期间将 CPU 192/193/194/195/239 的 `cpuidle/state2/disable` 写 1（结束后恢复 0）。
- 效果：快档占比 100%；a Avg 375.89→177.59µs（-52.8%，10s）/ 正式 175.43µs；b 681.88→487.25µs（-28.6%，10s）/ 正式 487.23µs；query 均 222.8→84.9µs。
- 附：busy-loop（nice 19 yes ×5 核）方案严重恶化（5475µs，reader 被抢占），已否决；GRO off 无额外收益。

### 2. CPU 亲和绑定（NUMA2 四核 + NIC IRQ 核）
- node5 网卡 enp38s0 在 NUMA2、唯一中断 IRQ39 在 CPU239；
- `taskset -c 192-195,239`：query mean 348→164µs，a 592→468µs（#183）；
- 扩到 16 核或去掉 239 都明显变差。

### 3. `MC_WORKERS_PER_CTX=1`
- 减少跨线程唤醒；a 筛选 447→366µs（-18%）；b 800→631µs（-21%）。

### 4. b 中转专用：staging 池 pin（补丁 0009）+ 4MiB slice + 4GiB 池
- staging 池从 pageable（`numa_alloc_local`）改为 `aclrtMallocHost` pinned（`MC_UB_STAGING_POOL_PIN=1`，最终 4GiB）；
- 对照：无 pin 1372.62µs → pin 586.76µs（2.34×，10s 筛查）；稳定态 4GiB 池/4MiB slice 略优（480.46 vs 494.57）。
- a 用 1MiB slice 最优（256K +3.8% 差；4MiB 噪声内）。

### 5. NPU 适配与数据面修正（从不可用到可用）
- 补丁 0001/0002/0003：HBM `aclrtMalloc` + `is_gpu_seg=1` 注册 UDMA（npu_bridge peer-memory 直写）；ACL 设备指针/拷贝；`USE_ASCEND_HCCL=OFF` 去 HCCL/MPI；bench ACL 化。
- 补丁 0005/0006：硬编码 `priority=15`(RTP) + CTP 导入导致 UDMA `tp_type unmatched`(rc=22)；改为 CTP priority=1。
- 补丁 0007：bench worker 线程 ACL context（修 107002）。
- 环境：deps 离线搬运、`LD_PRELOAD` 真驱动 libascend_hal、`MC_EID_INDEX=6` 等。

### 6. 测量口径对齐 GDR
- `MC_HIFREQ_LOG_SAMPLE_RATE=0`、`MC_STORE_UB_POLL_SLEEP_US=0`、`MC_STORE_LOCAL_HOT_CACHE_SIZE=0`、`--local_buffer_size=2147483648`、`--segments / --global_segment_size=0 / --replica_num=1 --nof_replica_num=0 / --key_include_value_size=true`、`warmup=45 / statis=5 / 60s×3`；
- `--global_segment_size=0` 解决 staging reader 自段污染（免手动 `--segments` 规避 ret=-704）。

## 三、当前剩余差距（下一步）

- **a**：175.43/176.94µs；分项 query ~85µs + read ~99µs（裸 URMA 86.4µs 地板），已到 400G 线速约束附近，比 GDR 278µs 快 37%。
- **b**：487.23/487.29µs；分项 query ~87µs + read ~409µs（URMA ~100 + H2D copy ~300µs）；剩余主要在 H2D 拷贝（可选异步/并行 copy 优化）。
- **下一步**：#192 做 8MB 1/1 的 a/b 稳定态正式对照（GDR 8MB：a 436.80 / b 633.05µs）；之后推进 c/d（NoF/SSD 源）的 NPU 实现（参照 GDR 4MB c 352.86 / d 442.73µs）。

## 四、证据与记录

- 可行性/实测总文档：`doc/mooncake_npu_feasibility_2026-12-29.md`（§7.1~§7.20）
- 任务书：`doc/agents/nds_company_validation_task.md`（指令 #171~#191、各批回执）
- 补丁：`doc/agents/patches/mooncake-npu/`（0001~0009）
