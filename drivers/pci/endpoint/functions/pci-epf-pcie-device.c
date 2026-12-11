// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PCI Endpoint Function driver for ccDMC PCIe BAR0 Shared Memory
 *
 * Copyright 2026 IBM Corp.
 * Author: Arya K Padman <arya.padman@ibm.com>
 */

#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/pci-epc.h>
#include <linux/pci-epf.h>
#include <linux/pci-ep-msi.h>
#include <linux/pci-epf-pcie-device.h>
#include <linux/pci_regs.h>
#include <linux/sizes.h>

/* Fallback BAR0 size if not present in DTS (1 MiB) */
#define PCIE_DEVICE_DEFAULT_BAR0_SIZE	SZ_1M

struct pci_epf_pcie_dev {
	struct pci_epf			*epf;
	void				*bar0_virt;
	dma_addr_t			bar0_phys;
	size_t				bar0_size;
	struct pcie_ep_table		*table;
	const struct pci_epc_features	*epc_features;
	bool				pool_attached;
	struct pci_epf_bar		db_bar;
	enum pci_barno			db_bar_no;
	size_t				db_offset;
	u32				db_data;
	int				db_virq;
	bool				db_enabled;
};

struct pcie_ep_client {
	const struct pcie_ep_client_ops	*ops;
	void				*ctx;
	u32				last_host_kick;	/* last host_kick reported */
};

/*
 * Hooks for client drivers; see include/linux/pci-epf-pcie-device.h. A client
 * can register before the function is created, so the clients are not part of
 * struct pci_epf_pcie_dev.
 */
static DEFINE_MUTEX(pcie_ep_lock);	/* protects the two below */
static struct pci_epf_pcie_dev *pcie_ep_active;	/* set while the endpoint is up */
static struct pcie_ep_client pcie_ep_clients[PCIE_EP_MAX_CHAN];

/* The host_kick counters in BAR0 are polled; there is no interrupt for them */
static unsigned int host_poll_ms = 5;
module_param(host_poll_ms, uint, 0644);
MODULE_PARM_DESC(host_poll_ms, "Period in ms to poll the host_kick counters (default 5)");

static bool force_poll;

static void pcie_ep_poll_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(pcie_ep_poll_work, pcie_ep_poll_fn);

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

/* Call a client's up() with the shared memory, which follows the table */
static void pcie_ep_call_up(struct pci_epf_pcie_dev *priv,
			    struct pcie_ep_client *c)
{
	dev_dbg(&priv->epf->dev, "calling up() of the client, shared memory phys %pad size 0x%zx\n",
		&priv->bar0_phys, priv->bar0_size - PCIE_EP_TABLE_SIZE);
	c->ops->up(c->ctx, priv->bar0_virt + PCIE_EP_TABLE_SIZE,
		   priv->bar0_phys + PCIE_EP_TABLE_SIZE,
		   priv->bar0_size - PCIE_EP_TABLE_SIZE);
}

static void pcie_ep_table_set_enabled(struct pcie_ep_table *t, unsigned int ch,
				      bool enabled)
{
	t->chan[ch].flags = cpu_to_le32(enabled ? PCIE_EP_CHAN_F_ENABLED : 0);
}

/* Fill in the table. The magic is written last: it marks the table as valid. */
static void pcie_ep_table_init(struct pci_epf_pcie_dev *priv)
{
	struct pcie_ep_table *t = priv->table;
	unsigned int ch;

	memset(t, 0, PCIE_EP_TABLE_SIZE);
	t->version = cpu_to_le16(PCIE_EP_TABLE_VERSION);
	t->nchan = cpu_to_le16(PCIE_EP_MAX_CHAN);
	t->entry_size = cpu_to_le32(sizeof(t->chan[0]));
	t->data_off = cpu_to_le32(PCIE_EP_TABLE_SIZE);

	if (priv->db_enabled) {
		t->db_bar = cpu_to_le32(priv->db_bar_no);
		t->db_offset = cpu_to_le32(priv->db_offset);
		t->db_data = cpu_to_le32(priv->db_data);
	} else {
		t->db_bar = cpu_to_le32(PCIE_EP_NO_BAR);
		t->db_offset = 0;
		t->db_data = 0;
	}

	for (ch = 0; ch < PCIE_EP_MAX_CHAN; ch++) {
		t->chan[ch].msi_vector = cpu_to_le32(ch + 1);
		pcie_ep_table_set_enabled(t, ch, !!pcie_ep_clients[ch].ops);
	}

	/* Everything above must be visible before the host can see the magic */
	wmb();
	t->magic = cpu_to_le32(PCIE_EP_TABLE_MAGIC);
	dev_dbg(&priv->epf->dev, "channel table written at BAR0 offset 0 (magic 0x%08x, %u channels)\n",
		PCIE_EP_TABLE_MAGIC, PCIE_EP_MAX_CHAN);
}

/* Does a client want to know about kicks of the host? Lock held. */
static bool pcie_ep_want_poll(void)
{
	unsigned int ch;

	if (pcie_ep_active && pcie_ep_active->db_enabled && !force_poll)
		return false;

	for (ch = 0; ch < PCIE_EP_MAX_CHAN; ch++) {
		const struct pcie_ep_client_ops *ops = pcie_ep_clients[ch].ops;

		if (ops && ops->host_kick)
			return true;
	}

	return false;
}

/* Poll while the endpoint is up and a client wants it. Lock held. */
static void pcie_ep_poll_arm(void)
{
	if (pcie_ep_active && pcie_ep_want_poll())
		schedule_delayed_work(&pcie_ep_poll_work,
				      msecs_to_jiffies(max(host_poll_ms, 1U)));
}

static int force_poll_set(const char *val, const struct kernel_param *kp)
{
	int ret;

	ret = param_set_bool(val, kp);
	if (ret)
		return ret;

	mutex_lock(&pcie_ep_lock);
	pcie_ep_poll_arm();
	mutex_unlock(&pcie_ep_lock);

	return 0;
}

static const struct kernel_param_ops force_poll_ops = {
	.set = force_poll_set,
	.get = param_get_bool,
};

module_param_cb(force_poll, &force_poll_ops, &force_poll, 0644);
MODULE_PARM_DESC(force_poll, "Force polling the host_kick counters even if doorbell is enabled");

/* Report the channels whose host_kick counter has changed. Lock held. */
static void pcie_ep_check_host_kicks(struct pci_epf_pcie_dev *priv)
{
	unsigned int ch;

	for (ch = 0; ch < PCIE_EP_MAX_CHAN; ch++) {
		struct pcie_ep_client *c = &pcie_ep_clients[ch];
		u32 kick;

		if (!c->ops || !c->ops->host_kick)
			continue;

		kick = le32_to_cpu(READ_ONCE(priv->table->chan[ch].host_kick));
		if (kick == c->last_host_kick)
			continue;

		/* The host wrote its data before the counter: read in that order */
		rmb();
		c->last_host_kick = kick;
		pr_debug("pcie-ep: channel %u host_kick changed to %u\n",
			 ch, kick);
		c->ops->host_kick(c->ctx, kick);
	}
}

/* Report the channels whose host_kick counter has changed */
static void pcie_ep_poll_fn(struct work_struct *work)
{
	mutex_lock(&pcie_ep_lock);
	if (pcie_ep_active) {
		pcie_ep_check_host_kicks(pcie_ep_active);
		pcie_ep_poll_arm();
	}
	mutex_unlock(&pcie_ep_lock);
}

static irqreturn_t pcie_ep_doorbell_handler(int irq, void *data)
{
	struct pci_epf_pcie_dev *priv = data;

	dev_dbg(&priv->epf->dev, "MSI doorbell interrupt (virq %d)\n",
		irq);
	mutex_lock(&pcie_ep_lock);
	if (pcie_ep_active == priv)
		pcie_ep_check_host_kicks(priv);
	mutex_unlock(&pcie_ep_lock);

	return IRQ_HANDLED;
}

static void pcie_ep_doorbell_cleanup(struct pci_epf_pcie_dev *priv)
{
	struct pci_epf *epf = priv->epf;
	struct pci_epc *epc = epf->epc;

	if (!priv->db_enabled)
		return;

	dev_dbg(&epf->dev, "MSI doorbell disabled\n");
	free_irq(priv->db_virq, priv);
	pci_epc_clear_bar(epc, epf->func_no, epf->vfunc_no, &priv->db_bar);
	pci_epf_free_doorbell(epf);
	priv->db_enabled = false;
	priv->db_bar_no = NO_BAR;
}

static int pcie_ep_doorbell_init(struct pci_epf_pcie_dev *priv)
{
	struct pci_epf *epf = priv->epf;
	struct pci_epc *epc = epf->epc;
	struct msi_msg *msg;
	enum pci_barno bar;
	size_t offset, size;
	int flags = 0;
	u64 addr;
	int ret;

	priv->db_enabled = false;
	priv->db_bar_no = NO_BAR;

	ret = pci_epf_alloc_doorbell(epf, 1);
	if (ret)
		return ret;

	bar = pci_epc_get_next_free_bar(priv->epc_features, BAR_1);
	if (bar < BAR_0) {
		pci_epf_free_doorbell(epf);
		return -ENOSPC;
	}

	if (priv->epc_features->bar[bar].type == BAR_FIXED &&
	    priv->epc_features->bar[bar].fixed_size)
		size = priv->epc_features->bar[bar].fixed_size;
	else
		size = SZ_64K;

	if (priv->epc_features->bar[bar].only_64bit)
		flags |= PCI_BASE_ADDRESS_MEM_TYPE_64;
	else
		flags |= PCI_BASE_ADDRESS_MEM_TYPE_32;

	epf->bar[bar].barno = bar;
	epf->bar[bar].size = size;
	epf->bar[bar].flags = flags;

	ret = request_threaded_irq(epf->db_msg[0].virq, NULL,
				   pcie_ep_doorbell_handler, IRQF_ONESHOT,
				   "pci-ep-doorbell", priv);
	if (ret) {
		pci_epf_free_doorbell(epf);
		return ret;
	}

	msg = &epf->db_msg[0].msg;
	addr = ((u64)msg->address_hi << 32) | msg->address_lo;

	ret = pci_epf_align_inbound_addr(epf, bar, addr,
					 &priv->db_bar.phys_addr, &offset);
	if (ret) {
		free_irq(epf->db_msg[0].virq, priv);
		pci_epf_free_doorbell(epf);
		return ret;
	}

	priv->db_bar.barno = bar;
	priv->db_bar.size = size;
	priv->db_bar.flags = flags;

	ret = pci_epc_set_bar(epc, epf->func_no, epf->vfunc_no, &priv->db_bar);
	if (ret) {
		free_irq(epf->db_msg[0].virq, priv);
		pci_epf_free_doorbell(epf);
		return ret;
	}

	dev_info(&epf->dev, "PCIe BAR%u successfully mapped to phys 0x%pad (size 0x%zx)\n",
		 bar, &priv->db_bar.phys_addr, priv->db_bar.size);

	priv->db_bar_no = bar;
	priv->db_offset = offset;
	priv->db_data = msg->data;
	priv->db_virq = epf->db_msg[0].virq;
	priv->db_enabled = true;
	dev_dbg(&epf->dev, "MSI doorbell enabled on BAR%u at offset 0x%zx (data 0x%08x, virq %d)\n",
		bar, offset, msg->data, epf->db_msg[0].virq);

	return 0;
}

static void pcie_ep_client_up(struct pci_epf_pcie_dev *priv)
{
	unsigned int ch;

	dev_dbg(&priv->epf->dev, "endpoint is up\n");
	if (priv->bar0_size <= PCIE_EP_TABLE_SIZE) {
		dev_warn(&priv->epf->dev,
			 "BAR0 (0x%zx) too small for the channel table\n",
			 priv->bar0_size);
		return;
	}

	mutex_lock(&pcie_ep_lock);
	priv->table = priv->bar0_virt;
	pcie_ep_table_init(priv);
	pcie_ep_active = priv;
	for (ch = 0; ch < PCIE_EP_MAX_CHAN; ch++) {
		struct pcie_ep_client *c = &pcie_ep_clients[ch];

		/* The table was just cleared, so the host has not kicked yet */
		c->last_host_kick = 0;
		if (c->ops)
			pcie_ep_call_up(priv, c);
	}
	pr_debug("pcie-ep: host_kick polling %s (every %u ms)\n",
		 pcie_ep_want_poll() ? "armed" : "not needed",
		 max(host_poll_ms, 1U));
	pcie_ep_poll_arm();
	mutex_unlock(&pcie_ep_lock);
}

/* Safe to call more than once, and without a prior pcie_ep_client_up(). */
static void pcie_ep_client_down(struct pci_epf_pcie_dev *priv)
{
	unsigned int ch;

	mutex_lock(&pcie_ep_lock);
	if (pcie_ep_active == priv) {
		dev_dbg(&priv->epf->dev, "endpoint is going down, clearing the channel table magic\n");
		/* The host must stop trusting the table before the clients go */
		priv->table->magic = 0;
		/* Clear the magic before the clients stop using the channels */
		wmb();
		priv->table = NULL;
		for (ch = 0; ch < PCIE_EP_MAX_CHAN; ch++) {
			struct pcie_ep_client *c = &pcie_ep_clients[ch];

			if (c->ops)
				c->ops->down(c->ctx);
		}
		pcie_ep_active = NULL;
	}
	mutex_unlock(&pcie_ep_lock);
}

int pcie_ep_register_client(unsigned int ch,
			    const struct pcie_ep_client_ops *ops, void *ctx)
{
	struct pcie_ep_client *c;
	int ret = 0;

	if (ch >= PCIE_EP_MAX_CHAN || !ops || !ops->up || !ops->down)
		return -EINVAL;

	c = &pcie_ep_clients[ch];

	mutex_lock(&pcie_ep_lock);
	pr_debug("pcie-ep: register client on channel %u (endpoint %s)\n",
		 ch, pcie_ep_active ? "up" : "not up yet");
	if (c->ops) {
		ret = -EBUSY;
	} else {
		c->ops = ops;
		c->ctx = ctx;
		if (pcie_ep_active) {
			pcie_ep_table_set_enabled(pcie_ep_active->table, ch, true);
			pcie_ep_call_up(pcie_ep_active, c);
			pr_debug("pcie-ep: host_kick polling %s\n",
				 pcie_ep_want_poll() ? "armed" : "not needed");
			pcie_ep_poll_arm();
		}
	}
	mutex_unlock(&pcie_ep_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(pcie_ep_register_client);

void pcie_ep_unregister_client(unsigned int ch)
{
	struct pcie_ep_client *c;

	if (ch >= PCIE_EP_MAX_CHAN)
		return;

	c = &pcie_ep_clients[ch];

	mutex_lock(&pcie_ep_lock);
	pr_debug("pcie-ep: unregister client on channel %u\n", ch);
	if (c->ops && pcie_ep_active) {
		c->ops->down(c->ctx);
		pcie_ep_table_set_enabled(pcie_ep_active->table, ch, false);
	}
	c->ops = NULL;
	c->ctx = NULL;
	c->last_host_kick = 0;
	mutex_unlock(&pcie_ep_lock);
}
EXPORT_SYMBOL_GPL(pcie_ep_unregister_client);

int pcie_ep_raise(unsigned int ch)
{
	struct pci_epf *epf;
	int ret = -ENOTCONN;

	if (ch >= PCIE_EP_MAX_CHAN)
		return -EINVAL;

	mutex_lock(&pcie_ep_lock);
	if (!pcie_ep_active)
		pr_debug("pcie-ep: raise channel %u failed, endpoint is down\n",
			 ch);
	if (pcie_ep_active) {
		struct pcie_ep_table_chan *tc = &pcie_ep_active->table->chan[ch];

		epf = pcie_ep_active->epf;
		/* Count the kick first: a host that polls sees it without MSI */
		tc->bmc_kick = cpu_to_le32(le32_to_cpu(tc->bmc_kick) + 1);
		/* The counter must be visible before the host gets the interrupt */
		wmb();
		/* Channel ch uses MSI vector ch + 1 */
		if (pci_epc_get_msi(epf->epc, epf->func_no, epf->vfunc_no) > ch)
			ret = pci_epc_raise_irq(epf->epc, epf->func_no,
						epf->vfunc_no, PCI_IRQ_MSI,
						ch + 1);
		dev_dbg(&epf->dev, "raise channel %u: bmc_kick=%u, host MSI vectors enabled=%d, MSI vector %u -> %d\n",
			ch, le32_to_cpu(tc->bmc_kick),
			pci_epc_get_msi(epf->epc, epf->func_no, epf->vfunc_no),
			ch + 1, ret);
	}
	mutex_unlock(&pcie_ep_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(pcie_ep_raise);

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

	/* The host sees an MSI capability only if the vector count is set */
	if (priv->epc_features->msi_capable && epf->msi_interrupts) {
		ret = pci_epc_set_msi(epc, epf->func_no, epf->vfunc_no,
				      epf->msi_interrupts);
		if (ret)
			dev_warn(dev, "Failed to set MSI vectors: %d\n", ret);
		else
			dev_dbg(dev, "MSI vectors set to %u\n",
				epf->msi_interrupts);
	} else {
		dev_dbg(dev, "MSI vectors not set (msi_capable=%d, msi_interrupts=%u)\n",
			priv->epc_features->msi_capable, epf->msi_interrupts);
	}

	/* MSI doorbell for host->BMC kicks; falls back to polling if not available */
	ret = pcie_ep_doorbell_init(priv);
	if (ret)
		dev_dbg(dev, "MSI doorbell not available (%d), using polling\n",
			ret);

	dev_info(dev, "PCIe BAR0 successfully mapped to phys 0x%pad (size 0x%zx)\n",
		 &priv->bar0_phys, priv->bar0_size);

	pcie_ep_client_up(priv);
	return 0;
}

static void pci_epf_pcie_device_epc_deinit(struct pci_epf *epf)
{
	struct pci_epf_pcie_dev *priv = epf_get_drvdata(epf);
	struct pci_epc *epc = epf->epc;

	dev_dbg(&epf->dev, "epc_deinit\n");
	pcie_ep_client_down(priv);
	pcie_ep_doorbell_cleanup(priv);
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

	dev_dbg(&epf->dev, "unbind\n");
	/* The client must stop using BAR0 before it is freed below */
	pcie_ep_client_down(priv);
	pcie_ep_doorbell_cleanup(priv);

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
	cancel_delayed_work_sync(&pcie_ep_poll_work);
}
module_exit(pci_epf_pcie_device_exit);

MODULE_DESCRIPTION("PCI Endpoint Function driver for ccDMC");
MODULE_AUTHOR("Arya K Padman <arya.padman@ibm.com>");
MODULE_LICENSE("GPL");
