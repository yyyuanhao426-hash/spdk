# Standalone out-of-tree build for udma_npu_bridge.ko.
# Requires:
#   - kernel build tree (KDIR)
#   - hal_kernel_p2p_get_pages/put_pages CRCs in N_HAL_SYMS (Module.symvers
#     format, extracted from asdrv_svm.ko)
#   - udma_register_gpu_p2p_ops CRC in UDMA_SYMVERS (the Module.symvers
#     produced when udma.ko was built out-of-tree, e.g.
#     /root/sp5_udma_p2p/udma/Module.symvers)
obj-m := udma_npu_bridge.o

KDIR ?= /lib/modules/$(shell uname -r)/build
N_HAL_SYMS ?= /root/npu_bridge/hal_syms.symvers
UDMA_SYMVERS ?= /root/sp5_udma_p2p/udma/Module.symvers

ccflags-y += -I$(src)

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) \
		KBUILD_EXTRA_SYMBOLS="$(abspath $(N_HAL_SYMS)) $(abspath $(UDMA_SYMVERS))" \
		modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
