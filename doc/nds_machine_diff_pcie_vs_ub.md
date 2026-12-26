# 机器差异导致两条技术路线：PCIe 连接 NPU vs UB 直连 NPU

**2026-12-26 · 关键问题记录**

> 背景：NDS（NPU HBM 经 URMA 直连远端 NVMe SSD）在 133 上验证通过的是 **UB 直连形态**的 NPU。
> 换到自有机器 node5（Ascend 950PR，PCIe 5.0 x16 线连接）后，同一个"把 HBM 注册成 URMA 可达内存"的目标
> 必须走**完全不同的一条路**。本文记录这个分叉的判据、排障脉络与当前卡点。

---

## 一、一句话结论

**机器/连接形态决定 HBM 走哪条 URMA 注册路线：**

| | 133（GBT/UB 直连形态） | node5（PCIe 线连接形态） |
|---|---|---|
| NPU | Ascend 950DT | Ascend 950PR（957b） |
| NPU 与主机连接 | UB 直连（NPU 是 UB 网络端点） | 用户插 PCIe 5.0 x16 线（`19e5:d806` 32GT/s x16） |
| 系统里是否有 `/sys/bus/ub` | 有（UB 设备枚举） | 有（PCIe 形态下也存在 → 安装脚本误判） |
| HCCP 能否枚举 NPU 的 URMA eid | 能（16 个 eid） | 不能（设备侧 `rs_urma_get_device_list` ENODEV） |
| HBM 注册路线 | **路线 A：RA/HCCP + libnds 注册** | **路线 B：peer-memory（udma gpu_p2p ops + npu_bridge + asdrv_svm hal_kernel_p2p）** |

**路线 A 在 node5 上结构性不可用（不是参数/开关问题）；路线 B 是 node5 唯一可行路径。**
当前卡点：node5 内核自带的 `udma.ko` 没有导出 `udma_register_gpu_p2p_ops`（缺 gpu_p2p 框架），
需要从带 gpu_p2p 补丁的 urma_driver 源码重编 `udma.ko`。

---

## 二、两条路线是什么

### 路线 A：RA/HCCP + libnds（UB 直连形态，133 验证通过）

```
HBM ──RA/HCCP + libnds──▶ URMA seg（RA 域 eid）
          │
          └─ 依赖：NPU 是 UB 网络端点，HCCP 能通过 HDC 查设备 eid 列表
```

- 133 上 Phase 2 全程用的就是这条路（P2-17/18 逐字节验证、P2-25 RA jetty ready）。
- 依赖 NPU 侧 `libnds`（或 RA/HCCP 的 `RaGetDevEidInfoNum`/`RaCtxInit` 等）返回可用 eid。
- **前提：NPU 有 UB/URMA 端点。**

### 路线 B：peer-memory / npu_bridge（PCIe 连接形态，node5 需要）

```
SPDK urma_perf 注册 HBM（nvme_urma_common.c:472 cfg.is_gpu_seg=1）
        │
        ▼
udma.ko 的 gpu_p2p 路径：g_gpu_p2p_ops->get_pages(...)   ← 由 provider 注册
        │
        ▼
udma_npu_bridge.ko（模块 init 时调 udma_register_gpu_p2p_ops 注册）
        │
        ▼
asdrv_svm.ko 导出：hal_kernel_p2p_get_pages / hal_kernel_p2p_put_pages
        │
        ▼
HBM 物理页（4KB 页按 64KB 连续分组 → nvidia_p2p_page_table 布局）
        │
        ▼
URMA seg 注册成功 → 远端 WR 直达 HBM
```

- 这是 NVIDIA `nvidia-peermem` 模式在昇腾上的对应物（ib_core ↔ nvidia-peermem 的注册函数指针模式）。
- 源码位置：仓库 `doc/agents/npu_bridge/`（`Makefile`、`nv-p2p.h`、`udma_gpu_p2p_ops.h`、`udma_npu_bridge.c`）；本地 `D:\NDS\urma_driver\npu_bridge\`。
- 需要两个条件同时成立：
  1. **provider 侧**：`asdrv_svm.ko` 导出 `hal_kernel_p2p_get_pages/put_pages` —— ✅ node5 有（P3-22 确认，带 ksymtab/crc）。
  2. **consumer 侧**：`udma.ko` 导出 `udma_register_gpu_p2p_ops/unregister` 并实现 `is_gpu_seg=1` 路径 —— ❌ node5 in-tree `udma.ko` 没有（P3-22 确认）。

---

## 三、关键问题与解决脉络（时间线）

### 问题 1：node5 ACL 起不来（507033）

**现象**：ACL 初始化失败 507033；`asdrv_ub` 的 `msg_dev` 为空。

**排障链**：
1. `msg_dev` 空 ← `pair_info` 查询返回 -8（`UDMA_USER_CTL_QUERY_PAIR_DEVNUM`，service_type 0x2 / opcode 0x11，设备回 `resp_ret=8`）。
2. 一路排除 `dms` / `ub_feature` / `ubse` 等嫌疑（P3-15 全部证伪）。
3. **真根因**：这台 950PR 是 **PCIe 连接**（不是 133 的 UB 直连）；驱动安装脚本因 `/sys/bus/ub` 存在，
   仍按 `connect_type=ub` 编译了驱动（编出 `asdrv_ub`/`comm/ub`、`ENABLE_UBE` 打开、svm 编 `ubmm`）。
   PCIe 形态下应当 `connect_type=pcie`（编 `ubdevshm`，不编 `asdrv_ub/comm/ub`，`ENABLE_UBE` 关闭，svm 不编 `ubmm`）。
4. **修复**：`feature.conf` 改 `FEATURE_HD_CONNECT_IS_UB=n` → `connect_type=pcie`，
   dkms 重编（绕开 `run_driver_ko_rebuild.sh:195` 强制 ub 的逻辑）。
   → 设备链打通：`device count:1`、`wait_for_single_device_ready success`、`ube_mgmt pack upgrade success`；
   期间 `Invalid msg_dev` / `UBASE -8` / `trs alloc sq/esched -12` 全消失。

### 问题 2：ACL 卡 DMS token_val

**现象**：过了设备链，ACL 仍 507033：`_ascend_urma_get_token_val: Dms get unique token val failed (devid=0; ret=17)`。

**根因**：源码里 `devdrv_get_token_val()` 的 PCIe 实现
（`comm/pcie/host/devdrv_pci.c:1865 devdrv_pcie_get_token_val`）是 `-EOPNOTSUPP` 桩；
UB 实现 `ubdrv_get_token_val` 是 `ka_driver_get_random_bytes(token_val, 4)`。

**修复（补丁）**：该函数改为 NULL 检查 + `ka_driver_get_random_bytes(token_val, sizeof(u32)); return 0;`
→ dkms 重编 pcie 态 → **ACL 全通**：
`aclInit=0`、`aclrtSetDevice(0)=0`、`aclrtGetDeviceCount=1`、`aclrtMalloc=0`（ptr=0x120000018000）、
`SocName=Ascend950PR_957b`、plog ERROR=0。

**当前状态**：node5 保持 PCIe+补丁态（feature=n，md5 `57f6e45d…`）；备份在 `/root/p318_backup/` 等。

### 问题 3：两节点 `-M npu` 连接通，但 HBM 直通注册失败

两节点 URMA 本身已打通（`eid_index=6`、`SPDK_URMA_DEV_NAME=udmac0d1e2`、Port3↔Port3、真盘 `/dev/nvme0n1`）：
- `-M cpu` 两节点 ✅（188.69 MiB/s，b8 4096）
- `-M npu-staged` 两节点 ✅（T4 64KB 3865 MiB/s）
- `-M npu`（HBM 直通）：connect ✅，**HBM 注册 ❌**

#### 3.1 路线 A 在 node5 不可用：128103

调用链：`rtOpenNetService("--hdcType=18")` → `aclrtGetPhyDevIdByLogicDevId` → `RaInit`（OK）→
`RaGetDevEidInfoNum` → `libra_hdc` `RaHdcProcessMsg`（opcode `0x38`=56）→ **128103**（num=0）。

- `hdcType` 0..32 全试、`nic_position` 全试 → 无效（P3-20）。
- **设备侧根因**（P3-21）：设备侧 debug 日志 `rs_ub.c:48 RsUbGetDevEidInfoNum: rs_urma_get_device_list failed, errno:19`（ENODEV）
  → `rs_ctx.c:125 ret:-22` → host 侧包装成 128103。
- **定性**：PCIe 形态设备**没有 UB/URMA 端点**（133 UB 形态同调用有 16 个 eid）。
  RA/HCCP 路在 node5 上**结构性不可用**，不是开关问题；`libnds` 也确实不存在于 node5（P3-20）。

#### 3.2 ACL/SVM seg API 存在，但 HBM 注册被 UDMA -22 挡

- `libascend_hal` 导出 `ascend_urma_*` / `svm_urma_*`，`halMemRegUbSegment` / `MemUbTokenInfo(INFO=10)` 存在（P3-21）。
- 实测（aclrtMalloc 4096 HBM）：
  - 未加载 `ubdevshm` 时：`svm_urma_register_seg` → 65534/17（dmesg：Ubdevshm symbols not available）。
  - 手动 `modprobe ubdevshm` 后：`svm_urma_seg_local_register` → rc=8；dmesg：
    `UDMA: failed to get pmd / first physical page / user page -22 / IOMMU map failed -22 → ubcore_register_seg failed (udmac0d1e2)`。
- 与 SPDK fallback `urma_register_seg`（`is_gpu_seg=1`）失败**同因**：udma 把 HBM 当普通 user page pin → -22。
  **缺的是 udma 的 gpu_p2p provider（peer-memory）路径。**

#### 3.3 路线 B 查证（P3-22）

| 条件 | 结果 |
|---|---|
| `asdrv_svm.ko` 导出 `hal_kernel_p2p_get_pages` / `hal_kernel_p2p_put_pages` | ✅ 有（带 ksymtab/crc） |
| `udma.ko` 导出 `udma_register_gpu_p2p_ops` / `unregister` | ❌ 无（只有 `udma_register_npu_cb`/`unregister_npu_cb`；strings 0 命中 gpu_p2p/hal_kernel_p2p） |
| `udma_register_npu_cb` 是否就是 peer-memory 入口 | ❌ 不是：它是 `UDMA_USER_CTL_NPU_REGISTER_INFO_CB`（resource ratio 回调，xarray `npu_nb_table`），与 HBM page pin 无关 |
| node5 的 udma.ko 来源 | 内核 in-tree：`/lib/modules/.../kernel/drivers/ub/urma/hw/udma/udma.ko.xz` |
| node5 是否有 urma/udma 源码 | ❌ 无 |
| 本地 urma_driver 源码含 gpu_p2p 框架 | ✅ `urma/hw/udma/udma_gpu_p2p.c`（`UDMA_GPU_P2P_ENABLE` 默认 1，实现 `udma_register_gpu_p2p_ops`/`unregister`、`udma_gpu_pin_seg_pages` 等） |

---

## 四、路线 B 的修复方向

**目标**：在 node5 上得到带 gpu_p2p 的 `udma.ko`，再加载 `udma_npu_bridge.ko`，让
`urma_register_seg(is_gpu_seg=1)` 走通。

**关键点**：
1. `udma_gpu_p2p.c` 只在编译期读 `nv-p2p.h` 的结构体字段布局，**不链接任何 nvidia 符号**；
   所以没有 NVIDIA 显卡/驱动的机器也能编出带 `udma_register_gpu_p2p_ops` 的 udma.ko —
   只需提供 `nv-p2p.h`（仓库 `doc/agents/npu_bridge/nv-p2p.h` 已有）并注意
   `udma/Makefile` 在检测到 nv-p2p.h 时会把 `udma_nv_p2p_bridge.o`（链接 nvidia.ko 的桥）也加入 `obj-m` —
   node5 上没有 nvidia 符号，需要把这一行去掉，只编 `udma.o`。
2. 源码来源：本地 `urma_driver` 仓库（atomgit `TongX123/urma_driver_netlab` 的 `sp4_driver` 分支）已含
   `udma_gpu_p2p.c`（与 `doc/agents/npu_bridge/udma_gpu_p2p_ops.h` 的 ops 接口一致）。
3. 编译需 kernel-devel/build 与 `Module.symvers`；先只替换 `udma.ko`（`updates/` 覆盖，不动 `kernel/` 原文件），
   若符号/CRC 与 in-tree 栈不匹配再考虑整套 ub 模块一起替换；全程保留回滚路径。
4. 加载顺序：`asdrv_svm.ko` → `udma.ko`（带 gpu_p2p）→ `udma_npu_bridge.ko`（init 时注册 ops）。

**若路线 B 短期走不通**：保留 `-M npu-staged` 作为可用基线（两节点 3865 MiB/s），直通留待 udma 模块带 gpu_p2p 后。

---

## 五、当前可用基线（node3 ↔ node5，真盘）

| 配置 | 结果 |
|---|---|
| 两节点 URMA 通则 | `eid_index=6`（node3 target JSON + node5 `SPDK_URMA_EID_INDEX=6`）、`SPDK_URMA_DEV_NAME=udmac0d1e2`、Port3↔Port3、目标盘 `/dev/nvme0n1` |
| `-M cpu`，`-T 1 -b 8 -o 4096` | 483046 完成 / 0 错误，188.69 MiB/s |
| `-M npu-staged`，T1 b8 4096 | 106.96 MiB/s |
| `-M npu-staged`，T1 b8 65536 | 1457.32 MiB/s（复测 1428.20） |
| `-M npu-staged`，T4 b8 65536 | **3865.29 MiB/s**（61845 IOPS，avg 291.7us，p99 476.16us） |
| `-M npu`（HBM 直通） | 连接通，HBM 注册失败（本文件问题 3） |

---

## 六、教训

1. **机器/硬件连接形态是现场事实，必须以测试 agent 现场查证为准**，不能拿 133 旧机器的经验当默认前提
   （如 `/sys/bus/ub` 存在 ≠ UB 直连；PCIe 插入的 950PR 也会枚举出 ub 总线）。
2. **先判形态，再选路线**：133 的 RA/HCCP 路线依赖 NPU 的 UB 端点；PCIe 形态必须走 peer-memory（GDR 类）路线。
3. 排障顺序上，"设备链 → ACL → 内存注册"逐层推开，每层用设备侧/内核侧日志定位到具体失败点，
   而不是靠猜参数（hdcType 全试、feature 开关全试都被证伪，真正根因只有"连接形态"一个）。

---

## 七、补充（P3-23 之后）：SP4 源不能直接编 SP5 内核 → 换 SP5 源 + 自实现 phys_sg 映射

- node5 编译失败根因（P3-23）：`urma_driver sp4_driver` 源的 udma 硬编码
  `CONFIG_UMMU_MATT_PHYS_SG 1`，调用 `ummu_sva_matt_map_phys_sg()`；
  **SP5 内核（含 openEuler 官方 SP4/SP5）根本没有这个导出**（只有
  `ummu_sva_matt_map/unmap`）——它是 133 netlab 环境里的定制内核补丁。
  另外 SP5 的 udma API 已有重构（`udma_ioummu_map()` 多 mm 参数等），
  SP4 源整体对 SP5 头文件不兼容。
- 方案：以 **openEuler SP5 内核源码的 `drivers/ub/urma/hw/udma/`** 为基线
  （与 node5 in-tree udma 同源），移植 gpu_p2p 补丁（`udma_gpu_p2p.[ch]`、
  `udma_nv_p2p_bridge.h`、`udma_segment.[ch]` 分支、Makefile）。
- 关键适配 1（替代缺失的 `ummu_sva_matt_map_phys_sg`）：在 udma 内用
  `iommu_get_domain_for_dev(ctx->ummu_dev)` + `iommu_map()/iommu_unmap()`
  按 `sg_dma_address` 逐 64KB 映射（HBM 物理页 sgt：`sg_page=NULL`，
  `sg_dma_address=PA`），走 SP5 已导出 GPL 符号。
- 关键适配 2（用户态标记）：node5 的 SPDK 用系统 CCDK `liburma`（不认识
  umdk 扩展字段 `is_gpu_seg`，不会通过 `udrv_data` 传标记）→ udma 里增加
  **自动回退**：普通 host pin 失败且已注册 gpu_p2p provider 时，把该段
  改走 `udma_gpu_pin_seg_pages()`（gpu_p2p ops → npu_bridge →
  `hal_kernel_p2p_get_pages`）。
- 产物：`doc/agents/sp5_udma_p2p/udma/`（SP5 udma 源 + gpu_p2p 补丁），
  指令 #139 / 批次 P3-24 下发 node5 编译替换验证。

---

## 八、补充（2026-12-26，GDR/GDS 交接资料）：phys_sg 的源头与关键属性

GDR/GDS 项目的交接文档（`D:\mooncake nof vsegment\GDR_GDS_项目交接_给NDR_NDS.md`）
指出：GDR 用的自定义内核 = `openEuler-24.03-LTS-SP4-gdr`
（<https://gitcode.com/HaoyuWang2001/kernel>，由同事提供），
`ummu_sva_matt_map_phys_sg` 正是在该内核的 `ummu-core/core_matt.c` 里加的
（`TONG @ HKSKR 2026-07-21 Patch for the IOMMU Support for GDR`）。
其 `sva_matt_inner_map_phys_sg()` 的核心做法：

```c
dev = get_sva_separated_dev(tid);            /* = ctx->ummu_dev (tdev) */
domain = iommu_get_domain_for_dev(dev);
iommu_prot = (prot & ~IOMMU_CACHE) | IOMMU_MMIO;   /* 关键：MMIO + 非缓存 */
for_each_sg(sgt->sgl, sg, sgt->nents, i) {
        pa  = sg_dma_address(sg);            /* sg_page == NULL，PA 在 dma_address */
        len = sg_dma_len(sg);
        iommu_map(domain, cur_iova, pa, len, iommu_prot, GFP_KERNEL);
}
```

→ NDS 在 SP5 上的自实现 `udma_ioummu_map_phys_sg()` 已按此对齐：
**必须 `(prot & ~IOMMU_CACHE) | IOMMU_MMIO`**（不是标准 host 路径的
`IOMMU_CACHE`），并按 GDR 校验 `sg_page==NULL`、len 非空、失败回滚。

其他可借鉴的 GDR/GDS 经验（后续测试用）：
- 直写 DMA 不经过计算核心，驱动可能误判空闲而降频/降功耗（NVIDIA 上 17s 后
  HBM 10251→405MHz）→ NDS 长跑时抽查 NPU 频率/功耗，防同类 DVFS 坑；
- 显存分配类型影响注册（VMM vs 普通 alloc 的 ctx 语义）→ NPU 侧核对
  aclrtMalloc/缓存分配器的差异；
- 单段 peer 注册上限/窗口（GPU 是 BAR1 限制）→ NPU 侧待探明单段上限；
- 测试门禁要"看计数不只看参数"（直写 staged_bytes=0 对应 NDS 的 is_gpu_seg/
  gpu_p2p provider 日志与 dmesg 无 host pin 成功路径）。
