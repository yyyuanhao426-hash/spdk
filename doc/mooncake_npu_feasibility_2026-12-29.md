# Mooncake NPU 适配可行性评估（2026-12-29）

> 目的：评估把 GDR/GDS 那套 Mooncake 应用栈（scenario a/b/c/d、`stress_cluster_bench`）搬到
> 我们的昇腾 950PR（node5，HBM 直通）+ node3（SSD/内存 provider）上，需要改哪些代码、哪些可直接复用，
> 以及第一版"a 场景直读（远端内存 → NPU HBM）"的最小改动清单。
> 参考仓库：本地 `D:\gds性能\repos\Mooncake`（分支 `nof-urma-v2-bench-merge` @ `d371e22`；
> GDR 部署分支 `supercache-snapshot-nof` @ `ed89beb7`）；本侧 SPDK fork `d:\NDS\spdk-urma`（`nds_v2`）。

## 0. 结论（TL;DR）

- **可行；不是从零开发**：Mooncake 主体（master / client / `stress_cluster_bench` / NoF-over-URMA 栈 / Transfer Engine UB transport /
  SPDK URMA 的 accelerator-memory provider 框架）都已具备；**Mooncake 已有一套 Ascend 适配（`USE_ASCEND`：`AscendAcceleratorDevice`）**，
  只是 GPU Direct 的两处数据面（Store NoF 的 CUDA memory domain、Transfer Engine UB 的 CUDA HBM/直写）还是 CUDA 专用。
- **主工作量**：把这两处 GPU Direct 的"设备内存分配 / 指针识别 / 拷贝 / 注册"从 CUDA 换成 Ascend ACL + 我们已有的
  `is_gpu_seg=1` + `udma`/`udma_npu_bridge` peer-memory 路径；以及解决构建/依赖（aarch64 无 CUDA、SPDK fork 的 NoF 分支合并）。
- **可直接复用的关键底座**：
  1. 我们的 SPDK fork 已有 `SPDK_NVME_URMA_MEM_NPU` 内存类型与 provider 回调框架（`include/spdk/nvme_urma.h`），且
     `lib/nvme/nvme_urma_common.c` 对非 HOST 类型在无 dmabuf 时直接走 `is_gpu_seg=1` 的 `urma_register_seg`；
     NDS/NDR 的 4MB/2MB/16MB HBM 注册与读写已验证该路径；
  2. `examples/nvme/urma_perf/urma_perf_npu.c` 里已有一个可跑通的 **NPU memory provider** 实现样例（pin/unpin + peer-memory）；
  3. Mooncake 侧 `mooncake-store/src/device/ascend_accelerator_device.cpp` 已实现 `aclrtPointerGetAttributes` /
     `aclrtMemcpy` / `aclrtMallocHost` 等基本 abstraction；`Transfer Engine` 的 URMA 段注册已支持 `is_gpu_seg`
     （`urma_endpoint.cpp` 按 `UbMemoryRegionType::kGpu` 置 `is_gpu_seg=1`，无需改）。
- **估计改动面**：核心新增/修改约 10~13 个文件（Store 侧 6~7、Transfer Engine 3~4、bench 1、CMake 2~3），
  以分支条件和 NPU provider/allocator 为主，不触碰 Mooncake master/元数据/NoF 协议本身。
- **最大集成风险**：Mooncake 的 NoF 需要它自己那套 SPDK 分支（含 `lib/nof` / NoF target 等，我们当前 `spdk-urma` 树
  **没有** `lib/nof`）；而我们的 `MEM_NPU` provider 支持在 `spdk-urma` 分支上。c/d 场景（NoF）需要把两边合并：
  要么在 GDR 的 NoF SPDK 树里 backport 我们的 MEM_NPU provider 改动（少量），要么把 NoF 模块/NoF target 移植到我们的 fork。

## 1. 现状盘点：哪些已经有、哪些还是 CUDA-only

### 1.1 已有的 Ascend 基础（可直接用/小改）

| 已有物 | 位置 | 说明 |
|---|---|---|
| `AcceleratorVendor::kAscend` + `AscendAcceleratorDevice` | `mooncake-store/src/device/ascend_accelerator_device.cpp` | `USE_ASCEND/USE_ASCEND_DIRECT/USE_UBSHMEM` 下编译；`ProbeAvailable`（`aclrtGetDeviceCount`）、`QueryPointer`（`aclrtPointerGetAttributes` → `ACL_MEM_LOCATION_TYPE_DEVICE`）、`Copy`（`aclrtMemcpy` H2D/D2H/D2D/H2H）、`AllocatePinnedHost`（`aclrtMallocHost/aclrtFreeHost`） |
| `AcceleratorDevice` 基类 | `mooncake-store/include/device/accelerator_device.h` | 有 `ProbePointerStrict` 虚函数；**Ascend 实现未 override**（默认返回 `kNotDevice`）——NoF 严格探测会把 NPU HBM 当 host（必须补，见 §3） |
| `USE_ASCEND` 构建入口 | `mooncake-common/common.cmake` L88-90、L450-499；`mooncake-store/src/CMakeLists.txt` L520-527 | `USE_ASCEND=ON` 时定义宏、加 `$ENV{ASCEND_PATH}/include`、链接 `ascendcl`（只链到 `mooncake_store`/`mooncake_client`，transfer_engine 侧尚需补） |
| Ascend transport（HCCS 直连，非 UB） | `mooncake-transfer-engine/src/transport/ascend/ascend_direct_transport.cpp`（tent 另有 `tent/src/transport/ascend`） | 用于昇腾直连/HCCL 场景，**不覆盖**我们的 UB/URMA 数据面（我们的 a/b 走 `kunpeng_transport` UB transport） |
| SPDK URMA provider 框架 | `spdk-urma/include/spdk/nvme_urma.h` L14-21（`SPDK_NVME_URMA_MEM_NPU`）、L51-74（provider 回调）、L88-93（register/unregister） | 已预留 NPU 类型；provider 支持 `pin/unpin/export_dmabuf/get_segment_info/get_ra_jetty_info` |
| SPDK 注册实现 | `spdk-urma/lib/nvme/nvme_urma_common.c` L264-297、L398-533 | 非 HOST 类型：pin →（dmabuf 可选）→ `cfg.is_gpu_seg = (type!=HOST)` → `urma_register_seg`（kernel `udma` 走 `udma_npu_bridge` peer-memory）；无 provider/dmabuf 时按 `is_gpu_seg=1` 直接注册 |
| NPU memory provider 样例 | `spdk-urma/examples/nvme/urma_perf/urma_perf_npu.c` L1079-1284 | `g_npu_provider`（`type=SPDK_NVME_URMA_MEM_NPU`，pin 校验地址、unpin；无 dmabuf；`get_segment_info` 在无 libnds/RA 时返回 -ENODEV → SPDK 回退 `urma_register_seg` + `is_gpu_seg=1`，即 NDS/NDR 正在跑的实际路径） |
| URMA 段 `is_gpu_seg` | `mooncake-transfer-engine/src/transport/kunpeng_transport/urma/urma_endpoint.cpp` L330-400 | 已按 `UbMemoryRegionType::kGpu` 设 `seg_cfg.is_gpu_seg=1`、64KB 对齐；CMake 探针 `HAVE_URMA_SEG_CFG_IS_GPU_SEG`（`kunpeng_transport/CMakeLists.txt` L30-52）；**NPU 可原样复用**（我们 UMDK gds 分支支持该字段） |
| 已打通的内核/驱动侧 | node5：`udma.ko` + `udma_npu_bridge.ko`；`aclrtMalloc` HBM 经 peer-memory 直通 | NDS/NDR 已实测：2MB/16MB HAL 大页、64MB HBM 缓冲、4KB/64KB/4MB 读写均通过 |

### 1.2 还是 CUDA-only 的点（需要改）

**A. Store NoF GPU Direct（c/d 场景：NoF SSD → NPU HBM 直读）**

| 文件 | 行 | 现状（CUDA-only） | NPU 需要 |
|---|---|---|---|
| `mooncake-store/src/spdk/nof_memory_domain.cpp` | L21（`#include <cuda.h>` 在 `USE_NOF_GPU_DIRECT` 下） | 只 CUDA | 去掉/条件化 CUDA header；加 ACL/动态 dlopen |
| 同上 | L33-162 `NofCudaPin/Unpin/ExportDmabuf`、L164-170 `GetRegModeFromEnv` | CUDA 指针 context / `cuMemGetAddressRange` / `cuMemGetHandleForAddressRange` | 新写 NPU provider：pin 校验（`aclrtPointerGetAttributes` 或分配登记表）、unpin；无 dmabuf（AscendCL 无公开 dmabuf 导出）→ 走 `is_gpu_seg=1` peer-memory |
| 同上 | L191-202 `IsGpuDirectAvailable()` | 只认 `AcceleratorVendor::kNvidia` | 加 `kAscend`（NPU provider 可用时返回 true） |
| 同上 | L204-261 `GetOrCreateCudaDomain()` | 注册 `mooncake-cuda` provider、type `SPDK_NVME_URMA_MEM_CUDA`、domain `cuda:mooncake:<id>` | 加 `GetOrCreateNpuDomain()`：注册 `SPDK_NVME_URMA_MEM_NPU` provider、domain `npu:mooncake:<id>`（`spdk_memory_domain_create` 同款） |
| 同上 | L263-309 `ResolveBuffer()` | 仅 `kNvidia → kCuda`；其它厂商返回 `kNotSupported` | 加 `kAscend → kNpu`（枚举 `NofMemoryType::kNpu` 已预留，`nof_memory_domain.h` L38） |
| `mooncake-store/include/spdk/nof_memory_domain.h` | L34-41、L155-160 | `kNpu` 是占位；成员/计数名 `cuda_*` | 采用 `kNpu` 分支；统计字段可沿用（新增 npu 口径或文档注明 `cuda_io_*` 在 NPU 构建下表示 NPU I/O） |
| `mooncake-store/src/spdk/spdk_wrapper.cpp` | L472-529 `RegisterNofMemoryPool` | L499 只允许 `kHost/kCuda`；L502-503 映射 `SPDK_NVME_URMA_MEM_CUDA/HOST` | 允许 `kNpu` → `SPDK_NVME_URMA_MEM_NPU` |
| `mooncake-store/src/transfer_task.cpp` | L1152-1170；L1287-1296；L564-565 | `is_cuda_io = (type==kCuda)` 才附 `io_opts.memory_domain`；`OnIoSubmitted/Completed` 只统计 kCuda | `is_device_io = (type==kCuda || type==kNpu)`（或新增 NofMemoryType 判定 helper）；统计函数补 kNpu |
| `mooncake-store/src/real_client.cpp` | L4151-4180（NoF 直读） | L4167 仅 `info.type == NofMemoryType::kCuda` 走直读路径；否则回退 host staging | 改为 `kCuda || kNpu`；成功/失败日志文案 |
| `mooncake-store/src/real_client.cpp` | L83-104 + `registered_pinned_memory.cpp` L11-58 | host store segment 的 `cudaHostRegister/cudaHostUnregister`（仅 `USE_CUDA` 生效） | UB 协议不走这段（`IsHostStoreSegmentProtocol` 不含 ub）；若 staging 需要 pin，用 Ascend `aclrtMallocHost/FreeHost`（`AscendAcceleratorDevice::AllocatePinnedHost` 已有）或直接不 pin；最小版可先不动 |
| `mooncake-store/include/nof_gpu_direct_report.h` | L42-57、L87-101 | `NofGpuDirectStats` / `NofGpuDirectPassed` 以 `cuda_io_*` 为证据、`available` 由 `IsGpuDirectAvailable` 决定 | `available` 扩展为 NPU provider 可用；字段语义沿用（或加 `npu_` 别名）；门禁 `submitted>0 && success==submitted && failed==0 && host_io==0 && peer_memory_registrations>0` 可直接套用（NPU 走 peer-memory，`dmabuf_registrations=0` 满足 `dmabuf+peer>0`） |
| `mooncake-store/src/CMakeLists.txt` | L348-355 | `if(USE_NOF_GPU_DIRECT) find_package(CUDAToolkit REQUIRED)` + 链 `CUDA::cuda_driver` | 改为按 `USE_CUDA` 条件；NPU 构建不要求 CUDAToolkit；并确保 `USE_ASCEND` 时 store 已链 `ascendcl`（L520-527 已有） |
| `mooncake-store/benchmarks/CMakeLists.txt` | L60-73 | `USE_NOF_GPU_DIRECT` 下 `nof_worker_pool_bench` 强制 CUDAToolkit | 同上条件化 |

**B. Transfer Engine UB transport（a/b 场景：远端内存 → NPU HBM 直读/staging）**

| 文件 | 行 | 现状（CUDA-only） | NPU 需要 |
|---|---|---|---|
| `mooncake-transfer-engine/src/transport/kunpeng_transport/ub_allocator.cpp` | L22-25（`g_ub_gpu_hbm_devices` 仅 USE_CUDA）、L80-156 `ub_allocate_gpu_hbm`（`cuInit/cudaSetDevice/cuMemAlloc/cuPointerSetAttribute(SYNC_MEMOPS)`）、L158-206 `ub_free_gpu_hbm`/`ub_is_gpu_hbm`（查表） | CUDA only | 加 `#elif defined(USE_ASCEND)`：`ub_allocate_gpu_hbm` 用 `aclrtMalloc`（64KB 对齐、记录 device_id）、`ub_free_gpu_hbm` 用 `aclrtFree`、`ub_is_gpu_hbm` 用表或 `aclrtPointerGetAttributes`；编译期需要 ACL 头（或 dlopen，参考 `urma_perf_npu.c` 的动态加载风格） |
| `mooncake-transfer-engine/src/transport/kunpeng_transport/ub_transport.cpp` | L143-157 `isDevicePointer()` | `#if defined(USE_CUDA)||MUSA||HIP||...` 调 `cudaPointerGetAttributes` → `cudaMemoryTypeDevice`；**不含 USE_ASCEND** → NPU HBM 会被当 host（拒绝/走错路径） | 加 `#if defined(USE_ASCEND)`：`aclrtPointerGetAttributes` → `ACL_MEM_LOCATION_TYPE_DEVICE`（或 `ub_is_gpu_hbm(ptr)`） |
| 同上 | L208-227 `copyDeviceToHost/copyHostToDevice` | `cudaMemcpy`（staging 用） | 加 ACL：`aclrtMemcpy` D2H/H2D（b 场景需要；a 场景可不涉及） |
| 同上 | L99-141 `gpuMode()`/`gpuModeName()` | 读 `MC_UB_GPU_MODE`：`host/staging/gdr-peermem` | 可**直接复用 `gdr-peermem`** 语义（`is_gpu_seg=1` 直写）；建议允许别名 `npu-peermem`/`npu-staging` 映射到同一枚举（便于日志/验收区分），或沿用原名 |
| 同上 | L485-511、L669-718 | 已按 `isDevicePointer` + `gpuMode` 分派 direct/staging；`is_gpu_seg` 通过 `urma_endpoint.cpp` 生效 | 只要 `isDevicePointer` 和 allocator 支持 NPU，这两段逻辑基本原样可用（verify：kGdrPeermem 分支不做 copy，直接 post NPU HBM VA） |
| `mooncake-transfer-engine/src/transport/kunpeng_transport/urma/urma_endpoint.cpp` | L330-400 | 已支持 `is_gpu_seg`（`HAVE_URMA_SEG_CFG_IS_GPU_SEG`）与 GPU 段 64KB 对齐 | **无需改**（NPU HBM 段同样按 `kGpu` 注册；需确认使用我们的 UMDK gds 版头/库） |
| `mooncake-transfer-engine/src/transport/kunpeng_transport/CMakeLists.txt` | L30-52 | 探针 `urma_seg_cfg_t::is_gpu_seg` | 保持；另需确认 `USE_ASCEND` 下 `kunpeng_transport` 能拿到 `acl/acl_rt.h` 和 `ascendcl` 链接（当前 ascendcl 只在 store 侧链接） |

**C. Bench（`stress_cluster_bench`）**

| 文件 | 行 | 现状（CUDA-only） | NPU 需要 |
|---|---|---|---|
| `mooncake-store/benchmarks/stress_cluster_bench.cpp` | L29 `#include "cuda_alike.h"` | 头 | 条件包含或加 ACL 封装头 |
| 同上 | L383-451 `--gpu_mode`/`--gpu_device`/`ResolveGpuConfig`/`ValidateGpuDevice`（`cudaGetDeviceCount`/`cudaSetDevice`）/`ApplyGpuEnv`/`checkCudaError` | CUDA API | NPU 分支：`aclrtGetDeviceCount`/`aclrtSetDevice`，或改用 `device::AcceleratorDevice`（已有 Ascend 实现）；新增 `npu-peermem`/`npu-staging` 模式或复用 `gdr-peermem`（按 §B 的选择统一） |
| 同上 | L655-713（析构 `ub_free_gpu_hbm`）、L715-810 `Setup()`（L764 `#if defined(USE_CUDA) && defined(USE_UB)`、L769-771 `ub_allocate_gpu_hbm`）、L2991-3044 `AllocateThreadBuffers`（L3000 guard、L3005 alloc、L3031 `register_buffer`） | CUDA guard + allocator | guard 扩成 `(USE_CUDA || USE_ASCEND) && USE_UB`；allocator 用 §B 的 NPU 实现；`register_buffer` 走 Transfer Engine → `UbTransport::registerLocalMemory` → NPU `is_gpu_seg=1` |
| 同上 | L2206-2256 `FillBuffer()` / `CheckBuffer()` | `cudaMemcpy` H2D/D2H（thread_local shadow） | NPU：`aclrtMemcpy` H2D/D2H（或 `device::AcceleratorDevice::Copy`） |
| 同上 | L3066-3085、L3144-3260（build flags/路径）、L3291、L3338+（`NofGpuDirectStats` 验收输出、`direct_acceptance_passed_`） | 以 CUDA 构建/计数为前提 | 验收输出兼容 NPU（`NofGpuDirectAvailable` 对 Ascend 返回 true；counter 口径复用或新增）；`--gpu_mode` 帮助文本/日志注明 NPU |
| `mooncake-store/benchmarks/stress_bench_validation.h` | 4 处 CUDA 引用 | benchmark 校验辅助（写 GPU buffer 校验 pattern） | 若用于 NPU 的 a 场景验收，需要同样换成 ACL（或跳过 verify，GDR 也是 `--verify=false`） |

**D. 构建与运行时依赖**

- `mooncake-common/common.cmake`：`USE_ASCEND` 现有选项是给 HCCL/adxl/shmem 的（L88-90：`USE_ASCEND` / `USE_ASCEND_DIRECT` / `USE_UBSHMEM`）；需要确认在我们的构建里打开哪个组合（要 `USE_UB=ON` 打开 UB transport，且要 `USE_ASCEND=ON` 编译 `AscendAcceleratorDevice` 并链接 `ascendcl`）。
- `mooncake-store/src/CMakeLists.txt` L348-355 的 `USE_NOF_GPU_DIRECT` 强制 `find_package(CUDAToolkit REQUIRED)` 必须改条件（否则 NPU 机器编不过）。
- `stress_cluster_bench` 编译不带 `USE_NOF_GPU_DIRECT` 也能跑 a/b（UB 路径）；c/d 需要 `USE_NOF_URMA + NoF SPDK`。
- **运行时库**：node5 要用我们含 `is_gpu_seg` 的 gds 版 UMDK（`sp4_umdk`/deps 里的 liburma）+ `udma_npu_bridge.ko`；Mooncake 侧 `LD_LIBRARY_PATH` 指向该 UMDK 目录（GDR 的 `run.sh`/hook 不需要，Ascend 无 GeForce hook；也不需要 `nvidia_peermem`、BAR1、HBM 锁频）。

## 2. 复用/改动矩阵（一句话版）

| 模块 | 复用 | 小改（分支/条件编译） | 新增 |
|---|---|---|---|
| Mooncake master / metadata / client RPC | ✅ 全部复用 | — | — |
| Mooncake Store NoF 协议/SPDK wrapper 主体 | ✅ 复用 | `spdk_wrapper.cpp`（type 映射）、`nof_gpu_direct_report.h`（available/统计） | — |
| Store NoF 设备内存路径 | — | `nof_memory_domain.{h,cpp}`、`transfer_task.cpp`、`real_client.cpp`（kCuda→+kNpu） | **NPU memory provider**（可移植 `urma_perf_npu.c` 精简版） |
| Transfer Engine UB transport | `urma_endpoint.cpp`（`is_gpu_seg` 已通）、`ub_transport.cpp` 分派框架 | `ub_transport.cpp`（`isDevicePointer`/copy/gpuMode 命名）、`ub_allocator.cpp` | NPU HBM allocator（ACL） |
| `stress_cluster_bench` | 主体/统计/口径 | `--gpu_mode`/device 校验/Fill/Check/guards | — |
| SPDK NoF target（c/d 的 target 侧） | 现成 NoF target（在 GDR 的 NoF SPDK 分支） | 需把我们的 `SPDK_NVME_URMA_MEM_NPU` provider 支持 backport 到那棵树（`nvme_urma.h` 枚举 + `nvme_urma_common.c` provider 逻辑，约百行级）或反向移植 NoF 模块 | — |
| 测试口径/命令/验收 | GDR 的 `--gpu_mode`、`--value_size`、`--num_keys`、`--warmup_keys=45`、`--verify=false`、门禁统计 | 把 `nvidia` 词换 NPU（或沿用 gdr-peermem 名字） | 4 场景 a/b/c/d 命令模板 |

## 3. 第一版"a 场景直读"最小改动清单（remote memory → NPU HBM，4MB 1/1）

> **实现状态（2026-12-29）**：已按本清单完成第一版代码（本地 Mooncake 分支 `npu-adapt`，提交 `2e62d18`，改 4 文件
> 179 insertions/24 deletions），补丁见 `doc/agents/patches/mooncake-npu/0001-feat-npu-Ascend-NPU-support-for-UB-gdr-peermem-path-.patch`
> （基于 Mooncake `523256d`）；对应测试批次 P3-56（指令 #171，提交 `4bc225f2d`）。

**目标**：node3 提供 memory segment（Mooncake memory provider，host DRAM），node5 以 `stress_cluster_bench` 读端把 4MB 数据
经 UB transport 直接 DMA 写入 NPU HBM（`is_gpu_seg=1`，无 host staging）。

**最小文件改动（按顺序）**

1. **`mooncake-transfer-engine/.../ub_allocator.cpp`**（约 +70 行）：
   - `#if defined(USE_ASCEND)` 分支实现 `ub_allocate_gpu_hbm`（`aclrtMalloc` 64KB 对齐 → 记录 `{ptr,device_id}`）、
     `ub_free_gpu_hbm`（`aclrtFree`）、`ub_is_gpu_hbm`（表或 `aclrtPointerGetAttributes`）；
   - ACL 可通过 `#include <acl/acl_rt.h>`（CMake 加 include）或 dlopen（避开构建期依赖，风格同 `urma_perf_npu.c`）。
2. **`ub_transport.cpp`**（约 +30 行）：
   - `isDevicePointer()` 增加 `#if defined(USE_ASCEND)` 分支（ACL pointer attributes / `ub_is_gpu_hbm`）；
   - 暂不做 `copyDeviceToHost/HostToDevice`（a 场景无 staging）；若想连 b 一起做，则同时把两函数换成 `aclrtMemcpy`；
   - `gpuMode()` 建议把 `MC_UB_GPU_MODE=npu-peermem` 映射到 `kGdrPeermem`（或直接复用 `gdr-peermem`，二者选一，与 bench 参数统一）。
3. **`urma_endpoint.cpp`**：**不改**（`is_gpu_seg` + 64KB 对齐已在）；验证编译探针 `HAVE_URMA_SEG_CFG_IS_GPU_SEG=1` 且使用我们的 UMDK 头/库。
4. **`stress_cluster_bench.cpp`**（约 +60 行）：
   - `#include` ACL 或加薄封装（`npu_alike.h`）；
   - `ValidateGpuDevice()` 增加 `#if defined(USE_ASCEND)`：`aclrtGetDeviceCount` / `aclrtSetDevice`；
   - `FillBuffer`/`CheckBuffer` 用 `aclrtMemcpy`（或 `device::AcceleratorDevice::Copy`）；
   - 把 `#if defined(USE_CUDA) && defined(USE_UB)` 的 guard 改为 `#if (defined(USE_CUDA) || defined(USE_ASCEND)) && defined(USE_UB)`（涉及 Setup L764、AllocateThreadBuffers L3000 等，共 2~3 处）；
   - `--gpu_mode` 接受 `gdr-peermem`（语义复用）或 `npu-peermem`；`ApplyGpuEnv` 写 `MC_UB_GPU_MODE` 同步。
5. **CMake**：
   - `kunpeng_transport/CMakeLists.txt`：`USE_ASCEND` 时给 `transfer_engine` 加 `$ENV{ASCEND_PATH}/include` 与 `ascendcl`（或仅 dlopen 则不需要链接）；
   - `mooncake-store/src/CMakeLists.txt`：若本阶段不碰 NoF，可保持 `USE_NOF_GPU_DIRECT=OFF`，避免 CUDAToolkit 报错；`USE_ASCEND=ON` 已在 L520 链 ascendcl。
6. **运行（a 场景）**：
   - node3：起 Mooncake master + memory provider（沿用 GDR 部署手册 §5.4 的 master/metadata；memory provider `--global_segment_size=<cap> --protocol=ub`，段在 node3 DRAM）；
   - node5：`LD_LIBRARY_PATH=<我们 gds 版 UMDK lib>`，`MC_UB_GPU_MODE=gdr-peermem`（或 npu-peermem），
     `./build/mooncake-store/benchmarks/stress_cluster_bench --scenario=segment_read --role=reader
      --local_hostname=<node5> --metadata_server=http://141.61.84.149:8080/metadata --master_server=141.61.84.149:50052
      --protocol=ub --device_name=udmac0d1e2 --gpu_mode=gdr-peermem --gpu_device=0
      --value_size=$((4*1024*1024)) --batch_size=1 --num_threads=1 --num_keys=<N> --shuffle_seed=<0|...>
      --warmup_keys=45 --verify=false`（N/时长按 GDR 口径；reader 的 `global_segment_size` 会被强制 0）；
   - 预期日志：`UbTransport GPU mode: ...` → `registerLocalMemory ... is_gpu_seg=1`（或 `[ub_gdr] registering GPU region`），
     读完后 `Verify`/pattern 校验通过（若开 verify）、无 staging copy。

**最小验收判据（a 场景）**
- `register_buffer` 成功；UB transport 注册日志出现 `is_gpu_seg=1`（非 staging）；
- 读入的 HBM 内容正确（bench fill/check 或抽样 D2H 校验）；
- node5 dmesg 出现 `npu_bridge`/`GPU P2P pin + SG build OK`（peer-memory 生效），无 WARN/Oops；
- 与 GDR 的 a 场景（Mooncake 栈 4MB 1/1 seq 278µs）同参数下单格出数（avg/p50/p99/p99.99）。

## 4. 后续阶段（a 跑通之后）

- **c 场景（NoF SSD → NPU HBM 直读）**：做 §1.2 A 的 Store 侧改动（`nof_memory_domain` 加 NPU provider/domain、`spdk_wrapper`/`transfer_task`/`real_client` 的 kNpu 分支、CMake 去 CUDAToolkit 强制）；
  并在 GDR 的 NoF SPDK 树上 backport `SPDK_NVME_URMA_MEM_NPU` provider 支持（或反之把 NoF 移植到我们 fork）；node3 起 NoF target（URMA，`--max_io 4MB`，iobuf `-I 8192,8192,1024,4194304` + `--wait-for-rpc` + `iobuf_set_options` 起法，和 NDS P3-51 一致；老问题已解决过）。
- **b/d 场景（staging）**：UB transport 把 `copyDeviceToHost/HostToDevice` 换 `aclrtMemcpy`；bench 的 `Fill/Check` 已换；
  存储侧 NoF staging 回退路径保持 host 即可（或 NPU staging 通过 `--gpu_mode=staging`）。
- **测试矩阵**：4MB/8MB × 顺序/随机 × 1/1（先），再扩 9 档、16/16、warmup 45、60s、3 轮，对齐 GDR xlsx 口径。

## 5. 风险 / 待确认（动手前先验证）

1. **SPDK fork 合并**：Mooncake 的 NoF 需要 GDR 的 SPDK NoF 分支（我们 `spdk-urma` 无 `lib/nof` / NoF target）；需确认该分支源码可用，并把
   `SPDK_NVME_URMA_MEM_NPU` + provider 回调 backport 进去（或我们 fork 移植 NoF）；API 头需与 Mooncake `spdk_wrapper.cpp`/`nof_memory_domain` 对齐。
2. **UMDK 版本**：Mooncake 依赖含 `urma_seg_cfg_t.is_gpu_seg` 的 UMDK（gds 分支）；node5 上 `spdk-urma`/NDS 用的 UMDK 已支持，但要确认
   其 `liburma`/`liburma_common` 与 Transfer Engine 编译 ABI 一致；`urma_seg_cfg_t` 布局、provider API（`spdk_nvme_urma_register_memory_provider`）版本匹配。
3. **NPU 分配/注册细节**：`aclrtMalloc` VA 的 64KB 对齐（`urma_perf_npu.c` 用 size 对齐 + 64KB 切块桥已验证 2MB/16MB/64MB）；`is_gpu_seg=1` 路径在
   node5 的 `udma_npu_bridge` 上可行（NDS/NDR 实测）；需确认 Mooncake 的 UB transport `urma_register_seg` 走的是同一个 UMDK→内核→npu_bridge 链路
   （与 NDR probe 相同，无 SPDK 介入的纯 Transfer Engine 路径——NDR probe 已验证过这条）。
4. **Host 内存段与 NPU 段的区别**：a 场景必须只在读端启用 NPU 段（reader 强制 `global_segment_size=0`，GDR 已如此）；写端/内存 provider 在 node3 用
   host DRAM 即可；注意 `--segments` 显式传参避免 "no memory segments found"（GDR 部署手册 §5 已知坑）。
5. **性能坑预防**：GDR 的 GeForce hook / HBM 空闲降频（`nvidia-smi` 17s 降 P8）在 Ascend 侧对应的是 `npu-smi` 频率/功耗监控；
   跑前记录 `npu-smi info`，长测时确认无降频；NUMA 落点（node3 memory provider 与 client host buffer）按 GDR E3-B 用 `numactl --cpunodebind` 固定。
6. **无 CUDA 机器编译**：`USE_NOF_GPU_DIRECT` 的 `find_package(CUDAToolkit REQUIRED)` 必须先改条件；否则连 a 场景的 bench 都编不过（它虽不走 NoF，但 cmake 配置阶段会失败）。

## 6. 附：CUDA 依赖点速查（grep 结果，供动手时核对）

- `mooncake-store` 内带 `USE_CUDA`/CUDA 引用的文件：`src/spdk/nof_memory_domain.cpp`（67 处）、`src/spdk/spdk_wrapper.cpp`（2）、
  `src/transfer_task.cpp`（8）、`src/real_client.cpp`（2）、`src/registered_pinned_memory.cpp`（24）、`src/mmap_arena.cpp`（2）、
  `src/device/cuda_like_accelerator_device.cpp`（44，CUDA-like 后端本身，NPU 不需要）、`benchmarks/stress_cluster_bench.cpp`（34）、
  `benchmarks/nof_worker_pool_bench.cpp`（92，可选）、`benchmarks/stress_bench_validation.h`（4）、`src/CMakeLists.txt` 等。
- `mooncake-transfer-engine`（kunpeng/UB 路径）：`src/transport/kunpeng_transport/ub_allocator.cpp`（CUDA HBM 分配/识别）、
  `src/transport/kunpeng_transport/ub_transport.cpp`（`isDevicePointer` 143-157、`copyDeviceToHost/HostToDevice` 208-227、`gpuMode` 99-141、direct/staging 分派 485-511/669-718）、
  `src/transport/kunpeng_transport/urma/urma_endpoint.cpp`（`is_gpu_seg` 已支持）、`include/transport/kunpeng_transport/ub_context.h`（`UbMemoryRegionType`）。
- 本侧 SPDK：`include/spdk/nvme_urma.h`（`MEM_NPU`/provider）、`lib/nvme/nvme_urma_common.c`（provider/`is_gpu_seg`）、
  `examples/nvme/urma_perf/urma_perf_npu.c`（NPU provider 样例）。
- 现成参考文档：`D:\gds性能\repos\Mooncake\docs\yin\mooncake_bench_merge_gdr_nof.md`（GDR 合并改动/文件清单）、
  `D:\gds性能\repos\Mooncake\docs\yin\Deployment\mooncake_deployment_gdr.md`（部署与运行命令）、`D:\gds性能\handover-repo\HANDOVER.md`（GDR/GDS 四场景口径与历史）。

## 7. 实施与实测记录（2026-12-30 更新，phase 1 a 场景已通过）

### 7.1 补丁序列（`doc/agents/patches/mooncake-npu/`，均基于 Mooncake `523256d`）

| 补丁 | 内容 | 状态 |
|---|---|---|
| 0001 | NPU 数据面（`ub_allocator.cpp` ACL HBM 分配/识别、`ub_transport.cpp` npu-peermem 别名 + ACL 设备指针/拷贝、bench ACL 化与 `--gpu_mode` 别名） | 已应用 |
| 0002 | build：`USE_ASCEND_HCCL` 选项（OFF 时跳 HCCL/MPI/ascend_transport）+ `FindUrma.cmake` 本地 `UMDK_ROOT` | 已应用 |
| 0003 | 源码 HCCL guard：`common.cmake` 定义 `USE_ASCEND_HCCL`；`multi_transport.cpp`/`transfer_engine_impl.cpp` 的 HCCL 路径加条件 | 已应用 |
| 0004 | 诊断：post 失败打印 rc/WR/jetty/sge 现场（前 16 次）+ SGE 数组零初始化（消未初始化 `user_tseg`） | 已应用（可留） |
| 0005 | jetty priority 从 `dev_cap.priority_info` 自动选（按 trans_mode）+ env 覆盖 `MC_URMA_JETTY_PRIORITY`/`MC_URMA_TP_TYPE` | 已应用 |
| 0006 | **对齐 CTP**：priority 按实际 `MC_URMA_TP_TYPE`（默认 ctp）选同型 priority（默认自动=1）；日志补 import `tp_type=` | 已应用（关键修复） |
| 0007 | bench `EnsureAclThreadContext()`：worker 线程无 ACL context 时 `aclrtSetDevice`/`aclrtCreateContext`（修 verify 时 `aclError 107002`） | 已应用 |

### 7.2 a 场景关键排障（根因链，供后续 b/c/d 复用）

1. **HCCL 源码 guard 缺失**（0002 只裁 CMake）：`multi_transport.cpp` 仍编 HCCL 头 → 缺 CANN 内部头 `adapter_hccp_common.h`；0003 修复。
2. **`urma_post_jetty_send_wr` rc=22**（两端、读写、任意 slice 均失败）：UMDK 库日志走 **syslog**（`/var/log/messages`，非 stderr）：
   `[UDMA][udma_set_sqe:1022] tp_type unmatched. tp_type:1( ctp ); bind_tp_type:0x1( rtp).`
   Mooncake 原硬编码 `jfs_cfg.priority=15` → 绑定 **RTP** TP，而 `rjetty.tp_type=URMA_CTP` → WR 侧 CTP 不匹配。
   node5/node3 `dev_cap`：`rm_tp_cap=0x2`；`priority_info`：**prio 1/4 → CTP**，prio 0/2/3/5..15 → RTP。
   0005 按 trans_mode（RM）选到 prio 0（RTP）仍在 post 被拒；`MC_URMA_TP_TYPE=rtp` 后 post 过但 node5 `import_jetty` RTP `exchange_tp_info` 30s 超时。
   **修法=两端统一 CTP**：priority=1/4（CTP）+ import `tp_type=CTP`（0006 默认自动 prio=1），与 NDR 探针（RM+CTP+priority=1）一致。
3. **node5 reader 需 `LD_PRELOAD=/usr/local/Ascend/driver/lib64/driver/libascend_hal.so`**：bench RPATH 里 CANN `devlib` 桩版 libascend_hal 压过真驱动 → `aclrtGetDeviceCount=0`。
4. **bench verify `aclError 107002`（ACL_ERROR_RT_CONTEXT_NULL）**：ACL context 线程级，仅主线程 `aclrtSetDevice`，worker 线程 `CheckBuffer` 调 `aclrtMemcpy` 失败；0007 在每个线程首次用前绑定设备/建 context。
5. 编译环境：node5 无外网，依赖从 node3 只读搬到 `/root/nds_work/mooncake_deps`；`cmake`/`ninja` 在 `/root/nds_work/tools`；UMDK 头 `/root/nds_work/ccdkcompat`（= `/usr/include/ub/umdk/urma` + `is_gpu_seg` 追加）与运行期 `/usr/lib64/liburma.so.0.1.0` 配套（provider 在 `/usr/lib64/urma/liburma-udma.so`）。

### 7.3 a 场景实测（2026-12-30，node3 DRAM → node5 950PR HBM，Mooncake UB transport gdr-peermem）

环境：默认 env（0006 自动 `priority=1 trans_mode=1 tp_type=ctp`），`--protocol=ub --device_name=udmac0d1e2 --gpu_mode=npu-peermem --gpu_device=0`，4MB、1/1、200 keys、10s（**冒烟量，非正式口径**）。单位 µs：

| 轮次 | Avg | P50 | P90 | P99 | P99.9 | P99.99 | Avg 吞吐 |
|---|---:|---:|---:|---:|---:|---:|---:|
| verify=true（10s） | 1140.16 | 1146.88 | 1310.72 | 1425.41 | 1474.56 | 1908.54 | 818.97 MiB/s（含 D2H 校验开销） |
| verify=false 顺序（10s） | 925.92 | 917.50 | 1114.11 | 1277.95 | 1359.87 | 1507.33 | 4317.38 MiB/s |
| verify=false 随机 shuffle_seed=12345（10s） | 825.95 | 835.58 | 1064.96 | 1277.95 | 1605.63 | 1760.78 | 4839.66 MiB/s |
| （上一轮 #176 verify=false 顺序 10s 对照） | 806.79 | 819.20 | 1040.38 | 1261.57 | 1376.26 | 1703.93 | 4953.86 MiB/s |

判据：verify errors=0 / failed=0；GPU 路径命中 `UbTransport GPU mode: gdr-peermem`、`is_gpu_seg=1`、`effective_path=ub/gdr-peermem`；无 post 失败；journal 无 `tp_type unmatched`/`JETTY post sq wr failed`；dmesg 无 WARN/Oops（仅正常 `GPU P2P pin + SG build OK` / `phys_sg map ok`）。

对照：GDR 项目 Mooncake a 场景（4090D + GDR 栈，60s 正式口径）avg 275.78~277.68µs / 14.06~14.16 GiB/s。我们当前为 10s 冒烟、200 keys、单轮，且两轮同配置差异约 15%（806.79 vs 925.92µs）→ 暂不能直接下结论，需按 GDR 口径（60s、warmup 45、statis 5、local_buffer_size 2G、更多 keys）重测后再比。

### 7.4 下一步

- **a 场景正式口径**：4MB、1/1、`--duration=60 --warmup_keys=45 --statis_interval=5 --local_buffer_size=2G`，顺序/随机各若干轮（聚合取均值/中位数），与 GDR a 275.78µs 对比。
- **b 场景（staging）**：`--gpu_mode=staging`；预计 `ub_transport.cpp` 的 `copyDeviceToHost/HostToDevice`（`aclrtMemcpy`）在传输 worker 线程会遇同类 ACL context 问题，需按 0007 同法加 per-thread `EnsureAclThreadContext`。
- **c/d 场景**：仍需 Store/NoF 的 NPU provider + GDR NoF SPDK 分支合并（见 §4/§5）。

### 7.5 验收目标（2026-12-30 用户明确）

1. **直读（a / gdr-peermem）必须比中转（b / staging）快**：同一 host/同 env/同参数下 a < b（GDR 基线：a 278µs vs b 383µs，a 快约 27%）。
2. **NDR 与 GDR 同层性能应大致相当**：
   - 裸 URMA 层：4MB 1/1 两端都应接近 400G 线速（4MiB/50GB/s≈83.9µs）；我们 NDR 裸探针 4MB avg 85.6µs 已达标；GDR 目前只有 100KiB 裸 peermem 数据（9.91µs），4MB 同法数据需向 GDR dev agent 索取或确认。
   - Mooncake 栈层：NPU a（4MB 1/1）应与 GDR Mooncake a（275.78~277.68µs）相当；当前 #176/#177 冒烟 806~926µs 是未对齐口径（日志采样 1.0 / poll sleep 50µs / 64KB 切片 64 WR），先看 #178 正式口径结果再按拆解逼近。

### 7.6 a 场景正式口径实测（2026-12-30，批次 P3-57 / #178；GDR 同口径）

条件：4MB、1/1、800 keys（8GiB 段）、`--warmup_keys=45 --statis_interval=5 --duration=60 --local_buffer_size=2147483648 --verify=false`；env `MC_HIFREQ_LOG_SAMPLE_RATE=0 MC_SLICE_SIZE=1048576 MC_STORE_LOCAL_HOT_CACHE_SIZE=0 MC_STORE_UB_POLL_SLEEP_US=0 SPDK_URMA_MAX_IO_SIZE=4194304`；默认 `priority=1 tp_type=ctp`；每模式 3 轮×60s，全部 failed=0、journal/dmesg 干净。

| 模式 | Avg（µs） | P50 | P90 | P99 | P99.9 | P99.99 | 吞吐 avg |
|---|---:|---:|---:|---:|---:|---:|---:|
| 顺序 `shuffle_seed=0` | **644.40** | 647.17 | 909.31 | 1327.10 | 1556.48 | 2129.92 | 6203.55 MiB/s（6.06 GiB/s） |
| 随机 `shuffle_seed=20261230` | **645.95** | 614.40 | 901.12 | 1294.34 | 1556.48 | 2162.69 | 6217.67 MiB/s（6.07 GiB/s） |

（avg=3 轮均值，分位=3 轮中位数；3 轮 raw：顺序 638.29/652.31/642.60，随机 602.97/709.55/625.33；吞吐轮间波动 ±8~9%）

对照：GDR Mooncake a（4090D，同为 4MB 1/1，60s 口径）avg 275.78~277.68µs / 14.06~14.16 GiB/s → 我们当前 **2.3× 慢、吞吐 0.43×**。裸 URMA 地板 85.6µs，Mooncake 栈内开销约 560µs（GDR 栈开销约 190µs）。

另：CTP 修复后 node3 writer 同机 loopback URMA 直写也恢复成功（10 key×2 段 20/20、verify errors=0；此前全部 rc=22）。

下一步（#179）：带 `MC_HIFREQ_LOG_SAMPLE_RATE=0.01` + `MC_UB_WORKER_DIAG=1` 短跑取 `get_into_breakdown`（query/select/read/total）、`transfer_data_breakdown`（submit/wait）、`ub_worker_breakdown`（queue_wait/post_to_cq/post_call/poll）拆解 644µs 的构成，对照 GDR a（query 35 + 数据面 355 量级，优化后 276）。

### 7.7 a 场景 644µs 拆解（2026-12-30，批次 P3-58 / #179）

采样 10s（`MC_HIFREQ_LOG_SAMPLE_RATE=0.01` + `MC_UB_WORKER_DIAG=1`，n=152 条 breakdown；同次 summary Avg 620µs 与 644 同量级）：

| 段 | 均值（µs） | 占比 | 说明 |
|---|---:|---:|---|
| query_us（Store Query / GetReplicaList RPC） | **349.8** | 54% | min 118 / max 618；GDR a 同项 35µs（约 10× 差） |
| select_us | 0.6 | — | |
| read_us（Transfer） | **294.4** | 45% | = submit 13.5 + wait 272 |
| ├ submit_us | 13.5 | | |
| └ wait_us 272 = queue_wait 116.6 + post→CQ 149.1 + post_call 2.6 + dequeue 1.0 | | | GDR：queue_wait 20 / post→CQ 56(64 片口径) / 1 片 post→CQ≈86.2 |
| total_us | 647.4 | 100% | |

- worker：idle 96~99%，无 queue_blocked/jetty_full/jfc_full，post_failed=0、poll_errors=0 → 非队列背压；`active_loop_gap_max` 11~29µs（无 sleep 盲区）。
- 拆解判读：read_us 294 ≈ 裸 4MB 86µs + **约 180µs 的两次跨线程唤醒（client→post worker ≈117µs、post worker→poll worker ≈63µs）** + 提交/开销 ~17µs；query_us 350µs 是最大单点（疑似同一节点 host CPU 唤醒/C-state 或 master RPC 路径问题，待 #180 验证）。
- slice 对照（10s，verify=false）：1MB 620.45µs / 4MB 688.28µs（+11%）/ 256KB 606.79µs（-2.2%）→ 切片粒度不是主要矛盾。

### 7.8 NPU b 场景（DRAM 源 + staging 中转）打通（2026-12-30，批次 P3-60 / #181）

补丁 0008 应用/重编 BUILD_RC=0（bench md5 31bbe182d39afb955c7a1b73663fffc7）；b 冒烟通过（4MB 1/1，200 keys，10s，顺序 `shuffle_seed=0`）：
- 判据命中：`Set MC_UB_GPU_MODE=staging`、`UbTransport GPU mode: staging`、`registered logical device region ... length=4194304 location=*`、`registered CPU staging pool size=1073741824`、`priority=1 tp_type=ctp`、`discovered 1 segments`、`Segment verification: errors=0`、`failed: 0`；无 post 失败、无 `aclError`、无 `H2D staging copy failed`；`staged_bytes=6320816128`（走 staging）。
- 读数（µs / 吞吐）：

| b 轮次（200 keys, 10s） | Avg | P50 | P90 | P99 | P99.9 | P99.99 | 吞吐 avg |
|---|---:|---:|---:|---:|---:|---:|---:|
| verify=true（`npu-staging`） | 2603.05 | 2424.83 | 3112.96 | 4784.13 | 5308.41 | 5484.56 | 601.22 MiB/s（含校验开销） |
| verify=false（`npu-staging`） | **2345.00** | 2129.92 | 2949.12 | 4521.98 | 5111.81 | 5407.15 | 1705.18 MiB/s |
| verify=false（`staging` 别名对照） | **2176.33** | 2048.00 | 2588.67 | 4325.38 | 4653.06 | 5026.92 | 1837.58 MiB/s |

- 对比：a（gdr-peermem，正式口径 800 keys 60s）avg 644.40µs / 6203.55 MiB/s → **a 比 b 快约 3.6×**（方向符合目标 1）；但 b 比 GDR b（383µs）慢约 6×，a 比 GDR a（276µs）慢 2.3×。
- 已知坑（本轮用 `--segments=<远端段>` 规避）：staging 模式 reader 自身也发布了 UB 段（2×1GiB per-NUMA）与 1GiB CPU staging pool，bench 自动发现把自身段算进去 → 读自身段 key 报 `ret=-704`/`Expected one replica`；疑似 reader 未设 `--global_segment_size=0` 所致（a 的 gdr-peermem 模式会强制清零）。下一批验证 `--global_segment_size=0` 是否能免 `--segments`（若可以则无需改码）。
- 判读：b 的 read 路径含 H2D `aclrtMemcpy`（worker 线程内同步拷贝）+ 与 a 相同的 query/唤醒开销；下一步（#182）统一 10k keys 后拆 b 的 query/read（并做 a 的 workers=1/热缓存 对照）。

### 7.9 10,000 keys 数据集对照与拆解（2026-12-30，批次 P3-61 / #182）

- 数据集：node3 memory 段 48GiB，预填 10,000 keys（40GiB，写入 22.9s + verify 25.3s，errors=0）；段 `141.61.84.149:12752`。
- 节点基线：node5 = Kunpeng 950 7592C 384 CPU（2×96×2）/ L3 546MiB / governor 全 performance / cpuidle `LPI-1 lat=300`（深 idle 唤醒延迟 300µs 量级）/ 无 numactl；node3 = 308 CPU 4 NUMA（各 ~575GiB）；ping RTT avg 0.283ms；TCP echo（32B，node5↔node3）avg 116.0 / **p50 68.6** / p99 659.2µs。
- a 场景（10k keys，4MB 1/1，10s，verify=false，采样 0.01，µs）：

| 组 | Avg | P50 | P99 | P99.9 | P99.99 | 吞吐 MiB/s | query_us | read_us |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| R0 基线（workers=2，hot cache=0） | 592.42 | 589.82 | 1081.34 | 1490.94 | 1802.24 | 6746.27 | 376.5 | 264.9 |
| R1 `MC_WORKERS_PER_CTX=1` | **560.48** | **483.33** | 1294.34 | 1523.71 | 3637.25 | **7128.42** | 385.5 | **186.1** |
| R2 默认热缓存 | 592.89 | 589.82 | 991.23 | 1163.26 | 1851.39 | 6742.20 | 354.4 | 231.8 |

- b 场景（10k keys，`--gpu_mode=npu-staging --global_segment_size=0`，10s，verify=false）：D0（带 `--segments`）Avg 2491.46 / P50 2424.83 / P99 4521.98 / 1605.02 MiB/s；D0b（不带 `--segments`，`--global_segment_size=0` 免 `--segments` 验证通过，仅发现远端 1 段）Avg 2559.49 / 1562.43 MiB/s。breakdown：query 546~652µs、read 1859~2004µs（wait 1837~1983µs，含 staging H2D 拷贝）。
- 判读：
  - a 的 query_us 376µs 不随热缓存下降（R2 仅 -22µs）→ 基本是远程 master RPC（网络 RTT p50 68.6µs + coro_rpc/master 处理）而非 cache；占比仍最大（63%）。
  - workers=1 使 read_us 264.9→186.1（wait 241→165），Avg 592→560、吞吐 +5.7%，P50 大降（590→483），但尾部（P99.99 3637）变差；query 不变。
  - b 比 a 慢 ~4×，差距集中在 read wait（+~1.6ms）→ staging H2D `aclrtMemcpy`（4MB 同步拷贝在完成线程）成本；a<b 目标方向成立。
  - 对照 GDR 已用过的调优手段：sleep0 / 1MiB slice / 日志静默 / hot cache=0 都已对齐；**尚未做 CPU 绑核（GDR 用 numactl --cpunodebind=0）**；GDR 的 HBM 锁频为 GPU 特有（我们 npu-smi 功率/温度稳定）。

### 7.10 绑核与跨机 query 定位（2026-12-30，批次 P3-62 / #183）

- node5 亲和：Kunpeng 950 7592C，lscpu -e：NUMA0=CPU0-95（有内存 64GB），NUMA1=96-191（无内存），NUMA2=192-287（64GB），NUMA3=288-383（无内存）；uburma/davinci 的 numa_node 未暴露（读空）；`taskset`/`nstat`/`ss` 有，无 `numactl`。
- a 场景（10k keys 10s，GDR env，采样 0.01，µs）：

| 组 | Avg | P50 | P99 | P99.9 | P99.99 | 吞吐 MiB/s | query_us | read_us |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| #182 R0（未绑核） | 592.42 | 589.82 | 1081.34 | 1490.94 | 1802.24 | 6746 | 376.5 | 264.9 |
| B1 node5 `taskset -c 0-3` workers=2 | **468.74** | **434.18** | 1097.73 | 1425.41 | 2883.58 | **8525** | 348.3 | **140.3** |
| B2 绑核 + `MC_WORKERS_PER_CTX=1` | **467.65** | 450.56 | 966.65 | 1064.96 | 1490.94 | **8544** | 339.9 | **135.2** |
| B3 node3 master 绑 CPU1（单核） | 510.61 | 462.85 | 1359.87 | 4128.77 | 10486 | 7825 | 385.7 | 146.8 |
| C 跨机 query 诊断（未绑核） | 633.70 | 663.55 | 1097.73 | 1179.65 | 1687.55 | 6306 | 372.2 | 302.8 |

- **绑核（taskset 0-3）收益显著**：read_us 264.9→140.3（wait 241→124），Avg 592→469µs、吞吐 +26%；workers=1 在绑核基础上再改善尾部（P99.9 1425→1065、P99.99 2884→1491），Avg 基本持平（467.65）。
- **master 绑 node3 单核更差**（Avg 511、尾部长），弃用。
- **跨机 query 376µs 不是重连**：10s 15,801 次 query，node5 `TcpActiveOpens` 仅 +10、TIME_WAIT +5（连接复用）；node3 侧无 node5 残留 ESTAB。query_us 仍 340~385µs（GDR 跨机 ~100µs），疑与 node5↔node3 RTT 抖动（TCP echo p99 659µs）/唤醒有关，且 node5 仅 NUMA0/2 有内存（绑核 0-3 属 NUMA0，NIC/NPU 的 NUMA 归属未确认）→ 下一批 #184 查 query_us 分布 + 按 NIC 所在 NUMA 绑核对照。

### 7.11 GDR/GDS 对端最新基准（2026-12 当前阶段 NOF-268/269，用户转来的资料摘要）

资料：`GDR_GDS_项目交接_给NDR_NDS.md`（§3 方法 / §4 结果全表 / §5 踩坑）、`taskbooks/NOF-268.md`（a/c 9 档）、`NOF-269.md`（b/d staging）、`HANDOVER.md` 尾部（NOF-268/269 回执）。**这些文件当前不在本机工作区**（用户仅转来结果速览）。

GDR 4090D、1/1、avg（µs），S/R：

| size | a GDR+mem | c GDS+NoF | b staging+mem | d staging+NoF |
|---|---:|---:|---:|---:|
| 4MB | **278.07 / 279.64** | 352.86 / 524.75 | **383.90 / 382.99** | 442.73 / 669.27 |
| 8MB | 436.80 / 440.40 | 562.61 / 702.29 | 633.05 / 637.28 | 775.52 / 964.01 |

对照我们的现状（4MB 1/1，10k keys，10s，顺序）：
- a：绑核后 468.74µs（GDR 278.07 → 仍慢 1.69×；GDR 4MB a 是跨机 master 口径的当前阶段数，比旧 421.8µs 更低，说明 GDR 当前阶段还有新优化/配置）；
- b：2491µs（GDR 383.90 → 慢 6.5×，主因 staging H2D `aclrtMemcpy` 占 wait ~1.8ms）；
- c/d 我们尚未实现（NoF NPU 直读/中转）。

### 7.12 GDR/GDS 文档（`D:\mooncake nof vsegment\`）要点摘录 → NPU 对照动作

资料位置：`GDR_GDS_项目交接_给NDR_NDS.md`（§3 方法/§4 结果/§5 踩坑）、`第七阶段-代码&文档\gdr项目优化点\README.md`、`GDR优化点清单_2026-12-07.md`、`taskbooks\NOF-268.md`（a/c 9档）、`taskbooks\NOF-269.md`（b/d staging）。当前阶段 master 在 node2（跨机）、node3=memory provider/NoF target，reader=node1 4090D。

- **官方口径（我们对照用）**：`--scenario=segment_read --role=reader --gpu_mode=gdr-peermem|staging --protocol=ub --gpu_device=0 --replica_num=1 --nof_replica_num=0 --global_segment_size=0 --segments=<mem_seg> --master_admin_port=<metrics> --value_size=4MB --batch_size=1 --num_threads=1 --duration=60 --warmup_keys=45 --statis_interval=5 --shuffle_seed=0/<rand> --key_include_value_size=true --verify=false --local_buffer_size=2G`；前缀 `numactl --cpunodebind=0`；env：`MC_HIFREQ_LOG_SAMPLE_RATE=0 MC_STORE_LOCAL_HOT_CACHE_SIZE=0 SPDK_URMA_MAX_IO_SIZE=4194304 MC_SLICE_SIZE=1048576 MC_STORE_UB_POLL_SLEEP_US=0`（b 追加 `MC_UB_STAGING_POOL_PIN=1 MC_UB_STAGING_POOL_SIZE=2147483648`）。
- **关键优化点（与 NPU 映射）**：
  1. **UB 调优**：slice 64K→1M/4M + 1/1 `MC_STORE_UB_POLL_SLEEP_US=0` → UB 180→94.7µs，b 1/1 656→484µs；我们已对齐（slice 1M/sleep0/log0/hot cache=0）。
  2. **CPU 亲和**：GDR 一直用 `numactl --cpunodebind=0`；我们 #183 用 `taskset -c 0-3` 等效验证：a Avg 592→468.74µs（read 265→140）。
  3. **staging 池 pin（E3-N / NOF-269）**：GDR 的 staging H2D 从 pageable 池拷 → 每次 pin/unpin，copy 414→**336µs**（b 1/1 660→568，d 773→681）；做法：`MC_UB_STAGING_POOL_PIN=1` 时对 client buffer 池(2GiB) + UB staging 池(2GiB) 做 `cudaHostRegister(Portable)` 并配对 unregister。**→ 我们 NPU b 的 ~1.8ms wait 极可能同为 pageable H2D 拷贝**：`ub_transport` staging 池目前由 `ub_allocate_memory`→`numa_alloc_local`（pageable），需加 NPU 版 pin（`aclrtHostRegister`/`aclrtMallocHost`，env `MC_UB_STAGING_POOL_PIN=1`、pool 2GiB、配对释放、日志门禁`[staging-pin]`），预期可大幅压 b。
  4. 异步 staging（E3-AK）已否决；NoF chunk 512K 无收益；RAID stripe 256K 变差；16/16 busy poll 无收益（CPU×2.6）。
  5. **HBM 锁频**（GPU 专属）：不锁 17s 后 HBM 10251→405MHz，a 610.81→257.21µs；NPU 需在持续 DMA 下观察 npu-smi 频率/功耗（我们 3×60s avg 638/652/643 稳定，暂未见阶跃）。
  6. **BAR1 32G** 与 **E3-CK（NoF VMM pin ctx 回退）** 是 c/d 阶段参考，a/b 用不到。
- **官方方法学**：9 档 IO size；NOF-268 每格 5 有效轮×60s、NOF-269 1 轮×60s；pilot 10s 定 N；c/d SSD 慢窗口需 filler（140×3MiB）或补丁；`--verify=false` 只验长度不验内容；门禁看日志 `direct_read_submitted_bytes`/`staged_bytes=0`/`cuda_io_submitted>0`/`[staging-pin]`。

### 7.13 query 定位命中：NIC IRQ 绑核（CPU239，NUMA2）纳入 cpuset（2026-12-31，批次 P3-63 / #184）

- node5 网络：`enp38s0`（r8169，BDF 0000:a1:00.0，**numa_node=2**），唯一中断 39 绑死在 **CPU239**（NUMA2）；RPS 关；irqbalance 在跑；UB 设备无 numa_node。
- query_us 分布（10k keys 10s，采样 breakdown）：绑核 0-3 后 query mean 348 / **p50 285** / p90 563 / p99 1008；主体在 200~400µs（非长尾）×
- cpuset 对照（a 场景 10k keys 10s，workers 默认，µs）：

| 组 | cpuset | Avg | P50 | P99 | 吞吐 MiB/s | query mean/p50 | read mean/p50 |
|---|---|---:|---:|---:|---:|---:|---:|
| B1（#183） | 0-3 | 468.74 | 434.18 | 1097.73 | 8525 | 348.3 / 285 | 140.3 / 111 |
| C1 | 192-195 | 547.28 | 512.00 | 1064.96 | 7302 | 370.7 / 368 | 208.0 / 218 |
| C2 | 0-3,192-195 | 543.46 | 483.33 | 1392.64 | 7350 | 397.6 / 377 | 163.1 / 119 |
| C3 | **192-195,239** | **343.06** | 253.95 | 876.54 | **11648** | **164.1 / 89** | 181.2 / 153 |
| C3 repeat | 192-195,239 | 395.19 | 364.54 | 892.93 | 10112 | 221.4 / 134 | 199.4 / 197 |
| C4 对照 | 192-196（不含 239） | 594.20 | 573.44 | 1130.49 | 6726 | 367.1 / 322 | 242.9 / 234 |

- **判读**：把 NIC IRQ 所在核 239 纳入进程 cpuset 后，query mean 348→164µs（p50 285→89）、总 Avg 468.74→343.06µs（repeat 395.19）、吞吐 8525→11648 MiB/s；C4（多一核但不含 239）反而更差 → 差异就是是否包含 IRQ 核 239（client 网络线程与 IRQ 同核/同 NUMA，省去跨 NUMA 唤醒）。至此 a 时延 = query ~164（p50 89）+ read ~181（p50 153），已接近 GDR 跨机 a 278.07µs（1.23×~1.42×）。
- 注意：node3 上有另一 root 进程 `/home/Mooncake/outputs/bin/mooncake_master --rpc_port=17701`（非本任务），后续 pkill 必须用路径前缀，勿用 `pkill -x mooncake_master`。

### 7.14 cpuset 复测 + staging pin（2026-12-31，批次 P3-64 / #185）

- 补丁 0009 应用/重编 BUILD_RC=0（bench md5 438b9fde24757e31ee9877a81ed3d845）。
- a cpuset 复测（10k keys 10s，µs）：`0-3,239` Avg 420.82（P50 425.98，query 285.3/324，read 143.9/113，吞吐 9493 MiB/s）；`192-195,239` Avg **398.65**（P50 364.54，query 210.4/101，read 195.5/196，吞吐 10023 MiB/s）；两次 192-195,239 实测 343.06（#184）/398.65（#185）→ 轮间波动 ~15%，**BEST_CPUSET=192-195,239**。
- b staging pin 对照（同 cpuset 192-195,239，10k keys，10s，µs）：

| 组 | Avg | P50 | P90 | P99 | P99.9 | 吞吐 MiB/s | query mean/p50 | read mean/p50 | wait |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| C1 无 pin（1GiB, pinned=0） | 1372.62 | 1359.87 | 1605.63 | 1818.62 | 2195.45 | 2912.98 | 308.9 / 285 | 1085.6* / 1069 | 1068.5* |
| C2 PIN（2GiB, pinned=1） | **586.76** | **532.48** | 778.24 | 1228.80 | 1490.94 | **6814.11** | 159.4 / 109 | **454.7 / 432** | **438.2** |

（*C1 剔除 1 个 254ms 首读异常样本；C2 n=194 无异常）

- 判据命中：`[staging-pin] aclrtMallocHost staging pool OK size=2147483648`、`registered CPU staging pool base=0x100000c00000 size=2147483648 pinned=1`、`staged_bytes=` 覆盖、verify=true（C3）`Segment verification: errors=0`/failed=0、无 aclError/H2D copy failed。
- **PIN 使 b 降 2.34×（1372.62→586.76µs，吞吐 2913→6814 MiB/s）**；GDR 文档 E3-N/NOF-269 的思路（staging 池必须 pinned）在 NPU 上成立。
- 现状对照 GDR（4090D 1/1）：a 343~399µs vs 278.07（1.23~1.43×）；b 586.76µs vs 383.90（1.53×）；**a 仍比 b 快 ~1.5×**（目标 1 成立）。
- 下一步 #186：按 GDR 官方口径（`--segments`、`--global_segment_size=0`、`--replica_num=1 --nof_replica_num=0`、`--key_include_value_size=true`、`--local_buffer_size=2G`、`--duration=60 --warmup_keys=45 --statis_interval=5 --verify=false`，采样 0）做 a/b 各 3×60s 顺序+随机正式复测（10k keys；注明 wrap 次数），并记录 `Measurement` 门禁行。

### 7.15 a/b 场景 GDR 官方口径正式复测（2026-12-31，批次 P3-65 / #186，10k keys，60s×3 顺序+随机）

环境：node3 master + 10k keys（`--key_include_value_size=true`，段 141.61.84.149:13970）/ node5 reader；`taskset -c 192-195,239`；env `MC_HIFREQ_LOG_SAMPLE_RATE=0 MC_STORE_LOCAL_HOT_CACHE_SIZE=0 MC_SLICE_SIZE=1048576 MC_STORE_UB_POLL_SLEEP_US=0 SPDK_URMA_MAX_IO_SIZE=4194304`；参数含 `--replica_num=1 --nof_replica_num=0 --global_segment_size=0 --segments=... --local_buffer_size=2147483648 --warmup_keys=45 --statis_interval=5 --duration=60 --verify=false --key_include_value_size=true`；b 加 `MC_UB_STAGING_POOL_PIN=1 MC_UB_STAGING_POOL_SIZE=2147483648`。12 轮全部 failed=0、门禁命中、journal/dmesg 干净。

| 组 | Avg µs | P50 | P90 | P99 | P99.9 | P99.99 | 吞吐 MiB/s | 3轮 queries | wrap/60s |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| a 顺序 | 343.09 | 247.81 | 671.74 | 884.74 | 999.42 | 1327.10 | 11674.80 | 526,010 | ~17 |
| a 随机 | 335.66 | 237.57 | 655.36 | 876.54 | 983.04 | 1294.34 | 12035.12 | 542,288 | ~18 |
| b 顺序 | 700.63 | 770.05 | 1024.00 | 1245.18 | 1425.41 | 1703.93 | 5838.80 | 262,928 | ~8.8 |
| b 随机 | 764.67 | 770.05 | 1015.81 | 1245.18 | 1425.41 | 1835.01 | 5229.91 | 235,660 | ~7.9 |

（逐轮：a seq Avg 360.20/320.71/348.37，a rand 341.17/374.60/291.20；b seq 559.61/785.02/757.25（r1 异常快），b rand 755.00/784.33/754.67）

对照 GDR/GDS（4MB 1/1，4090D）：a 278.07µs → 我们 1.21~1.23×；b 383.90µs → 我们 1.83~1.99×；**a 比 b 时延低 51%（顺序：343.09 vs 700.63）/ 56%（随机：335.66 vs 764.67）；吞吐 2.0~2.3×**。
节点处置（用户独占口径）：node3 停掉非本任务 `nvmf_tgt`(930408)、`/home/Mooncake/.../mooncake_master`(841354)；etcd(841256) 未动。

下一步 #187：a 继续优化（workers=1、256K slice、扩 cpuset、网卡回合并/echo RTT），b 复核 r1 异常与切片对照。

### 7.16 a/b 优化筛查（2026-12-31，批次 P3-66 / #187，10s，10k keys，10k keys，`192-195,239`）

网络/中断：enp38s0=r8169；`ethtool -c` rx-usecs=0 rx-frames=1；GRO on/TSO off/RPS 全 0；IRQ39 全在 CPU239。`taskset -c 192-195,239` 下 echo RTT p50 58.4µs/avg 380.5/p99 561.3（有个别 200ms 级离群），未绑核 p50 354µs → 绑核后 p50 大幅改善但抖动仍在。node3 已独占（loadavg 3.6，无他人进程）。

a 场景 10s 筛查（npu-peermem，µs）：

| 组 | 变更 | Avg | P50 | P99 | P99.9 | 吞吐 MiB/s |
|---|---|---:|---:|---:|---:|---:|
| S0 | 基线（1MiB，workers 默认） | 447.34 | 438.27 | 892.93 | 991.23 | 8931.99 |
| **S1** | **MC_WORKERS_PER_CTX=1** | **366.39** | 327.68 | 860.16 | 958.46 | **10905.44** |
| S2 | MC_SLICE_SIZE=262144 | 386.17 | 356.35 | 892.93 | 983.04 | 10346.80 |
| S3 | cpuset 192-207,239（16 核） | 548.24 | 507.90 | 991.23 | 1179.65 | 7291.20 |
| S4 | cpuset 192-195（不含 239） | 539.60 | 503.81 | 1048.58 | 1409.02 | 7406.72 |

b 场景 10s 复核（npu-staging + PIN，µs）：

| 组 | 参数 | Avg | P50 | P99 | P99.9 | 吞吐 MiB/s |
|---|---|---:|---:|---:|---:|---:|
| B0 r1/r2 | 基线 1MiB | 800.88 / 811.41 | 819.20 | 1277.95 / 1294.34 | 1409.02 / 1425.41 | 4991.57 / 4926.47 |
| B1 | slice 256KB | 839.38 | 843.77 | 1343.49 | 1458.17 | 4762.48 |
| B2 | slice 4MB | 699.75 | 688.13 | 1179.65 | 1376.26 | 5713.09 |
| **B0+w1** | **基线 + MC_WORKERS_PER_CTX=1** | **631.13** | 589.82 | 1130.49 | 1409.02 | **6334.45** |

结论：a 侧 workers=1 最优（366.39µs，-18% vs S0）；b 侧 workers=1 最优（631.13µs，-21% vs B0）、4MB slice 次之（699.75）；#186 的 b 559/586 未在 10s 下复现（B0 两次 801/811，与 60s 其余 5 轮 754~785 同档）→ b 属轮间波动/快态个例，非时长导致；pin 均命中 pinned=1。下一步 #188：combos（a w1+256K、b w1+4MB）10s 预筛 + a/b 最优配置 60s×3 顺序+随机正式复测 + 0.01 采样取 query/read 分项。

### 7.17 a/b 最优配置正式 60s×3（2026-12-31，批次 P3-67 / #188，10k keys，GDR 口径）

配置：a = `MC_WORKERS_PER_CTX=1` + `MC_SLICE_SIZE=1048576`；b = `MC_WORKERS_PER_CTX=1` + `MC_SLICE_SIZE=4194304` + `MC_UB_STAGING_POOL_PIN=1 MC_UB_STAGING_POOL_SIZE=2147483648`；`taskset -c 192-195,239`；GDR env/参数；12 轮 failed=0、门禁命中、journal/dmesg 干净。

| 组 | Avg µs | P50 | P90 | P99 | P99.9 | P99.99 | 吞吐 MiB/s | wrap/60s | vs GDR（278.07/383.90） |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| a 顺序 | **304.11** | 182.27 | 606.21 | 819.20 | 942.08 | 1277.95 | 13163.65 | ~20 | 1.094× |
| a 随机 | **312.50** | 184.32 | 647.17 | 819.20 | 925.70 | 1163.26 | 12871.69 | ~19 | 1.124× |
| b 顺序 | **683.97** | 688.13 | 917.50 | 1163.26 | 1343.49 | 1687.55 | 5847.32 | ~9 | 1.782× |
| b 随机 | **678.21** | 688.13 | 909.31 | 1130.49 | 1343.49 | 1753.09 | 5899.41 | ~9 | 1.767× |

- 逐轮 a seq 297.93/292.36/322.03，a rand 281.29/343.24/312.97；b seq 665.48/696.31/690.13，b rand 696.72/686.15/651.75。
- **a 比 b 时延低 55.5%（顺序）/ 53.9%（随机）**（b/a=2.25/2.17×）。
- 10s/0.01 采样分项：A2 a（w1+1MiB）query mean 184.3/p50 96、read mean 152.2/p50 102；A3 b（w1+4M+PIN）query mean 286.2/p50 289、read mean 451.6/p50 427。
- 下一步 #189：a 细筛（4M slice、GRO off、热缓存）+ b 细筛（扩 cpuset 16 核、pool 4GiB、2M slice、热缓存），10s 筛查。

### 7.18 a/b 细筛与 query 双峰发现（2026-12-31，批次 P3-68 / #189，10s，10k keys，0.01 采样）

- 无稳定配置胜出：a 唯一明确变差 256K（424.64）；A0/A1/A3 落 348~366（A0 复测 365.85/360.89 稳定）；A2（gro off）3 次 325.26/425.48/298.08 波动大不可复现。b：B0 681.88/695.90 稳定；B1 16 核 735.70 更差；B4 热缓存 728.16 更差；B3 2M 672.74 噪声内；B2 4GiB 池 504.54 未复现（复测 717/712）。
- **关键发现：query_us 双峰**——快档 ~90µs（<150）vs 慢档 290~500µs，每轮“快档占比”不同（a 39~68%、b 8~33%，B2 首跑 99%）；Avg 与快档占比强相关（B2 99% → query 94、Avg 504.54；16% → Average 717）。10s 单轮噪声主要来自 query 档位占比。
- 频率无异常：CPU 192-195/239 全程 2.3GHz；HBM usage 3~4%。
- 机制假设（下一步 #190）：node5 cpuidle LPI-1 latency=300µs（#182 A 测到），睡眠唤醒慢档 ~300µs，与双峰 90 vs ~300µs 吻合；b 的 read 稳定 431~470，Avg 波动也由 query 驱动。

### 7.19 禁用 LPI-1 消除 query 双峰（2026-12-31，批次 P3-69 / #190，10s，10k keys，0.01 采样）

- node5 cpuidle：state0 POLL(lat 0) / state1 LPI-0(lat 2) / state2 LPI-1(lat 300µs)；`usage` 显示深睡常见。
- a（w1+1MiB，`taskset -c 192-195,239`）：G0 基线 3 轮 Avg 417.49/373.37/336.80（快档 44/55/58%，query 均 222.8，read 均 153.1）；**G2 禁用 5 核 LPI-1：176.59/177.05/179.13（均 177.59，快档 100%，query 均 84.9，read 均 99.4，P99 中位 196.61，吞吐 22499 MiB/s）**；G3（+gro off）=176.43 无额外收益。
- busy-loop（nice -n 19 yes ×5 核）反向恶化到 Avg 5475.14（query 4005.9，read 1708.7，快档 0%）→ **否决**（占满核导致 reader 被抢占）。
- b（w1+4MiB+PIN）**禁用 LPI-1：487.25/487.45/484.85（均 487.25，快档 100%，query 均 87.5，read 均 408.8，P99 中位 524.29，吞吐 8206 MiB/s）**；vs #189 B0 681.88/695.90 降 ~28.6%，read 自身 467.5→408.8（-12%）。
- 对照 GDR 基准（278.07 / 383.90）：**a 177.59 = 0.639×（比 GDR 快 36%）；b 487.25 = 1.269×**；a 比 b 低 63.6%（b/a=2.744×）。
- 机制：LPI-1 300µs 唤醒是 query 双峰（~90 vs 290~500µs）根因；禁用后单峰、3 轮波动 ±0.7%。系统改动已恢复（cpuidle disable 回 0、GRO on、yes 清理）。
- 下一步 #191：稳定态下重筛切片/池（a 1M/4M/256K；b 1M/2M/4M/4GiB 池），再做 a/b 最优配置 60s×3 顺序+随机正式复测（保持 LPI-1 禁用，跑完恢复）。

### 7.20 a/b 稳定态正式 60s×3（2026-12-31，批次 P3-70 / #191，10k keys，LPI-1 全程禁用）

A 组 10s×2 重筛（禁 LPI-1，0.01 采样）：a S_a0(1M) 175.92 vs 4M 174.70（噪声内）vs 256K 182.63（+3.8% 差）；b 4M+PIN2G 494.57 vs 1M 489.91 vs 2M 481.29 vs 4M+PIN4G 480.46（4GiB/2M 略优 ~2.8%）；选 a=1MiB，b=4MiB+4GiB 池。GRO 保持 on。

| 组 | Avg µs | P50 | P90 | P99 | P99.9 | P99.99 | 吞吐 MiB/s | vs GDR（278.07/383.90） |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| a 顺序 | **175.43** | 178.18 | 186.37 | 198.66 | 221.18 | 688.13 | 22784.71 | **0.631×（快 36.9%）** |
| a 随机 | **176.94** | 178.18 | 184.32 | 196.61 | 215.04 | 647.17 | 22586.87 | **0.636×（快 36.4%）** |
| b 顺序 | **487.23** | 491.52 | 507.90 | 524.29 | 606.21 | 1114.11 | 8206.71 | 1.269× |
| b 随机 | **487.29** | 491.52 | 507.90 | 524.29 | 606.21 | 1097.73 | 8205.41 | 1.269× |

- a 比 b 低 **64.0%（顺序）/ 63.7%（随机）**；12 轮 failed=0、门禁命中、journal/dmesg 干净；cpuidle 已恢复。
- 与 #188（未禁 LPI-1）比：a 304.11/312.50→175.43/176.94（-42%/-43%）；b 683.97/678.21→487.23/487.29（-29%/-28%）；吞吐 a 13163→22785 MiB/s、b 5847→8207 MiB/s。
- 写入 summary 文档：`doc/mooncake_npu_ab_optimization_summary_2026-12-31.md`（已同步最终值）。

### 7.21 c/d 场景打通（2026-12-31，批次 P3-77 / #198，4MB 1/1，200 keys，10s 冒烟）

环境：node3 单盘 `/dev/nvme0n1` + 我方 nvmf_tgt（4457，max_io 4MB，SPDK v26.09）→ `nof_register` 注册 8GiB NoF 段 → host writer 预填 200 keys；node5 新 build_nof（USE_NOF/URMA/GPU_DIRECT=ON，补充补丁 0010~0014）；`taskset -c 192-195,239`；LPI-1 未禁（仅冒烟）。

| 场景 | 判据（命中） | Avg µs | P50 | P99 | 吞吐 MiB/s | 说明 |
|---|---|---:|---:|---:|---:|---|
| **c**（npu-peermem + NoF 直写） | `NoF GPU Direct available: yes`；`Requested NoF path: urma/npu-domain`；`NPU provider registered reg_mode=peer`；`created NPU memory domain npu:mooncake:0`；`buffer_domain: host_io=0 cuda_io_submitted=204704 cuda_io_success=204704`；`staged_bytes=0`；`spdk_urma_regs: accelerator_attempts=1 peer_memory=1 failures=0`；dmesg GPU P2P pin+SG OK | **1576.68** | 1589.25 | 2097.15 | 2535.62 | failed=0；peer-memory 直写生效 |
| **d**（npu-staging + NoF） | `Set MC_UB_GPU_MODE=staging`；`Requested NoF path: urma/npu-domain`；`buffer_domain: host_io=140288 cuda_io_submitted=0`；`staged_bytes=0`；failed=0 | **2308.40** | 2326.53 | 2883.58 | 1732.21 | host temp + ACL H2D；无 pin 优化 |

- c 比 d 低 31.7%（1577 vs 2308µs），方向符合预期。
- 性能对照注意：本批 c/d 是 **node3 单盘** /dev/nvme0n1（NDS 单盘裸读 4MB 912.6µs），GDR 当前阶段 c 352.86 / d 442.73µs 是 **11 盘 RAID0 strip128**；同层对比需先起 11 盘 RAID0 NoF target（后续）。
- 关键改动链：0010（NPU NoF domain/provider + staging 绕过）→0011（CUDAToolkit 门控）→0012（SPDK include PUBLIC）→0013（去 -lbsd）→0014（EnsureAscendAcceleratorDeviceLinked 强制链入）。
- 运行前提（#197 记录）：node3 master/writer 需 root + `SPDK_URMA_CAPSULE_TRANSPORT=urma SPDK_URMA_EID_INDEX=6 SPDK_URMA_DEV_NAME=udmac0d1e2`；node3 需 `/tmp/mc_run/lib` 48 个 .so；node5 bench 运行 `LD_LIBRARY_PATH` 加 `/root/nds_work/deps/usr/lib64`（libisal.so.2）。
- 下一步 #199：10k keys（NoF 段注册 64GiB）+ LPI-1 禁用 + `taskset 192-195,239` 下 c/d 4MB 1/1 60s×3 顺序/随机正式数据（单盘口径）。

### 7.22 c/d 4MB 1/1 正式数据（单盘，2026-12-31，批次 P3-78 / #199，10k keys，60s×3，LPI-1 禁用）

- 环境：node3 单盘 `/dev/nvme0n1` NoF target（4457，64GiB 段，预填 10k keys=40GiB）；node5 `taskset -c 192-195,239`，LPI-1 禁用，GDR 参数/环境；12 轮 failed=0，门禁全命中（c：host_io=0、cuda_io_submitted=cuda_io_success≈1.93~1.97M、peer_memory=1、staged_bytes=0；d：host_io≈0.94~1.16M、cuda_io=0、staged_bytes=0）。

| 组 | Avg µs | P50 | P90 | P99 | P99.9 | P99.99 | 吞吐 MiB/s |
|---|---:|---:|---:|---:|---:|---:|---:|
| c 顺序 | **976.93** | 958.46 | 1196.03 | 1310.72 | 1425.41 | 1785.86 | 4093.86 |
| c 随机 | **992.91** | 991.23 | 1196.03 | 1277.95 | 1343.49 | 1753.09 | 4028.16 |
| d 顺序 | **1784.32** | 1638.40 | 1851.39 | 2048.00 | 2195.45 | 2588.67 | 2262.62 |
| d 随机 | **1731.48** | 1720.32 | 1949.69 | 2048.00 | 2129.92 | 2686.97 | 2309.97 |

- **c 比 d 低 45.3%（顺序）/ 42.7%（随机）**；吞吐 c 为 d 的 1.81×/1.74×。
- 与 GDR 对照（11 盘 RAID0）：c 976.93/992.91 = 2.77×/2.81×；d 1784.32/1731.48 = 4.03×/3.91×（我们是单盘，硬件口径不同不可直比）。
- 已知启动 flake：首次 c_seq_r1 在分配 probe qpair 时 `nvme_urma_process_capsule_cr: capsule completion failed: status=10`（`alloc probe spdk_nvme_qpair failed` → `NoF whole-pool registration ... failed`），原参数重跑 rc=0；后续批次遇到可重试并记录。
- 下一步 #200：node3 建立 11 盘 RAID0（SPDK `bdev_raid_create -z 128 -r raid0`，superblock=false），重测 c/d 4MB 1/1 正式（对齐 GDR 当前阶段）；再 #201 5 盘 RAID0（对齐旧阶段）。
