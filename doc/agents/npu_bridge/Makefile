# Standalone out-of-tree build for udma_npu_bridge.ko.
# Requires:
#   - kernel build tree (KDIR)
#   - hal_kernel_p2p_get_pages/put_pages CRCs in N_HAL_SYMS (Module.symvers
#     format; extract from asdrv_svm.ko __kcrctab_gpl section, see task doc)
obj-m := udma_npu_bridge.o

KDIR ?= /lib/modules/$(shell uname -r)/build
N_HAL_SYMS ?= /home/tools/app/p23_nv/Module.symvers

ccflags-y += -I$(src)

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) \
		KBUILD_EXTRA_SYMBOLS=$(abspath $(N_HAL_SYMS)) \
		modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
