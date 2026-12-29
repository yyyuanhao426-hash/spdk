# NDS P2P 内核关键问题记录（node5 / Ascend 950PR / PCIe 形态）

**2026-12-26 建立** · 后续涉及 P2P 内核的进展（P3-2x 及以后）继续追加到本文第 7 节。

> 配套文档：`doc/nds_machine_diff_pcie_vs_ub.md`（为什么 node5 走 peer-memory 路线）、
> `doc/agents/nds_company_validation_task.md`（任务书与回执，批次 P3-19 ~ P3-27）。
> 代码位置：`doc/agents/sp5_udma_p2p/udma/`（SP5 官方 udma 源码 + gpu_p2p 补丁）、
> `doc/agents/npu_bridge/`（`udma_npu_bridge.ko` 源码与 Makefile）。

---

## 1. 目标与总体方案

**目标**：node5 的 Ascend 950PR HBM 能作为远端 URMA 读写目标（NDS/NDR 真直通，不经 host 中转）。

**约束（P3-19~P3-21 已定性）**：
- node5 的 950PR 是 **PCIe 5.0 x16 插卡**（非 133 的 UB 直连），设备没有 UB/URMA 端点：
  - RA/HCCP 路 128103（设备侧 `rs_urma_get_device_list` ENODEV）**结构性不可用**；
  - 普通 host pin（GUP）HBM VA 失败 -22；`ummu_sva_matt_map` 走 `sg_phys()` 需要 `struct page`，HBM 没有。
- 因此只能走 **peer-memory 路线（类 GDR）**：

```
SPDK urma_perf（is_gpu_seg=1，或内核自动回退）
   │  urma_register_seg → ubcore → udma_register_seg
   ▼
udma.ko（自编，带 gpu_p2p ops 框架）
   │  udma_gpu_pin_seg_pages() → g_gpu_p2p_ops->get_pages()
   ▼
udma_npu_bridge.ko（我们写的 provider，注册到 udma）
   │  hal_kernel_p2p_get_pages()（asdrv_svm.ko 导出，GPL，CRC 0x42cfdd81 / 0xb603dc95）
   ▼
HBM 物理页（4KB 粒度，按 64KB 连续分组 → nvidia_p2p_page_table 布局）
   │  sgt：sg_page=NULL，sg_dma_address=PA，sg_dma_len=64KB
   ▼
udma_ioummu_map_phys_sg() → iommu_map(domain, iova, pa, len, (prot & ~IOMMU_CACHE)|IOMMU_MMIO)
   ▼
UMMU 翻译表（ctx->ummu_dev 对应的域）→ 远端 WR 直达 HBM
```

---

## 2. node5 内核环境（事实）

| 项 | 值 |
|---|---|
| 内核 | `6.6.0-188.0.0.170.oe2403sp5.aarch64` |
| 构建时间（uname -v） | `#1 SMP Fri Dec 11 12:07:58 CST 2026` |
| 头 / symvers | `/lib/modules/$(uname -r)/build/{Makefile,Module.symvers}` 齐备（kernel-devel/headers） |
| UB 栈 | 全部 in-tree：`kernel/drivers/ub/{urma/hw/udma,urma/...,ubase,ubus,ubfi,obmm}` |
| asdrv 依赖 | 不含 ub 模块（全是 asdrv_*/drv_pcie_host） |
| 关键导出（GPL） | `ummu_sva_matt_map/unmap`、`ummu_sva_get_features`、`iommu_get_domain_for_dev`、`iommu_map`、`iommu_unmap` |
| hal P2P | `/usr/local/Ascend/driver/kernel/dev_inc/inc/ascend_kernel_hal.h` L711-758：`hal_kernel_p2p_get_pages(va,len,free_callback,data,**pt)`、`hal_kernel_p2p_put_pages(pt)`；`p2p_page_info{u64 pa; u64 reserved[4]}`、`p2p_page_table{u32 version; u64 page_size; pages_info*; u64 page_num; u64 reserved[4]}`；kstrtabns 空（无 namespace 约束） |
| node5 无外网 | 取源/传文件走 Windows 侧中转（git clone / 改名包 SFTP） |

**版本时间差**：实测确认 node5 内核源码快照**早于** SP5 分支若干提交：
- 无 `HW_CAP_CONT_HINT`（SP5 commit 4d9c72f，2026-12-18）；
- 无 `ubase_post_mbox_over_cmdq`（SP5 commit df72cf2，2026-12-16，把 mbox-over-cmdq 迁入 ubase）；
- 无 `UBASE_SUBEVENT_TYPE_CTP_RQE_NOT_ENOUGH_ERROR`（ubase d94f29b，2026-11-10）；
- 无 `ummu_sva_matt_map_phys_sg`（openEuler 官方 SP4/SP5 都无；仅 GDR 自建内核有，见 §3）。

---

## 3. 关键问题与解决（按发现顺序）

### 3.1 源码基线：SP4 urma_driver 源编不过 node5 内核 → 改用 SP5 官方 udma 源码

- 初始尝试：用 `urma_driver sp4_driver @ c12ec44` 源码（含 xingtong 的 gpu_p2p 补丁）编 node5 → 失败：
  1. 整树：`ubus/vendor/hisilicon/memory.c` 缺 `memory_trace.h`（kernel-devel 未带 vendor trace 头）；
  2. 单编 udma：`udma_common.c:287/310` 调 `ummu_sva_matt_map_phys_sg/unmap_phys_sg`，而 node5（以及 openEuler 官方 SP4/SP5）**没有该 API**；
  3. SP5 的 udma 源码本身相比 SP4 有重构（如 `udma_ioummu_map()` 增加 `mm` 参数）。
- `ummu_sva_matt_map_phys_sg` 的来源：GDR 项目自建内核
  `openEuler-24.03-LTS-SP4-gdr`（<https://gitcode.com/HaoyuWang2001/kernel>）
  `ummu-core/core_matt.c` 里的 GDR 补丁（TONG，2026-07-21，“Patch for the IOMMU Support for GDR”）。
- 处理：改以 **openEuler SP5 官方 `drivers/ub/urma/hw/udma/`（github `openeuler-mirror/kernel` 分支 `openEuler-24.03-LTS-SP5`）为基线**，
  移植 gpu_p2p 补丁（`udma_gpu_p2p.[ch]`、`udma_nv_p2p_bridge.h`、`udma_segment.[ch]` 分支、
  `udma_common.[ch]`、`Makefile`）。GDR 内核的 `udma_gpu_p2p.c/h` 与 urma_driver 的**逐字节一致（diff=0）**，
  pin 路径可直接复用。

### 3.2 `HW_CAP_CONT_HINT` 缺失（P3-24）

- 现象：`udma_main.c:998` `HW_CAP_CONT_HINT` 未声明（node5 的
  `include/uapi/linux/ummu_core.h` HW_CAP 位只到 bit5）。
- 原因：该宏与 `cont_hint_enabled` 开关是 SP5 分支 2026-12-18 commit 4d9c72f 才加的（bit6，opt-in）；
  其提交说明明确：在此之前 kernel-mode tdev（`ummu_core_alloc_separate_tdev`）默认**关闭** contiguous hint。
- 处理：`udma_main.c` 加 `#ifdef HW_CAP_CONT_HINT ... #else cont_hint_enable = false; #endif`。

### 3.3 ubase API 时间差：mbox-over-cmdq + CTP 事件（P3-25）

- 现象（make -k，20 目标 18 过，仅剩 2 处）：
  1. `udma_cmd.c:148`：`ubase_post_mbox_over_cmdq` 隐式声明（node5 ubase 无该符号）；
  2. `udma_eq.c:294`：`UBASE_SUBEVENT_TYPE_CTP_RQE_NOT_ENOUGH_ERROR` 未声明（node5 ubase 枚举无 CTP）。
- 原因：两者都来自 SP5 12-16 提交 df72cf2（把 udma 本地的 mbox-over-cmdq 实现迁进 ubase，
  同时删除了 `udma_safe_mode.[ch]` 并加了 CTP AE 处理）。
- 处理（恢复 pre-merge 实现，与 node5 内核自带旧 udma 同一套路径）：
  - 从 SP5 父提交（65cff9d）取回 `udma_safe_mode.c/h`；
  - `udma_dev.h`：加回 `struct udma_mbox_over_cmdq_info *mbox_over_cmdq_info;`；
  - `udma_main.c`：include + `udma_init_dev_param()`/`udma_uninit_dev_param()` 中
    `!ubase_adev_mbx_supported()` 时 `udma_init/uninit_mbox_over_cmdq`；
  - `udma_cmd.c`：include；false 分支改回 `udma_post_mbox_over_cmdq(dev, attr, mailbox)`；
    删掉只服务新接口的两个静态 len helper（避免 unused 警告）；
  - `udma_eq.c`：include；`udma_crq_opts[]` 加回 `{UBASE_OPC_PROXY_TO_UDMA, NULL, udma_recv_resp_from_proxy}`；
    删掉 CTP 处理函数与 case（node5 ubase 不会发该事件）；
  - `Makefile`：obj 加 `udma_safe_mode.o`；
  - 顺手修 `udma_gpu_p2p.c:311` `%d`→`0x%llx` 警告。

### 3.4 HBM 物理页映射：SP5 无 `ummu_sva_matt_map_phys_sg` → 在 udma 内自实现（P3-26 / GDR 对齐）

- SP5 的 `ummu_sva_matt_map()` 内部 `iommu_map_sgtable()` → `sg_phys(sg)` 需要 `struct page`；
  HBM sgt（`sg_page=NULL`，`sg_dma_address=PA`）不能走它。
- GDR 内核 `sva_matt_inner_map_phys_sg()` 的做法（已核对源码）：取 tid 对应 tdev →
  `iommu_get_domain_for_dev(dev)` → 逐 sg 用 `sg_dma_address(sg)` 调 `iommu_map()`，且
  **`iommu_prot = (prot & ~IOMMU_CACHE) | IOMMU_MMIO`**（设备内存必须 MMIO、非缓存），
  校验 `sg_page==NULL`、len 非空、失败回滚。
- 在 node5/SP5 上的等价实现（`udma_common.c`，不改内核、不换内核）：
  - `udma_ioummu_map_phys_sg(ctx, prot, addr, sgt)`：
    `domain = iommu_get_domain_for_dev(ctx->ummu_dev)`（已核实 `ctx->ummu_dev` 即
    `ummu_core_alloc_separate_tdev()` 创建、tid 对应的 tdev）；
    逐 sg（`sgt->nents`）：`iommu_map(domain, iova, sg_dma_address(sg), sg_dma_len(sg), (prot & ~IOMMU_CACHE) | IOMMU_MMIO, GFP_KERNEL)`；
    失败回滚已映射部分；
  - `udma_ioummu_unmap_phys_sg(ctx, addr, size)`：`iommu_unmap`，长度不符打错误日志；
  - `udma_segment.c` 的 GPU 分支（is_gpu_seg 为真）在 remote/local map 与 unpin 路径改用它；
    部分重叠（partial-overlap）GPU 段不支持（-EOPNOTSUPP）。

### 3.5 用户态标记通道不通 → udma 内核侧自动回退

- 原设计：用户态 liburma 在 `urma_register_seg` 时通过 `udrv_data` 私有通道把
  `struct udma_register_seg_ucmd{is_gpu_seg,reserved}` 传给 udma，udma 在本地 cfg 打
  `UBCORE_REG_SEG_GPU_VA`（bit15，仅 udma 内部，不影响 ubcore 校验）。
- 现实：node5 的 SPDK 链接系统 CCDK `liburma`（`/usr/lib64/liburma`），它不认识 app-only
  的 `is_gpu_seg`（只读前 7 个字段，不传 udrv_data）→ 内核永远收不到标记。
- 处理：`udma_segment.c` 的 `udma_pin_pages_and_ioummu_map()` 加自动回退：
  普通 host pin 失败 **且** `udma_gpu_p2p_available()`（已注册 provider）时，给本地 cfg
  打 `UBCORE_REG_SEG_GPU_VA`，重新走 `udma_gpu_pin_seg_pages()`；成功则 `seg->is_gpu_seg=true`、
  `seg->tid=tid`，后续 map/unpin 自动走 GPU 路径。
  日志：`host pin failed (%d), retry as peer-memory via gpu_p2p provider`。

### 3.6 npu_bridge 构建（双 symvers）

- `udma_npu_bridge.ko` 依赖两类符号 CRC（内核 CONFIG_MODVERSIONS）：
  1. `asdrv_svm.ko` 的 `hal_kernel_p2p_get_pages/put_pages`：CRC 从 `__kcrctab_gpl` 段读取
     得 `0x42cfdd81` / `0xb603dc95`（`modprobe --dump-modversions` 只列 import 符号，不适用）；
     写成 `Module.symvers` 格式 `/root/npu_bridge/hal_syms.symvers`（第 5 列 namespace 留空）；
  2. 自编 udma 的 `udma_register_gpu_p2p_ops`：用编译产生在
     `/root/sp5_udma_p2p/udma/Module.symvers`。
- `doc/agents/npu_bridge/Makefile` 已支持 `N_HAL_SYMS` + `UDMA_SYMVERS` 双
  `KBUILD_EXTRA_SYMBOLS`；加载顺序：`modprobe udma` → `insmod udma_npu_bridge.ko`。

### 3.7 替换加载与回滚纪律

- 不覆盖 `/lib/modules/$(uname -r)/kernel/` 原文件；新 `udma.ko` 放
  `/lib/modules/$(uname -r)/updates/udma.ko`，`depmod -a` 后 `modinfo -F filename udma` 应指向 updates。
- 卸载顺序：先 `rmmod udma_npu_bridge`（它引用 udma 导出符号），再 `rmmod uburma`、`rmmod udma`；
  `modprobe udma` 加载新模块。
- 回滚：`rm -f /lib/modules/$(uname -r)/updates/udma.ko; depmod -a; rmmod udma; modprobe udma`
  （或重启）；node5 保持 PCIe+token 补丁态（`feature.conf` md5 57f6e45d…，不动）。
- 编译产物校验：`nm udma.ko | grep -E "udma_register_gpu_p2p_ops|udma_gpu_pin_seg_pages|udma_ioummu_map_phys_sg"`、
  `grep gpu_p2p Module.symvers`。

### 3.8 iommu_map -17 (EEXIST) + WARN：remote/local 两次 map 必须打在不同 tid 域（P3-27 发现，P3-28 修复）

- 现象（P3-27）：自动回退、GPU pin/SG 均成功
  （`gpu_va=0x120000010000 mapped_size=0x10000 entries=1 first_pa=0xa00356810000`），
  但随后在 `udma_iommu_local_map` 里 `iommu_map()` 返回 -17（EEXIST）：
  `WARNING ... io-pgtable-arm.c:367 arm_lpae_init_pte` → `UMMU: tid 141 map_pages failed ret=-17`；
  约 20s 后出现 CPU0 soft lockup（kworker deactivate_slab），rmmod bridge 挂起，sysrq 重启恢复。
- 根因：标准 host 路径对同一段注册会做两次映射，但落在**两个不同的 tid 域**：
  - remote map：`udma_ioummu_map(ctx->mm, UMMU_INVALID_TID, tid, ...)` → 域由 **r_tid=tid**
    （token 的 tid，`ummu_core_get_device(global_core_device, tid)`）解析；
  - local map：`udma_ioummu_map(ctx->mm, ctx->tid, UMMU_INVALID_TID, ...)` → 域由
    **l_tid=ctx->tid**（`ctx->ummu_dev`，`ummu_core_alloc_separate_tdev()` 的独立 tdev）解析；
  - 两域不同（host -M cpu 路径正常即证明，否则 host 路径也会 EEXIST）。
  - 我们的自实现 `udma_ioummu_map_phys_sg(ctx,...)` 图省事对 remote/local 都用了
    `iommu_get_domain_for_dev(ctx->ummu_dev)` → remote 成功、local 同域同 iova → EEXIST。
- 修复（镜像 GDR 内核 `ummu_sva_matt_map_phys_sg` 与 `ummu_sva_matt_map`）：
  - `udma_common.c`：`MODULE_IMPORT_NS(UMMU_CORE_INTERNAL);` +
    `extern struct ummu_core_device *global_core_device;`；
    `udma_gpu_get_domain(tid)` = `ummu_core_get_device(global_core_device, tid)` →
    `iommu_get_domain_for_dev`（用 `ummu_core_put_device` 配对）；
    `udma_ioummu_map_phys_sg(u32 l_tid, u32 r_tid, prot, addr, sgt)` /
    `udma_ioummu_unmap_phys_sg(u32 l_tid, u32 r_tid, addr, size)`：
    l 先映射、r 后映射（r 失败回滚 l）；每域内逐 sg 用 `iommu_map` +
    `(prot & ~IOMMU_CACHE) | IOMMU_MMIO`；日志带 tid。
  - `udma_segment.c`：remote map/unmap 用 `(UMMU_INVALID_TID, tid)`，
    local map/unmap 用 `(ctx->tid, UMMU_INVALID_TID)`（与 host 路径调用完全同构）。
- 备注：no-panic 风险提示——若下次仍见 `WARNING/io-pgtable-arm` 不要 rmmod，直接重启取证；
  soft lockup 疑为该异常路径连带副作用（先看消除 EEXIST 后是否消失）。

### 3.9 P3-28 整机失联（无日志）：分域修复后跑 -M npu 直接硬挂约 8 分钟后自重启

- 现象（P3-28）：分域修复编译/加载/bridge 注册全部正常；node3 target 就绪后
  在 node5 跑 `urma_perf -M npu -T 1 -b 1 -o 4096 -t 10`（timeout 30），
  输出到 `falling back to urma_register_seg` 后 **整机失联**（ping/ssh 全断，
  node3 ping 也不通），约 7~8 分钟后自行重启；dmesg/plog/journal/pstore 全空，
  无法判定 EEXIST 是否已修，也无法判断挂在注册阶段还是首次 WR 数据面。
- 外部处置（P3-29 / #144）：
  1. 先建取证：netconsole 到 node3（UDP）＋ 磁盘 `dmesg -w` 实时落盘 + 0.5s
     sync ＋ 运行时 `softlockup_panic=1 / hung_task_panic=1 / panic=15`
     （缩短失联窗口；重启即复位）；
  2. udma 加阶段日志：`UDMA: GPU phys_sg map begin tid=%u domain=%px ...` /
     `... map ok tid=%u iova=... size=...`，区分 r_tid / l_tid 两个域；
  3. 用 **register-only 最小探针**（aclrtMalloc 64KB + urma_create_context +
     urma_register_seg / unregister，无任何 URMA 连接/收发）把"注册/映射阶段"
     与"数据面阶段"切开；E0 过才跑完整 -M npu；
  4. 再次异常时不要 rmmod，直接重启后从 live log / netconsole 尾行判读最后阶段。

### 3.10 P3-29 探针成功后的新问题：64KB 取整越界 pin → hal refcount underflow + 回调 UAF

- 现象（P3-29 E0，register-only 探针，成功注册/注销后崩溃）：
  - `[GPU-TRACE] GPU P2P pin + SG build OK gpu_va=0x120000010000 mapped_size=0x20000 entries=2`
    而探针 aclrtMalloc 的 64KB 实际在 `[0x120000018000, 0x120000028000)`（仅 4KB 对齐）；
  - 两次 `phys_sg map begin/ok`（tid=1045 / tid=141）成功、域不同 → -17 EEXIST 已修复；
  - unregister 时 `refcount_t: underflow; use-after-free`：`pma_mem_node_put [asdrv_svm]
    ← hal_kernel_p2p_put_pages ← npu_put_pages ← udma_gpu_unpin_seg_pages ← udma_unregister_seg`；
  - 2s 后 asdrv_svm 异步回调 udma 的 free_callback（seg 已被 kfree → UAF 读）；
  - 随后 Oops：`__ubase_alloc_cmd_mailbox+0x1c`（NULL+0x26a8）← modify_jfr_context ←
    udma_modify_jfr_to_error ← udma_destroy_jfr_batch ← uburma_free_jfr_batch ←
    uburma_mmu_release ← exit_mmap ← svm_task_ctx_release [asdrv_svm]（kworker）→ panic。
- 根因：
  1. udma_gpu_pin_seg_pages 沿用 NVIDIA 的 64KB 对齐，把 pin 范围扩成 128KB，
     前后各越界 32KB（超出 aclrtMalloc 分配）→ asdrv_svm pma 节点 refcount 失衡；
  2. udma 把 seg 指针作为 hal 回调 data，而 seg 在 unregister_seg 就 kfree 了；
  3. ubase Oops 疑似 refcount UAF/内存破坏的连带结果（探针也未删 urma context）。
- 修复（doc/agents/）：
  - `udma_gpu_p2p.c`：pin 改 **4KB 精确范围**（`PAGE_MASK`/`ALIGN(...PAGE_SIZE)`）；
    provider 页大小支持 4KB（`NVIDIA_P2P_PAGE_SIZE_4KB`）与 64KB；
    `entries*page_size == mapped_size` 校验。
  - `udma_npu_bridge.c`：暴露 4KB 原生页（entries=len/4KB，pages_info[i].pa）；
    hal 回调改为桥接自己的 `npu_hal_free_cb` + 自有 state（`force_freed` 时跳过
    hal_put；state 不在 release 释放防晚到回调 UAF；不把 udma seg 交给 hal）。

### 3.11 P3-36/37：HAL 2MB 大页导致 bridge 注册 -22 → bridge 支持任意 2^n hal page_size

- 现象（P3-36 真 NDR 探针首跑）：`aclrtMalloc(2MB, HUGE_FIRST)` 时
  `hal_kernel_p2p_get_pages` 返回 `page_size=2097152`；npu_bridge 原本要求
  `page_size==4KB` → `unexpected hal page_size 2097152` → 注册 -22；
  改 1MB 分配（hal 返回 4KB 页）即通。
- 修复（`doc/agents/npu_bridge/udma_npu_bridge.c`）：接受任意 2^n 且 ≥4KB 的 hal
  page_size；hal 页 ≥64KB 且 va/len 64KB 对齐时把 hal 页切成 **64KB** 个 SG 条目
  （2MB 页→32×64KB；udma_gpu_p2p 支持 64KB page_table），否则切 4KB；保留 va/len
  对齐校验与自有回调/force_freed 逻辑。
- 预期行为说明：每次 HBM 注册 dmesg 出现 tid=1045（r_tid=token tid 远端域）与
  tid=141（l_tid=ctx->tid 本地域）各一次 `phys_sg map begin/ok` —— 是 P3-28 分域
  设计，属正常，不是重复映射。
- P3-36 真 NDR 时延（node3 DRAM → node5 HBM，1MB HBM，10000 次，verify ok）：
  read 4K avg 2.836 / p50 2.840 / p99 3.209 / p99.9 3.440 / p99.99 15.340 us；
  read 64K 3.627/3.610/4.040/4.400/14.750；write 4K 2.823/2.800/3.050/3.500/26.279；
  write 64K 5.104/5.100/5.360/8.160/26.700（host 基线 read4K 2.893 / read64K 4.188）。
- P3-37 复测通过（bridge 支持大页后）：2MB HBM（ptr 64KB 对齐）→ 64KB 切块 entries=32、
  16MB → 64KB 切块 entries=256，均无 `unexpected hal page_size` / -22，verify ok；
  1MB（ptr 未 64KB 对齐）→ 4KB 切块 entries=256（回归一致）。NDR 时延：2MB read4K avg 2.398 /
  read64K 4.096；16MB read4K 2.344 / read64K 4.171；1MB read64K 3.702 us（同批对比：64KB 切块
  read64K ≈4.1us vs 4KB 切块 ≈3.7us，差异来源待考）。NDS `-M npu` 冒烟（T1 b1 4KB read）通过：
  p50 79.680 / p99 350.720 / p99.9 529.920 / p99.99 4218.880 / max 13947.750 us，无 WARN/Oops；
  HBM 注册映射 `mapped_size=0x1000 entries=1`（4KB 分配）。

---

## 4. 修改文件清单（相对 SP5 官方 udma）

| 文件 | 改动 |
|---|---|
| `udma_gpu_p2p.c / .h` | 新增（GDR gpu_p2p ops 框架 + pin/unpin + SG 构建；`udma_gpu_p2p_available()`） |
| `udma_nv_p2p_bridge.h` | 新增（`struct udma_gpu_p2p_ops`、`udma_register_gpu_p2p_ops/unregister` 声明） |
| `udma_safe_mode.c / .h` | 新增（从 SP5 父提交恢复的 pre-merge mbox-over-cmdq 实现） |
| `udma_segment.h` | 加 `is_gpu_seg`、`struct udma_gpu_p2p_mem gpu` 等字段 |
| `udma_segment.c` | GPU 分支（pin/unpin/map/unmap）+ 自动回退 + ucmd 标记解析 + CTP 改动不涉及 |
| `udma_common.c / .h` | `udma_ioummu_map_phys_sg/unmap_phys_sg` 自实现（iommu_map + IOMMU_MMIO） |
| `udma_main.c` | `#ifdef HW_CAP_CONT_HINT` 兼容；safe_mode init/uninit 恢复 |
| `udma_dev.h` | `mbox_over_cmdq_info` 字段 |
| `udma_cmd.c` | `udma_post_mbox_over_cmdq` 改回本地 safe_mode 版本 |
| `udma_eq.c` | 去 CTP case/helper；CRQ 加回 `UBASE_OPC_PROXY_TO_UDMA`；include safe_mode |
| `Makefile` | 加 `udma_gpu_p2p.o udma_safe_mode.o`；`NV_P2P_HEADER_PATH` |

---

## 5. 验证判据（P3-27 及以后沿用）

1. 编译：`make -C .../build M=$PWD CONFIG_UB_UDMA=m NV_P2P_HEADER_PATH=/root/npu_bridge modules` 成功，
   `udma.ko` 含 `udma_register_gpu_p2p_ops` 等符号；
2. 加载：`modprobe udma` 成功，`/proc/kallsyms` 可见 `udma_register_gpu_p2p_ops`；
3. bridge：`insmod udma_npu_bridge.ko` 后 dmesg 出现
   `npu_bridge: registered NPU HBM peer-memory provider`（及 `UDMA: GPU P2P ops registered`）；
4. `-M npu -T 1 -b 1 -o 4096 -t 10`：
   - dmesg 出现 `host pin failed (-22), retry as peer-memory via gpu_p2p provider`
     → `[GPU-TRACE] GPU P2P pin + SG build OK: gpu_va=... mapped_size=... entries=... first_pa=...`；
   - 无 `-22 / IOMMU map failed / failed to get first physical page`；
   - `Preflight NPU WRITE+READ verification passed`，completed/errors 正常；
5. 进阶：`-b 8 -o 4096 -t 10`、`-o 65536`；`-M cpu` 回归不退化；
6. 性能期观察：跑前/跑中 `npu-smi info`（防类似 GPU 直写 DMA 引起降频）。

---

## 6. 当前状态（2026-12-29，P3-37 后）

**里程碑：node5（950PR/PCIe）HBM 直通已跑通**（两节点、真盘 /dev/nvme0n1、URMA eid_index=6）：

- 链路：udma.ko（SP5 官方 udma + gpu_p2p 补丁，4KB 精确 pin、按 l_tid/r_tid 分域映射、IOMMU_MMIO）
  + udma_npu_bridge.ko（4KB 原生页、自有回调加固）→ `-M npu` 预检通过、全零错误。
- P3-30 数据（node3↔node5，真盘）：

| 用例 | completed | errors | 带宽 | IOPS | avg |
|---|---:|---:|---:|---:|---:|
| -M npu -T1 -b1 -o4096 -t10 | 117351 | 0 | 45.84 MiB/s | 11735 | 84.835us |
| -M npu -T1 -b8 -o4096 -t10 | 458259 | 0 | 178.81 MiB/s | 45774.6 | 164.329us |
| -M npu -T1 -b8 -o65536 -t10 | 414272 | 0 | 2589.16 MiB/s | 41426.6 | 183.259us |
| -M cpu -T1 -b8 -o4096 -t10（回归） | 484862 | 0 | 189.28 MiB/s | 48456.3 | 158.024us |

- 全程 dmesg 干净（map begin/ok 36/36 成对，无 refcount/回调/WARN/Oops/iommu 错误）。
- 状态：updates/udma.ko（md5 d9278b46…）已加载；npu_bridge 需手工 insmod（重启后不自动）；
  ubdevshm 需手工 modprobe 才 ACL 正常。
- P3-31 补充结果（写方向矩阵，全部零错误/预检 passed）：
  - T1 b1 4KB avg/p99 = 80.906/97.920 us；T1 b8 4KB = 159.288/215.040 us；
  - T1 b1 64KB = 94.374/322.560 us；T1 b8 64KB = 175.918/227.840 us（复测 177.374/229.120）；
  - T4 b8 64KB = 352.056/478.720 us（4 worker 零错误）；npu-staged T1/T4 b8 64KB = 184.005/311.040、294.187/478.720 us；
  - -M cpu T1 b8 4KB = 156.046/213.760 us；
  - 持续 DMA：功耗 200→246~257W、温度 51-52C、Aicore Usage 0%（DMA 不经 AICore）、无降频；
  - rmmod/insmod udma_npu_bridge 干净；dmesg map begin/ok 184/184。
- P3-32~33 已补齐读方向时延矩阵与 p99.99（见 §7）。
- 兜底基线：`-M npu-staged` 真盘两节点 T4 64KB **3865 MiB/s**。
- P3-32~33 读方向时延矩阵与 `-l 262144` 复测：`-M npu` 读 T1 b1 4KB p50 78~81us / p99 260~351us；
  p99.99 5~18ms、max 24~510ms（T4 max 2.17s）；`-M cpu` 同样存在、`-l` 不消除 → 长尾非直通/非盘慢区。
- P3-35~37 真 NDR：urma_perftest host→host 基线 read 4K/64K avg 2.59/3.91us；自研 p336 探针
  node3 DRAM → node5 HBM read 4K avg 2.34~2.84us / 64K 3.63~4.17us（verify ok）；bridge 大页支持
  复测通过（见 §3.11）。
- P3-38 长尾初分层：换核（core4/core8）与默认核 p99.99 均 ~4.1~4.4ms、-M cpu 同样有（4.2ms）→
  与 node5 调度/IRQ、HBM/NPU 无关；10s→30s p99.99 3.79~4.16ms 持平、max 12.2ms→187ms → 随机偶发长尾。
- P3-39 长尾分层第二批：node3 裸盘 O_DIRECT 4KB 单在途读 p99.99 68us（无毫秒长尾；S.M.A.R.T. 健康）；
  node3 常态 loadavg 3.3~4.6 为平台组件，P3-38 上升系 target reactor_0 本身 → SSD/块层排除。
- P3-40 target/URMA 侧停顿取证：target rx trace 39038 行中 6 行 >500us（4.1~10.0ms，均 op=2 4KB），
  initiator 发包 submit->send_end 全程 <=81us、无 >500us；initiator 与 target 离群一一对应
  → 长尾在 target 服务段 parse->rsp 内部（peek->parse 最大 14.8us 已排除）。
- P3-41 阶段归因：4 笔 >500us 长尾全部由 target W9（exec→cpl，bdev/SSD 等待）独占 1781.7/2599.2/3203.5/4160.4us
  （占 98.9~99.9%），其余阶段 <=18.7us；全部 47075 条 w9 avg 59.8 / p99 71.2 / p99.99 174.8 / max 4160.4us；
  w10 偶有 238/392us；run2/4/8 有 3.4~12.1ms initiator-only 超出（target trace 无对应行）→ 均指向
  「node3 target reactor 线程被抢占/停顿」假设。
- P3-42 reactor 抢占验证：场景 A（-m 0x3，core0/1）nonvoluntary +15403/+24488、9 条 >500us（1.1~8.1ms，
  多在 wpush、1 笔 w9）、t10 p99.99 8151/max 22053us；场景 B（空闲核 -m [17,49]）nonvoluntary +5323/+438、
  **0 条 >500us**、total max 117.6us、t10 p99.99 389/max 427us → target reactor 被 CPU 抢占是 target 侧
  多毫秒长尾主因（DPDK RTE_MAX_LCORE=128：只能用 <128 的核；-m 支持 [c1,c2] 列表语法）。
  另：-t 1 短跑基线（avg 205~318us）明显差于 -t 10（avg 84.5~98.5us）→ 有 ~1s 预热效应，正式数据用 -t 10+；
  之前“开 trace 变差”即 -t 1 短跑效应。
- P3-43 干净基线（target 空闲核 [17,49]、无 trace）：b1 4K t10 p99.99 409.6/272.6us、max 0.44~1.02ms；t30
  p99.99 386.6/max 563.2us；64K p99.99 737.3us；-M cpu p99.99 450.6us → 多 ms 长尾消失。node5 initiator 换
  空闲核（core8/16）nonvoluntary +1186→+9~+128/6s 但尾部不变（p99.99 422~440us）→ initiator 抢占非残余主因。
  🆕 新问题：-b8 4K/64K 出现 ~510ms 单点（509.68/514.21ms，p99.99 仅 443/532us）；历史 b8/T4 max 也是 505~513ms。
- 完整长尾排查与修复记录（P3-32→P3-43）：`doc/nds_long_tail_fix_2026-12-29.md`（根因/时间线/修复约定/前后数据/踩坑/未决）。
- 性能基线总表（截至 2026-12-29）：`doc/nds_perf_baseline_2026-12-29.md`（NDR 裸URMA / NDS 裸SPDK / 裸盘本底 / GDR 对照边界 / 口径与坑 / 未决）。
- Mooncake NPU 适配可行性评估（2026-12-29）：`doc/mooncake_npu_feasibility_2026-12-29.md`（CUDA 依赖点清单 / 复用-改动矩阵 / 第一版 a 场景最小改动 / 风险）。
- P3-44 插桩（lib/nvmf/urma.c + lib/nvme/nvme_urma.c）：SPDK_URMA_SLOW_US 阈值触发 per-I/O SLOW_IO 打印
  （target 带 w4/w9/wpost/wpush/w10；initiator 带 total/submit_to_sendend）→ 归因 510ms 单点 + TCP RetransSegs 计数。
- P3-45（NDR 大包口径对齐 GDR）：探针扩 4MB/8MB + seq/rand，1/1，HBM 直连 vs host 对照，字段
  avg/p50/p90/p99/p99.9/p99.99（用户要求先看 NDR 整体水平、按 GDR/GDS 的 abcd 4/8MB 顺序/随机口径）。
  P3-46 完成 GDR shuffle_seed 版（N=402,600 keys=1.5358TiB 放 node3 DRAM，seq avg 124.081 / rand 123.555us，
  p99.99 141~142us，wrap=1）；⚠ avg 比 P3-45 85.6us 高 45%（min 仍 85.5us，N=1024 也是 123.5us）→
  P3-47 定位：NUMA/页面分布（p346 64 子进程填充）vs HBM 缓冲 4MB/64MB vs 代码差异。

---

## 7. P2P 内核进展记录（后续追加）

| 日期 | 批次 | 内容 | 结果/结论 |
|---|---|---|---|
| 2026-12-26 | P3-19 | 两节点 -M npu 连接通、HBM 直通注册失败 | RA 128103 + UDMA -22；-M npu-staged 三组全通 |
| 2026-12-26 | P3-20 | RA 128103 调查 | HDC opcode 56；hdcType 0~32 全无效；libnds 无 |
| 2026-12-26 | P3-21 | 设备侧根因 | `rs_urma_get_device_list` ENODEV → PCIe 形态无 UB 端点；ACL/SVM seg 卡 UDMA -22 |
| 2026-12-26 | P3-22 | peer-memory 符号查证 | asdrv_svm 有 hal 符号；in-tree udma 无 gpu_p2p ops |
| 2026-12-26 | P3-23 | SP4 源码编译 | 失败：缺 ummu `_phys_sg` + ubus trace 头 → 改 SP5 官方 udma 基线 |
| 2026-12-26 | P3-24 | SP5 源码编译 | 停 `HW_CAP_CONT_HINT` 未声明（SP5 12-18 新增；node5 较旧）→ #ifdef 置 false |
| 2026-12-26 | P3-25 | make -k | 18/20 过；剩 `ubase_post_mbox_over_cmdq`、`CTP_RQE` 两处 → 恢复 safe_mode + 去 CTP |
| 2026-12-26 | P3-27 | ubase 兼容 + IOMMU_MMIO 对齐后复编/加载/验证 | 编过、udma+ npu_bridge 加载成功；自动回退 + GPU pin/SG 成功；iommu_map -17 EEXIST（remote/local 同域 bug）+ WARN/soft lockup 已重启恢复；-M cpu 回归 483030/0 |
| 2026-12-28 | P3-28 | phys_sg 按 l_tid/r_tid 分域映射修复 + 重编/替换/验证 | 编译/加载/bridge 注册全通过；跑 -M npu 后 node5 整机失联约 8 分钟自重启，日志全丢、挂点未知 |
| 2026-12-28 | P3-29 | 带外日志 + 阶段日志 + register-only 探针隔离 | 探针注册/注销成功、两次 map ok（-17 已修）；暴露 64KB 越界 pin → hal refcount underflow + 回调 UAF → ubase Oops/panic |
| 2026-12-28 | P3-30 | 4KB 精确 pin + npu_bridge 4KB 页/回调加固 → 重编重载 → E0 复测 → E1 -M npu | ✅ E0 干净通过（entries=16、精确范围）；-M npu 全通过：b8 64KB 2589 MiB/s、41.4k IOPS、零错误；-M cpu 回归正常；无 WARN/Oops |
| 2026-12-28 | P3-31 | 复位 sysctl + 写方向稳定性/回归矩阵 + 直写 vs 中转对照 + NPU 频率抽查 + rmmod/insmod | 全部零错误/预检通过；dmesg 干净（map 184/184）；持续 DMA 功耗 +45W、温度 51-52C、无降频；rmmod/insmod 干净 |
| 2026-12-28 | P3-32 | 读方向（-w read）时延矩阵 + p99.99 | 8 条全通零错误/预检 passed；读 avg 92~177us（T1），T4 502us；p99.99 长尾 5~8ms（-M cpu 也有 → 非直通特有，疑盘开头慢区） |
| 2026-12-28 | P3-33 | 读 -l 262144 复测 + 写方向补 p99.99 | -l 未消除长尾（p99.99 8~28ms，T4 max 2.17s），-M cpu 同样存在、w2=w3 → 非直通/非盘慢区 |
| 2026-12-28 | P3-34 | 长尾初步分层（换核+target采样） | 暂缓（用户转 NDR 优先） |
| 2026-12-28 | P3-35 | NDR 勘查 + urma_perftest host-host 基线 | node3 确认无 NPU；纯内存 RDMA read 4K/64K avg 2.59/3.91us；工具无 HBM 选项 |
| 2026-12-28 | P3-36 | 自研 NDR 探针（node3 DRAM↔node5 HBM） | 全通 verify ok；真 NDR HBM read 4K/64K avg 2.836/3.627us；发现 2MB hal 大页被桥拒 -22 |
| 2026-12-29 | P3-37 | bridge 支持 2MB hal 大页 → 重编 → NDR 2MB/16MB 复测 + NDS 冒烟 | ✅ 2MB/16MB 注册通过（64KB 切块 entries=32/256）；NDR read4K avg 2.34~2.40us、read64K 4.10~4.17us；NDS 读 T1b1 4KB p50 79.68 / p99.99 4218.88us；无 WARN/Oops |
| 2026-12-29 | P3-38 | NDS 读长尾初分层：initiator 换核/重复/时长对照 + node3 target 只读采样 | 换核/core 与 -M cpu 均 ~4.1~4.4ms（p99.99 不变）；30s max 187ms；排除 node5 调度/IRQ；node3 采样 loadavg 5.1→9.0 待核实 |
| 2026-12-29 | P3-39 | 长尾分层第二批：node3 裸盘 O_DIRECT 4KB 单在途读探针 + node3 负载核实 | 裸盘 p99.99 68us / avg 9.7us，无毫秒长尾（仅冷启动一次 6.5ms）；SMART 健康；node3 loadavg 3.3~4.6 为平台组件 → SSD/块层排除，长尾在 target/URMA/initiator 路径 |
| 2026-12-29 | P3-40 | 长尾分层第三批：target/URMA 侧停顿取证（SPDK_URMA_TRACE=1 per-I/O trace + target 分阶段 dump） | 6/39038 行 target service 4.1~10.0ms，initiator 发包 <=81us、离群一一对应 → 长尾在 target 服务段 parse->rsp 内（peek->parse 干净）；exec(SSD) 占 82~85%；开 trace 基线整体变差（待查） |
| 2026-12-29 | P3-41 | rx trace 增加 exec/cpl/push/rsp0 时间戳 → 重编 nvmf_tgt → 12 轮复测，把 >500us 归因到具体阶段 | ✅ 4 笔 >500us 长尾全在 target W9(exec→cpl) 1.8~4.2ms；w9 avg 59.8/p99.99 174.8us；其余阶段 <=18.7us；run2/4/8 有 3.4~12.1ms initiator-only 超出（无 target 对应行） |
| 2026-12-29 | P3-42 | 长尾主因取证：reactor 核归属/ctxt_switches + 换空闲核(-m)复测 | ✅ 主因坐实：默认核 -m 0x3 9 条 >500us（1.1~8.1ms，多在 wpush）、t10 max 22053us；空闲核 -m [17,49] 0 条 >500us、max 117.6us、t10 p99.99 389us；nonvoluntary +15k/+24k→+5.3k/+438 → reactor 被 CPU 抢占是 target 侧长尾主因 |
| 2026-12-29 | P3-43 | 修复确认+干净基线：target 空闲核无 trace 复测矩阵 + node5 initiator 换空闲核对照 | ✅ b1 4K t10 p99.99 273~410us / max 0.44~1.02ms（多 ms 长尾消失）、t30 稳定；-b8 出现 ~510ms 单点（509.68/514.21ms）；initiator 换空闲核 nonvoluntary 大降但尾部不变 |
| 2026-12-29 | P3-44 | -b8 510ms 单点归因：新增 per-I/O SLOW_IO 日志（target 分阶段+initiator）→ 重编 nvmf_tgt/urma_perf → b8 复测 + TCP 重传计数 | ⏳ 待回执 |
| 2026-12-29 | P3-45 | NDR 4MB 1/1 顺序/随机读（实际按补充1 64MB/16槽版） | ✅ seq avg 85.597/p99.99 94.747µs；rand avg 85.563/p99.99 92.647µs；≈49GB/s≈400G线速98%；无多ms长尾；4MB 单WR 1SGE 成功 |
| 2026-12-29 | P3-46 | P3-45 补做：GDR shuffle_seed 口径（N=402,600 keys/1.5358TiB）4MB 1/1 顺序/随机各 60s | ✅ seq avg 124.081/p99.99 142.187µs；rand avg 123.555/p99.99 141.066µs；wrap=1；尾部收敛；⚠ 比 P3-45 的 85.6µs 高 45%（min 仍 85.5），待定位 |
| 2026-12-29 | P3-47 | NDR 4MB 124µs vs 85.6µs 差异定位：NUMA/内存放置归因 | ✅ 主因=server 内存类型：shmem/MAP_SHARED ~118~140µs vs 私有 anon ~85.4~86.0µs（同节点 c4c 85.603 vs c6 140.031）；NUMA 次要 +9µs；HBM 缓冲/数据集大小无关；node3 udmac0d1e2 在 NUMA1 |
| 2026-12-29 | P3-48 | NDR 正式口径定稿：私有 anon N/3=134,200 keys/524.2GiB 绑 node1；seq/rand 各 3 轮×60s + local/far anon 小对照 | ✅（3 轮均值/中位数）seq avg 85.635 / p99.99 92.808µs；rand avg 85.969 / p99.99 93.297µs；NUMA<0.2µs；fill 32 线程 6.2s；wrap=5（N/3 口径） |
| 2026-12-29 | P3-49 | NDS 裸 SPDK 4MB/8MB 1/1 顺序读：npu / npu-staged / cpu | ❌ 无数据：8 格全部被 urma_perf 预检拒（I/O > 131072）；根因 target URMA transport 默认 max_io_size=131072（lib/nvmf/urma.c:928，p308_tgt.json 未配）；client env 默认 131072 且受 min(local, remote) 压制 |
| 2026-12-29 | P3-50 | NDS 4MB/8MB 1/1 顺序读复跑（max_io_size=8388608 + client env） | ❌ 仍无数据：max_io_size 生效（RPC 确认 8388608）但 4MB 全 Verification WRITE failed、8MB 挂起 45s；根因 target nvmf_urma_post_data 只支持 iovcnt==1（urma.c:1515 -ENOTSUP），iobuf large_bufsize 默认 132KiB（>132KiB 拆多 iov）；分界 131072 可通（avg 101.184µs）/262144+ 失败 |
| 2026-12-29 | P3-51 | NDS 4MB/8MB 1/1 顺序读：--wait-for-rpc + iobuf_set_options(large=1024×8388608)+load_config 复跑 6 格 | ✅ 全通零错误：4MB 1/1 avg 1170.6~1180.0µs（npu×2/npu-staged/cpu，差<10µs；staged copy HtoD 367.9µs）；8MB 1/1 avg 1686.9（npu）/1713.0（cpu）µs；p99.99 4MB 1.72~2.12ms、8MB npu 4.71ms；⚠ 远高于 GDR 裸 SPDK 4MB 213/168.7µs 与 NDR 85.6µs（差额待拆） |
| 2026-12-29 | P3-52 | 拆解 NDS 4MB 1170µs：裸盘4MB/8MB楼板 + target breakdown + 128KB回归 | ✅ 裸盘 4MB avg 912.572µs / 8MB 1324.920µs（errors=0）；NDS 4MB 1168.6µs = 裸盘 + 软件/线 256µs（+28%）；target TOTAL 913µs（W9 SSD 820.1=89.8%、C2H push 85.55=9.4%、rsp 7.47=0.8%、parse 1.99µs）；8MB 1687 = 裸盘+362µs；128KB client 108.7 / target 39µs（无劣化）；**GDR 旧裸SPDK 4MB 168.7µs≈24.8GB/s 只能是 5盘RAID0 口径，单盘不可直比**；node3 dmesg 出现 12 条他人 URMA import-jetty 失败（非本批，未验证） |
| 2026-12-29 | P3-53 | 裸盘 64K/128K 本底（p339 单在途） | ✅ 64KB avg 21.341µs（p50 21.08, p99.99 186.2, max 5924）；128KB avg 33.768µs（p50 32.95, p99.99 258.4）；4KB 5s 对照 10.222µs；errors=0；node3 dmesg 他人 URMA import-jetty 失败行仍在（19:31，与本批无关） |
| 2026-12-29 | P3-54 | 同配置补齐 NDS 小/中 IO（P3-51 配置 + DUMP_SEC=5；4KB/64KB/128KB t10） | ✅ 4KB avg 90.290（p50 78.08, p99.99 409.6）；64KB 89.188（88.32 / 264.96）；128KB 103.426（99.2 / 814.08）；target TOTAL 22/28/39µs（W9 12.71/18.08/27.53、rsp ~7µs、push 2.16/3.53/4.80）；client−target ~68/61/64µs；软件增量 +80.07/+67.85/+69.66µs；与 P3-43 旧配置 4K 一致 → 新配置不改变小 IO |
| 2026-12-29 | P3-55 | 补 NDR 4MB 1/1 另两条路线：host 目的 + staged（#170 补充：N=125,000/488.3GiB 单 N1，因 node3 内存不足） | ✅ 12 轮 verify=ok：host seq avg 97.890 / rand 97.894µs（比 HBM 直连 +12µs/+14%）；staged read 97.59~98.07µs + copy 457~1480µs（波动大）→ total 555~1578µs（seq 均值 1169.4 / rand 695.2）；wrap 4 |
