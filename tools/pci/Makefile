# SPDX-License-Identifier: GPL-2.0-only
# Host side test tool for pci-epf-pcie-device. Build with "make -C tools/pci".
CFLAGS ?= -O2
# -idirafter: the system linux/types.h is used, not the one of the kernel tree
CFLAGS += -Wall -Wextra -idirafter ../../include/uapi

all: pcie-ep-host

pcie-ep-host: pcie-ep-host.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

clean:
	rm -f pcie-ep-host

.PHONY: all clean
