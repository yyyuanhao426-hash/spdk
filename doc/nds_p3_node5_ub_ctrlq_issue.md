# node5 UB ctrlq 应答异常问题单（供厂商/设备侧团队确认）

## 环境

- 设备：Ascend 950PR（A310-50-C00MM304A2 / 957b），NPU 0，PCIe 0000:A2:00.0，slot 5
- 主机：openEuler 24.03，内核 6.6.0-188.0.0.170.oe2403sp5.aarch64，CANN 9.1.0
- 驱动：25.6.rc1（已对照 25.1.rc1，现象相同）；固件：9.0.0.200.200（两个驱动包配套固件版本相同）
- ubase fw：6.0.23.17；ubctl fw：B0600_1711

## 现象

1. `aclInit()` 成功；`aclrtSetDevice(0)` 返回 **507033**（plog: `device retain error`）；
   `/dev/devmm_svm` 缺失（`/dev/davinci0`、`/dev/davinci_manager`、`/dev/hisi_hdc`、`/dev/ubdevm` 存在）。
2. 驱动日志（asdrv_ub ring buffer）：
   - `ubdrv_get_all_pair_dev_info` → `User ctrl get dev_num unsuccessful. (ret=-8)`
   - `ubdrv_pair_info_work_sched` → `Get pair info unsuccessful, wait call notice. (ret=-8)`
   - 之后：`ubdrv_sync_soc_res ... Send failed (dev_id=0; ret=-22)` → `Invalid msg_dev (dev_id=0)` →
     trs `Alloc sq mem failed` / esched `ret=-12` / UDMA ctrlq `-8/-22` / `token_val failed(-95)` / `pcie_id_info failed`。
3. 内核 ubase 侧（开调试后）：
   - `ubase 00007: (pid 1998) ctrlq recv failed resp for seq = 21, opcode = 0x11, service_type = 0x2, ret = 8.`
     （对应 ubdrv pair-dev 查询：UDMA_USER_CTL_QUERY_PAIR_DEVNUM）
   - `ubase 00007: UDMA: get device resource send ctrl queue message failed, ret=-8.`
   - ACL 触发时另一条：`opcode = 0x2, service_type = 0x5, ret = 22`（host UBMEM 查询）
4. 现象在 25.6.rc1 与 25.1.rc1（各自配套固件 9.0.0.200.200）下一致；独立重启共 5 次稳定复现。

## 已排除

- 驱动/固件版本（25.1 与 25.6 同 -8）
- 模块版本/符号（ubus in-tree 2.0.5，ub_irq_vector 存在于 kallsyms；asdrv_ub 依赖全部满足）
- 开机加载时序（mami_fmdevm 首次插入失败后重试成功：USI/ubdevm 初始化成功 `mng_add_dev_to_udm ret=0 devid=0`）
- 无 eid_index 相关日志（`ubdrv_init_h2d_eid_index` 从未执行）

## 待确认的 3 个问题

1. 设备对 `service_type=0x2 (UBASE_CTRLQ_SER_TYPE_DEV_REGISTER) / opcode=0x11` 的 ctrlq 请求
   回 `resp_ret=8` 是什么含义？（该请求即 udma 的 pair-dev 查询）
2. `service_type=0x5 / opcode=0x2` → `resp_ret=22`（host UBMEM 查询）为何失败？
3. 设备侧为何一直未发起 host 的 link-chan 注册/online（asdrv_ub 在等 `ubdrv_pair_info_call_process`
   回调，从未收到）？

## 附

- 疑似：`opcode=0x11` 不在现有头文件 `opc_type_dev_register` 枚举内（已知 0x02/0x03/0x13/0x14/0x15/0x20），
  请提供匹配版本头文件/固件以确认命名与应答语义。
- 设备配置状态：ubase 00007 支持 udma/ctrlq/mbx/ub_link；ube state 0x10000000061；
  activate dev count: 0；mbx_stats: event_hw_cnt=523, cmd_timeout_cnt=0, seq_num_err_cnt=0；
  ubctl 端口 2/3/6/7 up（400G），0/1/4/5/8 down。
