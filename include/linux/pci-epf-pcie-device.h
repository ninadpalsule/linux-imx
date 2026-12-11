/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Hooks of the PCIe endpoint function pci-epf-pcie-device for client
 * drivers.
 *
 * The endpoint function owns BAR0. A client driver uses one of the numbered
 * channels to learn when the BAR0 shared memory is usable and to interrupt
 * the host. The kernel does not know what a channel is used for.
 */
#ifndef _LINUX_PCI_EPF_PCIE_DEVICE_H
#define _LINUX_PCI_EPF_PCIE_DEVICE_H

#include <linux/types.h>
#include <uapi/linux/pci-epf-pcie-device.h>

/**
 * struct pcie_ep_client_ops - callbacks of a channel client
 * @up:   the shared memory is mapped and the endpoint is ready. @virt, @phys
 *        and @size describe the part of BAR0 after the channel table; they
 *        are valid until @down is called.
 * @down: the shared memory is about to go away; stop using it and the
 *        interrupt
 * @host_kick: optional. The host has kicked the channel: @count is the value
 *        of the host_kick counter in the channel table, which counts from
 *        zero when the endpoint comes up and wraps at 32 bits. Called once
 *        per change seen, so several kicks can be reported as one; the
 *        host's data is in the shared memory by then. The counter is polled
 *        every "host_poll_ms" (see pci-epf-pcie-device), and only while at
 *        least one client has this callback.
 *
 * All are called in process context with a lock held that the functions
 * below also take, so they must not sleep or call those functions.
 */
struct pcie_ep_client_ops {
	void (*up)(void *ctx, void *virt, dma_addr_t phys, size_t size);
	void (*down)(void *ctx);
	void (*host_kick)(void *ctx, u32 count);
};

#if IS_ENABLED(CONFIG_PCI_EPF_PCIE_DEVICE)
/*
 * Only one client per channel; -EBUSY if the channel is taken, -EINVAL if
 * @ch is out of range. The channel is marked enabled in the channel table
 * while the client is registered and the endpoint is up. @up is called at
 * once if the endpoint is already up.
 */
int pcie_ep_register_client(unsigned int ch,
			    const struct pcie_ep_client_ops *ops, void *ctx);
/* Calls @down first if the endpoint is up. */
void pcie_ep_unregister_client(unsigned int ch);
/*
 * Raise the MSI of channel @ch (vector @ch + 1) to the host. -ENOTCONN if the
 * endpoint is down or the host has not enabled that many vectors; the
 * channel's bmc_kick counter in the table has been incremented anyway. May
 * sleep.
 */
int pcie_ep_raise(unsigned int ch);
#endif

#endif /* _LINUX_PCI_EPF_PCIE_DEVICE_H */
