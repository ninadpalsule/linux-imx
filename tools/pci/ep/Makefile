# SPDX-License-Identifier: GPL-2.0-only
# Test tool of pcie-ep-notify that runs on the endpoint.
# Build with "make -C tools/pci/ep".
CFLAGS ?= -O2
CFLAGS += -Wall -Wextra

all: pcie-ep-notify-test

pcie-ep-notify-test: pcie-ep-notify-test.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

clean:
	rm -f pcie-ep-notify-test

.PHONY: all clean
