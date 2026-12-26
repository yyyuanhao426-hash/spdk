# SPDX-License-Identifier: GPL-2.0+
#
# SP5 udma + GPU/NPU peer-memory (gpu_p2p ops) patch.
# Build with:
#   make -C <KDIR> M=$(PWD) CONFIG_UB_UDMA=m \
#        NV_P2P_HEADER_PATH=<dir containing nv-p2p.h> modules

NV_P2P_HEADER_PATH ?=
ccflags-y += -I$(NV_P2P_HEADER_PATH)

udma-$(CONFIG_UB_UDMA) := udma_main.o udma_cmd.o udma_common.o udma_ctx.o udma_db.o \
	     udma_tid.o udma_eq.o udma_jfc.o \
	     udma_ctrlq_tp.o udma_eid.o udma_ctl.o udma_segment.o udma_seg_tree.o \
	     udma_dfx.o udma_jfs.o udma_jetty.o udma_jfr.o udma_mue.o udma_jetty_group.o \
	     udma_gpu_p2p.o udma_safe_mode.o

obj-m := udma.o
