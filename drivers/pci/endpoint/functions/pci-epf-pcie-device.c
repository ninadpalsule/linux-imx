// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PCI Endpoint Function driver for ccDMC PCIe BAR0 Shared Memory
 *
 * Copyright 2026 IBM Corp.
 * Author: Arya K Padman <arya.padman@ibm.com>
 */

#include <linux/module.h>
#include <linux/slab.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/pci-epc.h>
#include <linux/pci-epf.h>
#include <linux/pci_regs.h>
#include <linux/sizes.h>

/* Fallback BAR0 size if not present in DTS (1 MiB) */
#define PCIE_DEVICE_DEFAULT_BAR0_SIZE	SZ_1M

struct pci_epf_pcie_dev {
	struct pci_epf			*epf;
	void				*bar0_virt;
	dma_addr_t			bar0_phys;
	size_t				bar0_size;
	const struct pci_epc_features	*epc_features;
	bool				pool_attached;
};

static struct pci_epf_header default_header = {
	.vendorid	= 0x1957, /* Freescale/NXP */
	.deviceid	= 0x0808, /* PCI_DEVICE_ID_IMX8 */
	.revid		= 0x01,
	.progif_code	= 0x00,
	.subclass_code	= 0x00,
	.baseclass_code	= PCI_CLASS_OTHERS,
	.subsys_vendor_id = 0x1014,
	.subsys_id	= 0x0001,
	.interrupt_pin	= PCI_INTERRUPT_INTA,
};

static int pci_epf_pcie_device_get_dts_memory(struct pci_epf *epf,
					      phys_addr_t *phys_addr,
					      size_t *size)
{
	struct device_node *np = NULL;
	struct resource res;
	struct pci_epc *epc = epf->epc;
	int ret;

	*phys_addr = 0;
	*size = 0;

	/* Look up memory-region phandle from parent PCIe EP controller node */
	if (epc && epc->dev.parent && epc->dev.parent->of_node)
		np = of_parse_phandle(epc->dev.parent->of_node, "memory-region", 0);

	if (!np)
		np = of_find_node_by_name(NULL, "pcie_ep_memory");

	if (!np) {
		dev_warn(&epf->dev, "No DTS reserved-memory found; using default 1 MiB\n");
		*size = PCIE_DEVICE_DEFAULT_BAR0_SIZE;
		return 0;
	}

	/* 1. Try parsing static 'reg' address and size */
	ret = of_address_to_resource(np, 0, &res);
	if (ret == 0) {
		*phys_addr = res.start;
		*size = resource_size(&res);
		dev_info(&epf->dev, "DTS reserved-memory: phys=0x%pa, size=0x%zx\n",
			 phys_addr, *size);
		of_node_put(np);
		return 0;
	}

	/* 2. Try parsing dynamic 'size' property */
	if (of_property_read_u64(np, "size", (u64 *)size) == 0 && *size > 0) {
		dev_info(&epf->dev, "DTS dynamic reserved-memory size: 0x%zx\n", *size);
		of_node_put(np);
		return 0;
	}

	of_node_put(np);
	*size = PCIE_DEVICE_DEFAULT_BAR0_SIZE;
	return 0;
}

static int pci_epf_pcie_device_epc_init(struct pci_epf *epf)
{
	struct pci_epf_pcie_dev *priv = epf_get_drvdata(epf);
	struct pci_epc *epc = epf->epc;
	struct device *dev = &epf->dev;
	int ret;

	ret = pci_epc_write_header(epc, epf->func_no, epf->vfunc_no, epf->header);
	if (ret) {
		dev_err(dev, "Failed to write PCIe configuration header: %d\n", ret);
		return ret;
	}

	ret = pci_epc_set_bar(epc, epf->func_no, epf->vfunc_no, &epf->bar[BAR_0]);
	if (ret) {
		dev_err(dev, "Failed to set BAR0 configuration: %d\n", ret);
		return ret;
	}

	dev_info(dev, "PCIe BAR0 successfully mapped to phys 0x%pad (size 0x%zx)\n",
		 &priv->bar0_phys, priv->bar0_size);
	return 0;
}

static void pci_epf_pcie_device_epc_deinit(struct pci_epf *epf)
{
	struct pci_epc *epc = epf->epc;

	pci_epc_clear_bar(epc, epf->func_no, epf->vfunc_no, &epf->bar[BAR_0]);
	dev_info(&epf->dev, "PCIe BAR0 mapping cleared\n");
}

static const struct pci_epc_event_ops pci_epf_pcie_device_event_ops = {
	.epc_init	= pci_epf_pcie_device_epc_init,
	.epc_deinit	= pci_epf_pcie_device_epc_deinit,
};

static int pci_epf_pcie_device_bind(struct pci_epf *epf)
{
	struct pci_epf_pcie_dev *priv = epf_get_drvdata(epf);
	const struct pci_epc_features *epc_features;
	struct pci_epc *epc = epf->epc;
	struct device *dev = &epf->dev;
	phys_addr_t dts_phys = 0;
	size_t bar_size = 0;
	void *base;
	int ret;

	if (WARN_ON_ONCE(!epc))
		return -EINVAL;

	epc_features = pci_epc_get_features(epc, epf->func_no, epf->vfunc_no);
	if (!epc_features) {
		dev_err(dev, "EPC features not implemented\n");
		return -EOPNOTSUPP;
	}
	priv->epc_features = epc_features;

	/* Query memory size & address from ccDMC Device Tree */
	ret = pci_epf_pcie_device_get_dts_memory(epf, &dts_phys, &bar_size);
	if (ret || bar_size == 0)
		bar_size = PCIE_DEVICE_DEFAULT_BAR0_SIZE;

	/*
	 * pci_epf_alloc_space() uses dma_alloc_coherent() on the EPC parent
	 * device. Attach the pcie_ep_memory pool (memory-region of the EP
	 * controller node) to it so BAR0 is backed by the reserved region.
	 */
	ret = of_reserved_mem_device_init_by_idx(epc->dev.parent,
						 epc->dev.parent->of_node, 0);
	if (ret) {
		dev_err(dev, "Failed to attach pcie_ep_memory pool: %d\n", ret);
		return ret;
	}
	priv->pool_attached = true;

	/* Allocate BAR0 space (backed by pcie_ep_memory pool) */
	base = pci_epf_alloc_space(epf, bar_size, BAR_0,
				   epc_features, PRIMARY_INTERFACE);
	if (!base) {
		dev_err(dev, "Failed to allocate 0x%zx bytes for BAR0\n", bar_size);
		of_reserved_mem_device_release(epc->dev.parent);
		priv->pool_attached = false;
		return -ENOMEM;
	}

	priv->bar0_virt = base;
	priv->bar0_phys = epf->bar[BAR_0].phys_addr;
	priv->bar0_size = epf->bar[BAR_0].size;

	dev_info(dev, "BAR0 bound: phys=0x%pad, virt=%p, size=0x%zx\n",
		 &priv->bar0_phys, priv->bar0_virt, priv->bar0_size);

	return 0;
}

static void pci_epf_pcie_device_unbind(struct pci_epf *epf)
{
	struct pci_epf_pcie_dev *priv = epf_get_drvdata(epf);
	struct pci_epc *epc = epf->epc;

	if (epc && epc->init_complete)
		pci_epc_clear_bar(epc, epf->func_no, epf->vfunc_no, &epf->bar[BAR_0]);

	if (priv->bar0_virt) {
		pci_epf_free_space(epf, priv->bar0_virt, BAR_0, PRIMARY_INTERFACE);
		priv->bar0_virt = NULL;
		priv->bar0_phys = 0;
		priv->bar0_size = 0;
	}

	/* Release the pool only after pci_epf_free_space() has returned BAR0 */
	if (epc && priv->pool_attached) {
		of_reserved_mem_device_release(epc->dev.parent);
		priv->pool_attached = false;
	}
}

static const struct pci_epf_device_id pci_epf_pcie_device_ids[] = {
	{ .name = "pci_epf_pcie_device" },
	{ .name = "pcie_device" },
	{},
};

static int pci_epf_pcie_device_probe(struct pci_epf *epf,
				     const struct pci_epf_device_id *id)
{
	struct pci_epf_pcie_dev *priv;
	struct device *dev = &epf->dev;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->epf = epf;
	epf->header = &default_header;
	epf->event_ops = &pci_epf_pcie_device_event_ops;
	epf_set_drvdata(epf, priv);

	dev_info(dev, "pci_epf_pcie_device driver probed\n");
	return 0;
}

static struct pci_epf_ops pci_epf_pcie_device_ops = {
	.bind	= pci_epf_pcie_device_bind,
	.unbind	= pci_epf_pcie_device_unbind,
};

static struct pci_epf_driver pci_epf_pcie_device_driver = {
	.driver.name	= "pci_epf_pcie_device",
	.probe		= pci_epf_pcie_device_probe,
	.id_table	= pci_epf_pcie_device_ids,
	.ops		= &pci_epf_pcie_device_ops,
	.owner		= THIS_MODULE,
};

static int __init pci_epf_pcie_device_init(void)
{
	return pci_epf_register_driver(&pci_epf_pcie_device_driver);
}
module_init(pci_epf_pcie_device_init);

static void __exit pci_epf_pcie_device_exit(void)
{
	pci_epf_unregister_driver(&pci_epf_pcie_device_driver);
}
module_exit(pci_epf_pcie_device_exit);

MODULE_DESCRIPTION("PCI Endpoint Function driver for ccDMC");
MODULE_AUTHOR("Arya K Padman <arya.padman@ibm.com>");
MODULE_LICENSE("GPL");
