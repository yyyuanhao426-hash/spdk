#  SPDX-License-Identifier: BSD-3-Clause
#

SPDK_ROOT_DIR := $(abspath $(CURDIR)/../..)
include $(SPDK_ROOT_DIR)/mk/spdk.common.mk

SO_VER := 1
SO_MINOR := 0

CXX_SRCS = urma_rel.cpp
LIBNAME = urma_rel
CXXFLAGS := $(filter-out -std=c++11,$(CXXFLAGS)) -std=c++17
ifeq ($(CONFIG_URMA_RELIABILITY_DIR),)
CFLAGS += -I/usr/include/ub/umdk/urma -I/usr/local/include
LDFLAGS += -L/usr/local/lib -L/usr/lib
else
CFLAGS += -I$(CONFIG_URMA_RELIABILITY_DIR)/include \
	-I$(CONFIG_URMA_RELIABILITY_DIR)/ub-reliability/include \
	-I$(CONFIG_URMA_RELIABILITY_DIR)/ub-reliability-core/include \
	-I$(CONFIG_URMA_RELIABILITY_DIR)
LDFLAGS += -L$(CONFIG_URMA_RELIABILITY_DIR)/lib -L$(CONFIG_URMA_RELIABILITY_DIR)/lib64
endif
ifeq ($(CONFIG_URMA_DIR),)
CFLAGS += -I/usr/include/ub/umdk/urma
else
CFLAGS += -I$(CONFIG_URMA_DIR)/include/ub/umdk/urma -I$(CONFIG_URMA_DIR)/include \
	-I$(CONFIG_URMA_DIR)/src/urma/lib/urma/core/include \
	-I$(CONFIG_URMA_DIR)/src/urma/lib/urma/bond/include
endif
LOCAL_SYS_LIBS += -lstdc++ -lpthread

SPDK_MAP_FILE = $(abspath $(CURDIR)/urma_rel.map)

include $(SPDK_ROOT_DIR)/mk/spdk.lib.mk
