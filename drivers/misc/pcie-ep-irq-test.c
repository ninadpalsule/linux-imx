// SPDX-License-Identifier: GPL-2.0-only
/*
 * pcie-ep-irq-test: host side test of the interrupts of the PCIe endpoint
 * function pci-epf-pcie-device.
 *
 * Binds to the endpoint, reads the channel table at the start of BAR0
 * (include/uapi/linux/pci-epf-pcie-device.h), enables MSI and requests the
 * vector of each channel. It counts the interrupts of each channel, so that
 * a write to /dev/pcie-ep-notifyN on the endpoint can be seen on the host:
 *
 *   cat /sys/bus/pci/devices/<dev>/irq_counts
 *   channel 0: msi vector 1, irqs 3, bmc_kick 3
 *
 * "bmc_kick" is the counter that the endpoint increments before it raises
 * the interrupt. When it is larger than "irqs" the endpoint kicked the host
 * but the interrupt did not arrive, for example because the endpoint has
 * found the vector not enabled, or a lost interrupt on the way.
 *
 * pci_endpoint_test has the same PCI ID. If that driver is built in, it owns
 * the device, so move the device to this driver:
 *
 *   echo <dev> > /sys/bus/pci/drivers/pci_endpoint_test/unbind
 *   echo <dev> > /sys/bus/pci/drivers/pcie_ep_irq_test/bind
 *
 * Copyright 2026 IBM Corp.
 */

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/sysfs.h>
#include <uapi/linux/pci-epf-pcie-device.h>

#define DRV_NAME		"pcie_ep_irq_test"
#define PCIE_EP_DEVICE_ID	0x0808
#define BAR_TABLE		0

struct pcie_ep_irq_chan {
	struct pcie_ep_irq_test	*t;
	unsigned int		ch;
	unsigned int		vector;	/* MSI vector from the table, 1 based */
	atomic_t		irqs;
};

struct pcie_ep_irq_test {
	struct pci_dev		*pdev;
	void __iomem		*table;
	unsigned int		nchan;
	unsigned int		entry_size;
	struct pcie_ep_irq_chan	chan[PCIE_EP_MAX_CHAN];
};

/* Read a field of the entry of a channel, e.g. offsetof(..., bmc_kick) */
static u32 pcie_ep_irq_chan_read(struct pcie_ep_irq_test *t, unsigned int ch,
				 size_t field)
{
	return readl(t->table + offsetof(struct pcie_ep_table, chan) +
		     ch * t->entry_size + field);
}

#define PCIE_EP_BMC_KICK	offsetof(struct pcie_ep_table_chan, bmc_kick)
#define PCIE_EP_MSI_VECTOR	offsetof(struct pcie_ep_table_chan, msi_vector)

static irqreturn_t pcie_ep_irq_test_isr(int irq, void *data)
{
	struct pcie_ep_irq_chan *c = data;
	struct pcie_ep_irq_test *t = c->t;

	atomic_inc(&c->irqs);
	dev_info_ratelimited(&t->pdev->dev, "channel %u: interrupt, bmc_kick %u\n",
			     c->ch,
			     pcie_ep_irq_chan_read(t, c->ch, PCIE_EP_BMC_KICK));

	return IRQ_HANDLED;
}

static ssize_t irq_counts_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct pcie_ep_irq_test *t = dev_get_drvdata(dev);
	ssize_t len = 0;
	unsigned int ch;

	for (ch = 0; ch < t->nchan; ch++) {
		struct pcie_ep_irq_chan *c = &t->chan[ch];
		u32 kick = pcie_ep_irq_chan_read(t, ch, PCIE_EP_BMC_KICK);

		len += sysfs_emit_at(buf, len, "channel %u: msi vector %u, irqs %d, bmc_kick %u\n",
				     ch, c->vector, atomic_read(&c->irqs), kick);
	}

	return len;
}
static DEVICE_ATTR_RO(irq_counts);

static struct attribute *pcie_ep_irq_test_attrs[] = {
	&dev_attr_irq_counts.attr,
	NULL,
};
ATTRIBUTE_GROUPS(pcie_ep_irq_test);

/* Check the table; fills in nchan and entry_size */
static int pcie_ep_irq_test_check_table(struct pcie_ep_irq_test *t)
{
	struct device *dev = &t->pdev->dev;
	void __iomem *tab = t->table;
	unsigned int nchan, entry_size;

	if (pci_resource_len(t->pdev, BAR_TABLE) < PCIE_EP_TABLE_SIZE ||
	    readl(tab + offsetof(struct pcie_ep_table, magic)) != PCIE_EP_TABLE_MAGIC) {
		dev_err(dev, "no channel table at the start of BAR%d\n", BAR_TABLE);
		return -ENODEV;
	}

	if (readw(tab + offsetof(struct pcie_ep_table, version)) != PCIE_EP_TABLE_VERSION) {
		dev_err(dev, "unknown channel table version %u\n",
			readw(tab + offsetof(struct pcie_ep_table, version)));
		return -ENODEV;
	}

	nchan = readw(tab + offsetof(struct pcie_ep_table, nchan));
	entry_size = readl(tab + offsetof(struct pcie_ep_table, entry_size));
	if (!nchan || nchan > PCIE_EP_MAX_CHAN ||
	    entry_size < sizeof(struct pcie_ep_table_chan) ||
	    offsetof(struct pcie_ep_table, chan) + nchan * entry_size > PCIE_EP_TABLE_SIZE) {
		dev_err(dev, "the channel table is not valid (%u channels, entries of %u bytes)\n",
			nchan, entry_size);
		return -ENODEV;
	}

	t->nchan = nchan;
	t->entry_size = entry_size;

	return 0;
}

static void pcie_ep_irq_test_free_irq_vectors(void *data)
{
	struct pci_dev *pdev = data;

	pci_free_irq_vectors(pdev);
}

static int pcie_ep_irq_test_probe(struct pci_dev *pdev,
				  const struct pci_device_id *id)
{
	struct device *dev = &pdev->dev;
	struct pcie_ep_irq_test *t;
	unsigned int ch;
	int nvec, ret;

	t = devm_kzalloc(dev, sizeof(*t), GFP_KERNEL);
	if (!t)
		return -ENOMEM;
	t->pdev = pdev;
	pci_set_drvdata(pdev, t);

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;

	t->table = pcim_iomap_region(pdev, BAR_TABLE, DRV_NAME);
	if (IS_ERR(t->table))
		return PTR_ERR(t->table);

	ret = pcie_ep_irq_test_check_table(t);
	if (ret)
		return ret;

	/* An MSI is a write that the endpoint makes: bus mastering must be on */
	pci_set_master(pdev);

	nvec = pci_alloc_irq_vectors(pdev, 1, t->nchan, PCI_IRQ_MSI);
	if (nvec < 0) {
		dev_err(dev, "cannot enable MSI: %d\n", nvec);
		return nvec;
	}

	ret = devm_add_action_or_reset(dev, pcie_ep_irq_test_free_irq_vectors, pdev);
	if (ret)
		return ret;

	dev_info(dev, "MSI enabled with %d vectors for %u channels\n", nvec,
		 t->nchan);

	for (ch = 0; ch < t->nchan; ch++) {
		struct pcie_ep_irq_chan *c = &t->chan[ch];
		unsigned int vec = pcie_ep_irq_chan_read(t, ch, PCIE_EP_MSI_VECTOR);

		c->t = t;
		c->ch = ch;
		c->vector = vec;
		if (!vec || vec > (unsigned int)nvec) {
			dev_warn(dev, "channel %u: MSI vector %u is not available\n",
				 ch, vec);
			continue;
		}

		ret = devm_request_irq(dev, pci_irq_vector(pdev, vec - 1),
				       pcie_ep_irq_test_isr, 0, DRV_NAME, c);
		if (ret) {
			dev_err(dev, "channel %u: cannot request the interrupt: %d\n",
				ch, ret);
			return ret;
		}
	}

	return 0;
}

static const struct pci_device_id pcie_ep_irq_test_ids[] = {
	{ PCI_DEVICE(PCI_VENDOR_ID_FREESCALE, PCIE_EP_DEVICE_ID) },
	{ }
};
MODULE_DEVICE_TABLE(pci, pcie_ep_irq_test_ids);

static struct pci_driver pcie_ep_irq_test_driver = {
	.name		= DRV_NAME,
	.id_table	= pcie_ep_irq_test_ids,
	.probe		= pcie_ep_irq_test_probe,
	.driver.dev_groups = pcie_ep_irq_test_groups,
};
module_pci_driver(pcie_ep_irq_test_driver);

MODULE_DESCRIPTION("Host side test of the interrupts of pci-epf-pcie-device");
MODULE_LICENSE("GPL");
