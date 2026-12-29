# NDS 读方向毫秒级长尾：排查与修复记录（2026-12-29）

> 范围：NDS（node3 SSD → node5 NPU HBM，SPDK nvmf + URMA，`-M npu -w read`）读路径的
> p99.99 毫秒级长尾（P3-32 首次发现 → P3-43 干净基线验证修复）。
> 对应任务书回执：#P338 ~ #P343（`doc/agents/nds_company_validation_task.md` 第 9 节）。

## 0. 一句话结论

**根因 = node3 上 target 进程的 reactor 线程被 CPU 抢占**（默认 `-m 0x3` 把 reactor 放在 core0/1，
与平台组件/中断共享核）。
**修复 = 启动 target 时显式绑定 <128 的空闲核**（例：`-m [17,49]`）。
修复后干净基线：4KB 读 T1 b1 p99.99 从 4.1~4.4ms 降到 **273~410µs**，max 从 12~187ms 降到 **0.44~1.02ms**。

## 1. 现象（修复前）

拓扑：node3（141.61.84.149，Target，无 NPU，DRAM，真盘 `/dev/nvme0n1`）↔ node5（Ascend 950PR，
eid_index=6）。修复前（P3-32/33，T1 b1 4KB 读）：
- avg 94~110µs / p50 78~80µs / p99 260~350µs / **p99.99 4~18ms / max 24~510ms**（T4 b8 达 2.17s）；
- `-M cpu`（host 内存）同样存在；`-l 262144`（跳过盘开头）不消除；写方向同样有。

## 2. 排查时间线（结论链）

| 批次 | 做法 | 结论 |
|---|---|---|
| P3-33 | `-l 262144` 偏移复测 + `-M cpu` 对照 | 长尾不是盘开头慢区、不是 HBM 直通特有 |
| P3-38 | node5 initiator 换核（core0/4/8）+ 重复 + 10s/30s 时长对照 + node3 只读采样 | 换核不变（p99.99 4.1~4.4ms）、`-M cpu` 同样有 → 排除 node5 CPU 调度/IRQ 与 HBM/NPU；30s 时 p99.99 持平、max 12→187ms |
| P3-39 | node3 裸盘 O_DIRECT 4KB 单在途读（绕开 SPDK/URMA） | p99.99 **68µs**、avg 9.7µs、101k IOPS，无毫秒长尾（仅冷启动一次 6.5ms）；SMART 健康 → **排除 SSD/内核块层**；node3 常态 loadavg 3.3~4.6 来自平台组件 |
| P3-40 | target 开 `SPDK_URMA_TRACE=1` per-I/O rx trace + `SPDK_URMA_TARGET_DUMP_SEC=5` 分阶段 dump | 39038 行中 6 行 >500µs（4.1~10.0ms，均 op=2 4KB）；peek→parse ≤14.8µs；initiator 发包 submit→send_end ≤81µs；离群轮次一一对应 → **长尾在 target 服务段 parse→rsp 内**；target 聚合 exec(SSD) 占 82~85% |
| P3-41 | rx trace 增加 per-I/O 阶段时间戳（`exec/cpl/push/rsp0`，提交 `b8eaeca15`）→ 重编 nvmf_tgt | 4 笔 >500µs **全部在 W9（exec→cpl，bdev/SSD 等待）**：1781.7/2599.2/3203.5/4160.4µs（占 98.9~99.9%），其余阶段 ≤18.7µs；全部 47075 条 w9：avg 59.8 / p50 57.5 / p99 71.2 / p99.99 174.8 / max 4160.4µs；另 run2/4/8 有 3.4~12.1ms initiator-only 超出（target 无对应行） |
| P3-42 | 核归属/上下文切换取证 + 换空闲核复测：A `-m 0x3` vs B `-m [17,49]` | A：reactor nonvoluntary ctxt_switches **+15403/+24488**，trace 9 笔 >500µs（1.1~8.1ms，多在 wpush，1 笔 w9），t10 p99.99 8151 / max 22053µs；B：nonvoluntary 降到 **+5323/+438**，**>500µs 0 笔**、total max 117.6µs、t10 p99.99 **389.1** / max **427.5µs** → **主因坐实** |
| P3-43 | 干净基线（target 空闲核、无 trace）+ node5 initiator 换空闲核对照 | 4KB b1 t10 p99.99 **409.6/272.6µs**、max 436.6/1015.6µs；t30 p99.99 386.6 / max 563.2µs；64KB p99.99 737.3µs；`-M cpu` p99.99 450.6µs。node5 换空闲核：nonvoluntary 大降但尾部不变 → initiator 核抢占不是残余主因 |

## 3. 根因细节

- node3 平台常驻组件（nomad、orchestrator、containerd、node_exporter、vector、gmserver、consul、dockerd、
  redis 等，单进程 ≤11% CPU，常态 loadavg 3.3~4.6）、内核线程/中断分散在各核；默认 `-m 0x3` 的
  core0/1 并不安静。P3-42 实测：3 分钟内 reactor_0/reactor_1 非自愿上下文切换 +15403/+24488 次。
- 被抢占时，长尾落在「target 当前停在哪个等待阶段」：
  - 停在等 bdev/SSD 完成 → 计入 **W9**（P3-41 全在 W9）；
  - 停在等 C2H push 的 JFC 完成 → 计入 **wpush**（P3-42 多数在 wpush）；
  两者都是 reactor 线程上的轮询等待，共同根因是 processor 被切走。
- 换到 0% busy 空闲核后非自愿切换降到 +5323/+438，>500µs 长尾直接归零。
- 已排除的层：SSD/内核块层（P3-39）；HBM/NPU 与 node5 CPU（P3-38）；胶囊排队 peek→parse 与 initiator
  发包（P3-40/41）；target 的 parse/post/push 计算本身。

## 4. 修复与固化约定（后续每次启动 target 照做）

1. 先找空闲核（线程最少 + 2s `/proc/stat` 采样 busy=0%），且**核号必须 <128**：
   DPDK 编译时 `RTE_MAX_LCORE=128`，`-m [163,291]` 会报 `lcore 163 >= RTE_MAX_LCORE (128)` 启动失败。
2. SPDK `-m` 用列表语法：`-m [c1,c2]`（DPDK 实际 `-l c1,c2`）。
3. 参考启动命令（2026-12-29 时空闲核为 17/49，每次启动前重新确认仍空闲）：
```bash
sudo -n env LD_LIBRARY_PATH=/home/l00955908/nds_work/deps/usr/lib64:/usr/lib64 \
  setsid nohup ./build/bin/nvmf_tgt -m [17,49] -c /home/l00955908/nds_work/run/p308_tgt.json \
  -r /tmp/p308_rpc.sock > /tmp/tgt.log 2>&1 < /dev/null &
```
4. 正式基线**不设** `SPDK_URMA_TRACE` / `SPDK_URMA_TARGET_DUMP_SEC`（trace 仅定位用）。
5. 启动后确认 reactor psr ∈ {c1,c2}、4420 LISTEN。

## 5. 修复前后数据（读方向 T1 b1，µs）

**修复前**（P3-38，`-m 0x3`，无 trace；t10 两次 + t30 一次）：

| 用例 | avg | p50 | p99 | p99.9 | p99.99 | max |
|---|---:|---:|---:|---:|---:|---:|
| 4KB t10 第1次 | 98.632 | 80.000 | 350.720 | 399.360 | 4157.440 | 12196.150 |
| 4KB t10 第2次 | 109.830 | 79.680 | 353.280 | 399.360 | 4136.960 | 10774.180 |
| 4KB t30 | 87.832 | 79.360 | 340.480 | 363.520 | 3788.800 | 187295.490 |

**修复后干净基线**（P3-43，`-m [17,49]`，无 trace）：

| 用例 | avg | p50 | p99 | p99.9 | p99.99 | max |
|---|---:|---:|---:|---:|---:|---:|
| 4KB b1 t10 第1次 | 92.561 | 78.080 | 345.600 | 368.640 | 409.600 | 436.590 |
| 4KB b1 t10 第2次 | 87.605 | 77.760 | 252.160 | 263.680 | 272.640 | 1015.620 |
| 4KB b1 t30 | 82.276 | 78.080 | 327.680 | 350.720 | 386.560 | 563.180 |
| 64KB b1 t10 | 95.749 | 88.320 | 345.600 | 465.920 | 737.280 | 923.110 |
| `-M cpu` 4KB b1 t10 | 92.286 | 77.760 | 343.040 | 366.080 | 450.560 | 674.710 |

（P3-42 B 带 trace 的 t10：avg 84.546 / p50 77.760 / p99 327.680 / p99.9 350.720 / p99.99 389.120 / max 427.520。）

## 6. 方法论踩坑（一定要记住）

- **`-t 1` 短跑基线偏差**：`-t 1` 单轮 avg 205~318µs、p50 330/135µs；`-t 10` avg 84~99µs、p50 78~80µs
  （疑 ~1s 预热/爬坡）。**正式数据一律用 `-t 10` 或更长**。之前以为「开 `SPDK_URMA_TRACE=1` 让基线变差」
  （10k→3~4.7k IOPS）其实是 `-t 1` 短跑效应（带 trace 的 t10 avg 84.5µs 并不比无 trace 的 98~111µs 差）。
- **trace 环形缓冲 8192 条**：b8（~48k IOPS）只覆盖 ~0.17s，稀罕长尾抓不到 → 用 per-I/O `SLOW_IO` 日志
  （`SPDK_URMA_SLOW_US`，提交 `918b32880`）；target 侧需同时 `SPDK_URMA_TRACE=1`。
- 定位插桩：target rx trace 13 列（`seq,qid,cid,opcode,length,peek_tick,parse_tick,exec_tick,cpl_tick,
  push_tick,rsp0_tick,rsp_tick,peek_to_parse_ticks`，提交 `b8eaeca15`）对应阶段：
  `w4=exec−parse`、`w9=cpl−exec`、`wpost=push−cpl`、`wpush=rsp0−push`、`w10=rsp−rsp0`、`total=rsp−parse`。
- 判读「initiator max vs target trace max」时注意：差值很大（ms 级）且 target 无对应行，说明停顿发生在
  服务段之外（target 收到 capsule 前 / 响应发出后 / initiator 侧），不能直接归到 target 服务段。

## 7. 未决问题（2026-12-29 时点）

1. **`-b 8` ~510ms 单点**：P3-43 干净基线 b8 4KB/64KB 各出现一次 max 509.68ms / 514.21ms（p99.99 仅
   443/532µs）；b1 无；历史 P3-32/33 的 b8/T4 也有 505~513ms（T4 2.17s）。高度疑似 ~500ms 固定超时重传
   （URMA `err_timeout=17`：4.096µs×2^17≈537ms；或 capsule/response 的 TCP 重传 RTO）。
   → P3-44 用 `SLOW_IO` 日志 + `/proc/net/snmp` Tcp RetransSegs 计数归因。
2. **initiator-only 偶发单点**：P3-42 B run5 3.2ms / run11 1.1ms；P3-43 core8 一次 6.25ms；node5 换空闲核
   nonvoluntary 大降但尾部不变 → 原因未归因（优先级低）。
3. **优化（非缺陷）**：干净基线 4KB b1 avg ~88~93µs，其中 target 服务 ~68~70µs：**W9（bdev/aio 等待）
   avg ~58.8µs（中位 57.5µs）**，而裸盘 O_DIRECT 只要 9.7µs → 约 48µs 的差距是后续优化最大杠杆；
   另 w10 ~7.5µs、push ~2.4µs、parse ~2.3µs、target 之外 ~20µs。

## 8. 证据与相关文件

- 任务书回执：`doc/agents/nds_company_validation_task.md` 第 9 节 #P338/#P339/#P340/#P341/#P342/#P343
- 进展表：`doc/nds_p2p_kernel_notes.md` §7（P3-38 ~ P3-43 行）
- 代码：`lib/nvmf/urma.c`（rx trace 13 列 + target SLOW_IO，提交 `b8eaeca15` / `918b32880`）；
  `lib/nvme/nvme_urma.c`（initiator SLOW_IO，提交 `918b32880`）
- 测试侧留证（node3）：`run/p340_tgt.log`、`run/p341_tgt.log`、`run/p342_a_tgt.log`、
  `run/p342_b_tgt.log`、`run/p343_tgt.log`；node5：`/root/p34*_run*.log`
