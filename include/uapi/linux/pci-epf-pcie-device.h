/* SPDX-License-Identifier: GPL-2.0-or-later WITH Linux-syscall-note */
/*
 * Channel table at the start of BAR0 of pci-epf-pcie-device.
 *
 * The endpoint fills in the table when it comes up. The host reads it to find
 * out which channels exist, which MSI vector the endpoint raises for each
 * of them, and the MSI doorbell for the host to interrupt the endpoint. All
 * fields are little endian. The rest of BAR0, starting at @data_off, is
 * shared memory; how it is divided between channels is left to the users of
 * the channels.
 */
#ifndef _UAPI_LINUX_PCI_EPF_PCIE_DEVICE_H
#define _UAPI_LINUX_PCI_EPF_PCIE_DEVICE_H

#include <linux/types.h>

/* Channel numbers are 0 .. PCIE_EP_MAX_CHAN - 1; channel n uses MSI vector n + 1 */
#define PCIE_EP_MAX_CHAN	8

/* Bytes at the start of BAR0 that are reserved for the table */
#define PCIE_EP_TABLE_SIZE	4096

#define PCIE_EP_TABLE_MAGIC	0x50454350	/* "PCEP" */
#define PCIE_EP_TABLE_VERSION	2

#define PCIE_EP_NO_BAR		0xffffffffU

/* struct pcie_ep_table_chan.flags */
#define PCIE_EP_CHAN_F_ENABLED	(1U << 0)	/* a client uses the channel */

/**
 * struct pcie_ep_table_chan - one channel
 * @flags:      PCIE_EP_CHAN_F_*
 * @msi_vector: MSI vector (1 based) the endpoint raises for the channel
 * @bmc_kick:   incremented on every kick of the host, also when the host has
 *              not enabled the vector, so that a host that polls sees it
 * @host_kick:  incremented by the host on every kick of the endpoint, after
 *              it has put its data in the shared memory. The endpoint
 *              polls it or receives an MSI doorbell; it starts at zero each
 *              time the endpoint comes up.
 */
struct pcie_ep_table_chan {
	__le32 flags;
	__le32 msi_vector;
	__le32 bmc_kick;
	__le32 host_kick;
};

/**
 * struct pcie_ep_table - the table
 * @magic:      PCIE_EP_TABLE_MAGIC; written last, so the table is valid only
 *              when it reads back
 * @version:    PCIE_EP_TABLE_VERSION
 * @nchan:      number of entries in @chan
 * @entry_size: size of one entry of @chan, so that a newer entry can grow
 * @data_off:   offset in BAR0 of the shared memory
 * @db_bar:     BAR number of the MSI doorbell, or PCIE_EP_NO_BAR if none
 * @db_offset:  offset in @db_bar of the MSI doorbell register
 * @db_data:    32 bit data value to write to ring the doorbell
 * @reserved:   zero
 * @chan:       the channels
 */
struct pcie_ep_table {
	__le32 magic;
	__le16 version;
	__le16 nchan;
	__le32 entry_size;
	__le32 data_off;
	__le32 db_bar;
	__le32 db_offset;
	__le32 db_data;
	__le32 reserved;
	struct pcie_ep_table_chan chan[PCIE_EP_MAX_CHAN];
};

#endif /* _UAPI_LINUX_PCI_EPF_PCIE_DEVICE_H */
