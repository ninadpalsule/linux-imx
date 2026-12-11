// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * KUnit test of the channels, the channel table and the MSI handling of
 * pci-epf-pcie-device. The driver is included so that the test can call its
 * static functions; the controller is a fake that records what is asked of it.
 */

#include <kunit/test.h>

/* The driver is not built, so tell its header that it is there */
#define CONFIG_PCI_EPF_PCIE_DEVICE_MODULE 1

#include "pci-epf-pcie-device.c"

#define TEST_BAR0_SIZE	SZ_1M
#define TEST_BAR0_PHYS	0x90000000UL

/* What the fake controller was asked to do, and what it answers */
static struct {
	int	host_msi;	/* vectors the host has enabled, get_msi() */
	int	set_msi_nr;	/* last set_msi() argument, 0 if never called */
	int	raised;		/* number of raise_irq() calls */
	int	raised_type;
	int	raised_num;
} fake;

static int fake_write_header(struct pci_epc *epc, u8 f, u8 v,
			     struct pci_epf_header *hdr)
{
	return 0;
}

static int fake_set_bar(struct pci_epc *epc, u8 f, u8 v, struct pci_epf_bar *b)
{
	return 0;
}

static void fake_clear_bar(struct pci_epc *epc, u8 f, u8 v,
			   struct pci_epf_bar *b)
{
}

static int fake_set_msi(struct pci_epc *epc, u8 f, u8 v, u8 nr)
{
	fake.set_msi_nr = nr;
	return 0;
}

static int fake_get_msi(struct pci_epc *epc, u8 f, u8 v)
{
	return fake.host_msi ? fake.host_msi : -EINVAL;
}

static int fake_raise_irq(struct pci_epc *epc, u8 f, u8 v, unsigned int type,
			  u16 num)
{
	fake.raised++;
	fake.raised_type = type;
	fake.raised_num = num;
	return 0;
}

static const struct pci_epc_features fake_features = {
	.msi_capable = 1,
};

static const struct pci_epc_features *fake_get_features(struct pci_epc *epc,
							u8 f, u8 v)
{
	return &fake_features;
}

static const struct pci_epc_ops fake_ops = {
	.write_header	= fake_write_header,
	.set_bar	= fake_set_bar,
	.clear_bar	= fake_clear_bar,
	.set_msi	= fake_set_msi,
	.get_msi	= fake_get_msi,
	.raise_irq	= fake_raise_irq,
	.get_features	= fake_get_features,
};

/* A client that counts and remembers what it was given */
struct test_client {
	int	up;
	int	down;
	void	*virt;
	dma_addr_t phys;
	size_t	size;
	int	kicks;		/* host_kick() calls */
	u32	last_count;	/* count of the last host_kick() */
};

static void test_client_up(void *ctx, void *virt, dma_addr_t phys, size_t size)
{
	struct test_client *c = ctx;

	c->up++;
	c->virt = virt;
	c->phys = phys;
	c->size = size;
}

static void test_client_down(void *ctx)
{
	struct test_client *c = ctx;

	c->down++;
}

static void test_client_host_kick(void *ctx, u32 count)
{
	struct test_client *c = ctx;

	c->kicks++;
	c->last_count = count;
}

static const struct pcie_ep_client_ops test_kick_ops = {
	.up		= test_client_up,
	.down		= test_client_down,
	.host_kick	= test_client_host_kick,
};

static const struct pcie_ep_client_ops test_ops = {
	.up	= test_client_up,
	.down	= test_client_down,
};

struct test_ctx {
	struct pci_epf *epf;
	struct pci_epf_pcie_dev *priv;
};

static int test_init(struct kunit *test)
{
	struct test_ctx *t;
	struct pci_epc *epc;

	memset(&fake, 0, sizeof(fake));
	fake.host_msi = 16;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	epc = kunit_kzalloc(test, sizeof(*epc), GFP_KERNEL);
	if (!t || !epc)
		return -ENOMEM;
	t->epf = kunit_kzalloc(test, sizeof(*t->epf), GFP_KERNEL);
	t->priv = kunit_kzalloc(test, sizeof(*t->priv), GFP_KERNEL);
	if (!t->epf || !t->priv)
		return -ENOMEM;

	mutex_init(&epc->lock);
	epc->ops = &fake_ops;
	epc->max_functions = 1;

	t->epf->epc = epc;
	t->epf->header = &default_header;
	t->epf->msi_interrupts = 16;
	t->epf->bar[BAR_0].barno = BAR_0;
	t->epf->bar[BAR_0].size = TEST_BAR0_SIZE;
	epf_set_drvdata(t->epf, t->priv);

	t->priv->epf = t->epf;
	t->priv->epc_features = &fake_features;
	t->priv->bar0_virt = kunit_kzalloc(test, TEST_BAR0_SIZE, GFP_KERNEL);
	if (!t->priv->bar0_virt)
		return -ENOMEM;
	t->priv->bar0_phys = TEST_BAR0_PHYS;
	t->priv->bar0_size = TEST_BAR0_SIZE;

	test->priv = t;
	return 0;
}

static void test_exit(struct kunit *test)
{
	struct test_ctx *t = test->priv;
	unsigned int ch;

	/* Leave the global state as it was found, even after a failed test */
	pcie_ep_client_down(t->priv);
	pcie_ep_doorbell_cleanup(t->priv);
	cancel_delayed_work_sync(&pcie_ep_poll_work);
	for (ch = 0; ch < PCIE_EP_MAX_CHAN; ch++)
		pcie_ep_unregister_client(ch);
}

static struct pcie_ep_table *table_of(struct kunit *test)
{
	struct test_ctx *t = test->priv;

	return t->priv->bar0_virt;
}

static void ep_up(struct kunit *test)
{
	struct test_ctx *t = test->priv;

	KUNIT_ASSERT_EQ(test, 0, pci_epf_pcie_device_epc_init(t->epf));
}

/* The table layout is what the uapi header promises */
static void test_table_layout(struct kunit *test)
{
	struct pcie_ep_table *tb = table_of(test);
	unsigned int ch;

	KUNIT_EXPECT_EQ(test, 32, (int)offsetof(struct pcie_ep_table, chan));
	KUNIT_EXPECT_EQ(test, 16, (int)offsetof(struct pcie_ep_table, db_bar));
	KUNIT_EXPECT_EQ(test, 20, (int)offsetof(struct pcie_ep_table, db_offset));
	KUNIT_EXPECT_EQ(test, 24, (int)offsetof(struct pcie_ep_table, db_data));
	KUNIT_EXPECT_EQ(test, 28, (int)offsetof(struct pcie_ep_table, reserved));
	KUNIT_EXPECT_EQ(test, 16, (int)sizeof(struct pcie_ep_table_chan));
	KUNIT_EXPECT_LE(test, sizeof(struct pcie_ep_table),
			(size_t)PCIE_EP_TABLE_SIZE);
	KUNIT_EXPECT_EQ(test, 8, (int)offsetof(struct pcie_ep_table_chan,
					       bmc_kick));

	ep_up(test);

	KUNIT_EXPECT_EQ(test, (u32)PCIE_EP_TABLE_MAGIC, le32_to_cpu(tb->magic));
	KUNIT_EXPECT_EQ(test, PCIE_EP_TABLE_VERSION, (int)le16_to_cpu(tb->version));
	KUNIT_EXPECT_EQ(test, PCIE_EP_MAX_CHAN, (int)le16_to_cpu(tb->nchan));
	KUNIT_EXPECT_EQ(test, 16, (int)le32_to_cpu(tb->entry_size));
	KUNIT_EXPECT_EQ(test, PCIE_EP_TABLE_SIZE, (int)le32_to_cpu(tb->data_off));
	KUNIT_EXPECT_EQ(test, (u32)PCIE_EP_NO_BAR, le32_to_cpu(tb->db_bar));
	KUNIT_EXPECT_EQ(test, 0, (int)le32_to_cpu(tb->db_offset));
	KUNIT_EXPECT_EQ(test, 0, (int)le32_to_cpu(tb->db_data));
	for (ch = 0; ch < PCIE_EP_MAX_CHAN; ch++) {
		KUNIT_EXPECT_EQ(test, ch + 1, le32_to_cpu(tb->chan[ch].msi_vector));
		KUNIT_EXPECT_EQ(test, 0, (int)le32_to_cpu(tb->chan[ch].flags));
		KUNIT_EXPECT_EQ(test, 0, (int)le32_to_cpu(tb->chan[ch].bmc_kick));
	}
}

/* The magic is the last thing written and is cleared when going down */
static void test_table_magic_lifecycle(struct kunit *test)
{
	struct test_ctx *t = test->priv;
	struct pcie_ep_table *tb = table_of(test);

	KUNIT_EXPECT_EQ(test, 0, (int)le32_to_cpu(tb->magic));
	ep_up(test);
	KUNIT_EXPECT_EQ(test, (u32)PCIE_EP_TABLE_MAGIC, le32_to_cpu(tb->magic));
	pci_epf_pcie_device_epc_deinit(t->epf);
	KUNIT_EXPECT_EQ(test, 0, (int)le32_to_cpu(tb->magic));
}

static void test_set_msi(struct kunit *test)
{
	ep_up(test);
	KUNIT_EXPECT_EQ(test, 16, fake.set_msi_nr);
}

static void test_set_msi_not_done_without_vectors(struct kunit *test)
{
	struct test_ctx *t = test->priv;

	t->epf->msi_interrupts = 0;
	ep_up(test);
	KUNIT_EXPECT_EQ(test, 0, fake.set_msi_nr);
}

static void test_register_before_up(struct kunit *test)
{
	struct test_ctx *t = test->priv;
	struct pcie_ep_table *tb = table_of(test);
	struct test_client c = {};

	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(2, &test_ops, &c));
	KUNIT_EXPECT_EQ(test, 0, c.up);

	ep_up(test);
	KUNIT_EXPECT_EQ(test, 1, c.up);
	/* The client gets the part of BAR0 after the table */
	KUNIT_EXPECT_PTR_EQ(test, t->priv->bar0_virt + PCIE_EP_TABLE_SIZE, c.virt);
	KUNIT_EXPECT_EQ(test, (dma_addr_t)(TEST_BAR0_PHYS + PCIE_EP_TABLE_SIZE),
			c.phys);
	KUNIT_EXPECT_EQ(test, (size_t)(TEST_BAR0_SIZE - PCIE_EP_TABLE_SIZE),
			c.size);
	KUNIT_EXPECT_EQ(test, PCIE_EP_CHAN_F_ENABLED,
			(int)le32_to_cpu(tb->chan[2].flags));
	KUNIT_EXPECT_EQ(test, 0, (int)le32_to_cpu(tb->chan[1].flags));

	pci_epf_pcie_device_epc_deinit(t->epf);
	KUNIT_EXPECT_EQ(test, 1, c.down);
}

static void test_register_after_up(struct kunit *test)
{
	struct pcie_ep_table *tb = table_of(test);
	struct test_client c = {};

	ep_up(test);
	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(0, &test_ops, &c));
	KUNIT_EXPECT_EQ(test, 1, c.up);
	KUNIT_EXPECT_EQ(test, PCIE_EP_CHAN_F_ENABLED,
			(int)le32_to_cpu(tb->chan[0].flags));

	pcie_ep_unregister_client(0);
	KUNIT_EXPECT_EQ(test, 1, c.down);
	KUNIT_EXPECT_EQ(test, 0, (int)le32_to_cpu(tb->chan[0].flags));
}

static void test_register_errors(struct kunit *test)
{
	struct test_client a = {}, b = {};
	struct pcie_ep_client_ops no_down = { .up = test_client_up };

	KUNIT_EXPECT_EQ(test, -EINVAL,
			pcie_ep_register_client(PCIE_EP_MAX_CHAN, &test_ops, &a));
	KUNIT_EXPECT_EQ(test, -EINVAL, pcie_ep_register_client(0, NULL, &a));
	KUNIT_EXPECT_EQ(test, -EINVAL, pcie_ep_register_client(0, &no_down, &a));

	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(3, &test_ops, &a));
	KUNIT_EXPECT_EQ(test, -EBUSY, pcie_ep_register_client(3, &test_ops, &b));
	/* Another channel is free */
	KUNIT_EXPECT_EQ(test, 0, pcie_ep_register_client(4, &test_ops, &b));
}

static void test_raise_counts_and_raises_msi(struct kunit *test)
{
	struct pcie_ep_table *tb = table_of(test);

	ep_up(test);
	KUNIT_EXPECT_EQ(test, 0, pcie_ep_raise(0));
	KUNIT_EXPECT_EQ(test, 1, fake.raised);
	KUNIT_EXPECT_EQ(test, (int)PCI_IRQ_MSI, fake.raised_type);
	KUNIT_EXPECT_EQ(test, 1, fake.raised_num);
	KUNIT_EXPECT_EQ(test, 1, (int)le32_to_cpu(tb->chan[0].bmc_kick));

	KUNIT_EXPECT_EQ(test, 0, pcie_ep_raise(5));
	KUNIT_EXPECT_EQ(test, 6, fake.raised_num);	/* channel n -> vector n + 1 */
	KUNIT_EXPECT_EQ(test, 1, (int)le32_to_cpu(tb->chan[5].bmc_kick));
	KUNIT_EXPECT_EQ(test, 1, (int)le32_to_cpu(tb->chan[0].bmc_kick));

	KUNIT_EXPECT_EQ(test, 0, pcie_ep_raise(0));
	KUNIT_EXPECT_EQ(test, 2, (int)le32_to_cpu(tb->chan[0].bmc_kick));
}

/* No MSI enabled by the host: not delivered, but the counter still counts */
static void test_raise_without_host_msi(struct kunit *test)
{
	struct pcie_ep_table *tb = table_of(test);

	ep_up(test);
	fake.host_msi = 0;
	KUNIT_EXPECT_EQ(test, -ENOTCONN, pcie_ep_raise(0));
	KUNIT_EXPECT_EQ(test, 0, fake.raised);
	KUNIT_EXPECT_EQ(test, 1, (int)le32_to_cpu(tb->chan[0].bmc_kick));
}

/* The host enabled fewer vectors than the channel needs */
static void test_raise_vector_not_enabled(struct kunit *test)
{
	ep_up(test);
	fake.host_msi = 2;			/* vectors 1 and 2 */
	KUNIT_EXPECT_EQ(test, 0, pcie_ep_raise(1));		/* vector 2 */
	KUNIT_EXPECT_EQ(test, -ENOTCONN, pcie_ep_raise(2));	/* vector 3 */
	KUNIT_EXPECT_EQ(test, 1, fake.raised);
}

static void test_raise_errors(struct kunit *test)
{
	struct test_ctx *t = test->priv;

	KUNIT_EXPECT_EQ(test, -ENOTCONN, pcie_ep_raise(0));	/* not up yet */
	ep_up(test);
	KUNIT_EXPECT_EQ(test, -EINVAL, pcie_ep_raise(PCIE_EP_MAX_CHAN));
	pci_epf_pcie_device_epc_deinit(t->epf);
	KUNIT_EXPECT_EQ(test, -ENOTCONN, pcie_ep_raise(0));	/* down again */
	KUNIT_EXPECT_EQ(test, 0, fake.raised);
}

/* Going up a second time starts from a fresh table */
static void test_up_twice_resets_table(struct kunit *test)
{
	struct test_ctx *t = test->priv;
	struct pcie_ep_table *tb = table_of(test);

	ep_up(test);
	KUNIT_EXPECT_EQ(test, 0, pcie_ep_raise(0));
	KUNIT_EXPECT_EQ(test, 1, (int)le32_to_cpu(tb->chan[0].bmc_kick));
	pci_epf_pcie_device_epc_deinit(t->epf);
	ep_up(test);
	KUNIT_EXPECT_EQ(test, 0, (int)le32_to_cpu(tb->chan[0].bmc_kick));
}

/* Unbind without a prior up must not touch the table */
static void test_down_without_up(struct kunit *test)
{
	struct test_ctx *t = test->priv;
	struct test_client c = {};

	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(0, &test_ops, &c));
	pcie_ep_client_down(t->priv);
	KUNIT_EXPECT_EQ(test, 0, c.down);
}

static void test_bar0_too_small(struct kunit *test)
{
	struct test_ctx *t = test->priv;
	struct test_client c = {};

	t->priv->bar0_size = PCIE_EP_TABLE_SIZE;
	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(0, &test_ops, &c));
	ep_up(test);
	KUNIT_EXPECT_EQ(test, 0, c.up);
	KUNIT_EXPECT_EQ(test, 0, (int)le32_to_cpu(table_of(test)->magic));
	KUNIT_EXPECT_EQ(test, -ENOTCONN, pcie_ep_raise(0));
}

/* The host increments a counter in BAR0, as the host would with a write */
static void host_kicks(struct kunit *test, unsigned int ch, u32 value)
{
	table_of(test)->chan[ch].host_kick = cpu_to_le32(value);
}

/* Run what the delayed work does, without waiting for the timer */
static void poll_once(void)
{
	pcie_ep_poll_fn(&pcie_ep_poll_work.work);
}

static void test_host_kick_reported_once_per_change(struct kunit *test)
{
	struct test_client c = {};

	ep_up(test);
	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(1, &test_kick_ops, &c));

	poll_once();
	KUNIT_EXPECT_EQ(test, 0, c.kicks);	/* nothing yet */

	host_kicks(test, 1, 1);
	poll_once();
	KUNIT_EXPECT_EQ(test, 1, c.kicks);
	KUNIT_EXPECT_EQ(test, 1, (int)c.last_count);

	poll_once();
	KUNIT_EXPECT_EQ(test, 1, c.kicks);	/* same value: not again */

	/* Several kicks between two polls are one report with the last count */
	host_kicks(test, 1, 4);
	poll_once();
	KUNIT_EXPECT_EQ(test, 2, c.kicks);
	KUNIT_EXPECT_EQ(test, 4, (int)c.last_count);
}

static void test_host_kick_only_for_the_channel(struct kunit *test)
{
	struct test_client a = {}, b = {};

	ep_up(test);
	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(0, &test_kick_ops, &a));
	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(2, &test_kick_ops, &b));

	host_kicks(test, 2, 7);
	poll_once();
	KUNIT_EXPECT_EQ(test, 0, a.kicks);
	KUNIT_EXPECT_EQ(test, 1, b.kicks);
	KUNIT_EXPECT_EQ(test, 7, (int)b.last_count);
}

/* A client without host_kick is fine and costs no polling */
static void test_host_kick_optional(struct kunit *test)
{
	struct test_client c = {};

	ep_up(test);
	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(0, &test_ops, &c));
	KUNIT_EXPECT_FALSE(test, pcie_ep_want_poll());
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&pcie_ep_poll_work));

	host_kicks(test, 0, 3);
	poll_once();
	KUNIT_EXPECT_EQ(test, 0, c.kicks);
}

static void test_host_kick_polling_runs_only_when_wanted(struct kunit *test)
{
	struct test_ctx *t = test->priv;
	struct test_client c = {};

	/* Down: never scheduled, even with a client that wants it */
	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(0, &test_kick_ops, &c));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&pcie_ep_poll_work));

	ep_up(test);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&pcie_ep_poll_work));

	pci_epf_pcie_device_epc_deinit(t->epf);
	cancel_delayed_work_sync(&pcie_ep_poll_work);
	/* A poll that was already running when the endpoint went down */
	poll_once();
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&pcie_ep_poll_work));
	KUNIT_EXPECT_EQ(test, 0, c.kicks);
}

/* The counter starts at zero again when the endpoint comes back */
static void test_host_kick_restart(struct kunit *test)
{
	struct test_ctx *t = test->priv;
	struct test_client c = {};

	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(0, &test_kick_ops, &c));
	ep_up(test);
	host_kicks(test, 0, 9);
	poll_once();
	KUNIT_EXPECT_EQ(test, 1, c.kicks);

	pci_epf_pcie_device_epc_deinit(t->epf);
	ep_up(test);
	KUNIT_EXPECT_EQ(test, 0, (int)le32_to_cpu(table_of(test)->chan[0].host_kick));
	poll_once();
	KUNIT_EXPECT_EQ(test, 1, c.kicks);	/* the old 9 is not reported */

	host_kicks(test, 0, 1);
	poll_once();
	KUNIT_EXPECT_EQ(test, 2, c.kicks);
	KUNIT_EXPECT_EQ(test, 1, (int)c.last_count);
}

static void test_host_kick_after_unregister(struct kunit *test)
{
	struct test_client c = {};

	ep_up(test);
	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(0, &test_kick_ops, &c));
	pcie_ep_unregister_client(0);
	host_kicks(test, 0, 5);
	poll_once();
	KUNIT_EXPECT_EQ(test, 0, c.kicks);
}

/* Registering when already up starts at the table's current value */
static void test_host_kick_register_after_up(struct kunit *test)
{
	struct test_client c = {};

	ep_up(test);
	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(0, &test_kick_ops, &c));
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&pcie_ep_poll_work));
	host_kicks(test, 0, 1);
	poll_once();
	KUNIT_EXPECT_EQ(test, 1, c.kicks);
}

static void test_table_host_kick_field(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, 12, (int)offsetof(struct pcie_ep_table_chan,
						host_kick));
	KUNIT_EXPECT_EQ(test, 16, (int)sizeof(struct pcie_ep_table_chan));
	ep_up(test);
	KUNIT_EXPECT_EQ(test, 0,
			(int)le32_to_cpu(table_of(test)->chan[0].host_kick));
}

static void test_doorbell_fallback_without_msi_domain(struct kunit *test)
{
	struct test_ctx *t = test->priv;
	struct pcie_ep_table *tb = table_of(test);

	/* Fake controller has no MSI domain; doorbell init fails gracefully */
	ep_up(test);
	KUNIT_EXPECT_EQ(test, (u32)PCIE_EP_NO_BAR, le32_to_cpu(tb->db_bar));
	KUNIT_EXPECT_EQ(test, 0, (int)le32_to_cpu(tb->db_offset));
	KUNIT_EXPECT_EQ(test, 0, (int)le32_to_cpu(tb->db_data));
	KUNIT_EXPECT_FALSE(test, t->priv->db_enabled);
	KUNIT_EXPECT_EQ(test, (int)NO_BAR, (int)t->priv->db_bar_no);
}

static void test_doorbell_handler_reports_kick(struct kunit *test)
{
	struct test_ctx *t = test->priv;
	struct test_client c = {};

	ep_up(test);
	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(1, &test_kick_ops, &c));

	host_kicks(test, 1, 5);
	pcie_ep_doorbell_handler(0, t->priv);
	KUNIT_EXPECT_EQ(test, 1, c.kicks);
	KUNIT_EXPECT_EQ(test, 5, (int)c.last_count);

	/* Calling doorbell handler again with no kick change does nothing */
	pcie_ep_doorbell_handler(0, t->priv);
	KUNIT_EXPECT_EQ(test, 1, c.kicks);
}

static void test_doorbell_handler_ignores_when_down(struct kunit *test)
{
	struct test_ctx *t = test->priv;
	struct test_client c = {};

	ep_up(test);
	KUNIT_ASSERT_EQ(test, 0, pcie_ep_register_client(0, &test_kick_ops, &c));
	pci_epf_pcie_device_epc_deinit(t->epf);

	host_kicks(test, 0, 3);
	pcie_ep_doorbell_handler(0, t->priv);
	KUNIT_EXPECT_EQ(test, 0, c.kicks);
}

static struct kunit_case pcie_device_test_cases[] = {
	KUNIT_CASE(test_table_layout),
	KUNIT_CASE(test_table_magic_lifecycle),
	KUNIT_CASE(test_set_msi),
	KUNIT_CASE(test_set_msi_not_done_without_vectors),
	KUNIT_CASE(test_register_before_up),
	KUNIT_CASE(test_register_after_up),
	KUNIT_CASE(test_register_errors),
	KUNIT_CASE(test_raise_counts_and_raises_msi),
	KUNIT_CASE(test_raise_without_host_msi),
	KUNIT_CASE(test_raise_vector_not_enabled),
	KUNIT_CASE(test_raise_errors),
	KUNIT_CASE(test_up_twice_resets_table),
	KUNIT_CASE(test_down_without_up),
	KUNIT_CASE(test_bar0_too_small),
	KUNIT_CASE(test_table_host_kick_field),
	KUNIT_CASE(test_host_kick_reported_once_per_change),
	KUNIT_CASE(test_host_kick_only_for_the_channel),
	KUNIT_CASE(test_host_kick_optional),
	KUNIT_CASE(test_host_kick_polling_runs_only_when_wanted),
	KUNIT_CASE(test_host_kick_restart),
	KUNIT_CASE(test_host_kick_after_unregister),
	KUNIT_CASE(test_host_kick_register_after_up),
	KUNIT_CASE(test_doorbell_fallback_without_msi_domain),
	KUNIT_CASE(test_doorbell_handler_reports_kick),
	KUNIT_CASE(test_doorbell_handler_ignores_when_down),
	{}
};

static struct kunit_suite pcie_device_test_suite = {
	.name		= "pci-epf-pcie-device",
	.init		= test_init,
	.exit		= test_exit,
	.test_cases	= pcie_device_test_cases,
};

kunit_test_suite(pcie_device_test_suite);
