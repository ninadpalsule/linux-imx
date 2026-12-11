// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * pcie-ep-notify: user space interface to the notifications between the host
 * and the PCIe endpoint function pci-epf-pcie-device.
 *
 * Creates /dev/pcie-ep-notifyN for each of the first "nchan" channels.
 *
 *  - write() raises the MSI of the channel to the host. A user space program
 *    writes its data to the shared memory first and then writes to the node
 *    of its channel to tell the host that the data is there.
 *  - poll() reports EPOLLIN when the host has kicked the channel since the
 *    file was opened or last read. read() then returns the value of the
 *    host_kick counter of the channel as a native endian u32 and waits for
 *    the next kick when there is none (-EAGAIN with O_NONBLOCK). Several
 *    kicks can be reported as one, and a count lower than the last one means
 *    that the endpoint was restarted. The host's data is in the shared
 *    memory when poll() or read() report a kick.
 *
 * Copyright 2026 IBM Corp.
 */

#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/pci-epf-pcie-device.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

static unsigned int nchan = 1;
module_param(nchan, uint, 0444);
MODULE_PARM_DESC(nchan, "Number of channels to create nodes for (default 1, max 8)");

struct pcie_ep_notify {
	unsigned int		ch;
	char			name[24];
	struct miscdevice	misc;
	wait_queue_head_t	wq;
	spinlock_t		lock;	/* protects the two below */
	u32			seq;	/* number of kicks reported, never reset */
	u32			count;	/* host_kick counter of the last report */
};

/* State of one open file: the last report that it has seen */
struct pcie_ep_notify_file {
	struct pcie_ep_notify	*n;
	u32			seen;
	bool			poll_traced;	/* trace: reported by poll() */
};

static struct pcie_ep_notify notify[PCIE_EP_MAX_CHAN];

static int pcie_ep_notify_open(struct inode *inode, struct file *filp)
{
	struct pcie_ep_notify *n = container_of(filp->private_data,
						struct pcie_ep_notify, misc);
	struct pcie_ep_notify_file *f;
	unsigned long flags;

	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;

	f->n = n;
	spin_lock_irqsave(&n->lock, flags);
	f->seen = n->seq;
	spin_unlock_irqrestore(&n->lock, flags);

	dev_dbg(n->misc.this_device, "open, last report seen is %u\n",
		f->seen);
	filp->private_data = f;
	return stream_open(inode, filp);
}

static int pcie_ep_notify_release(struct inode *inode, struct file *filp)
{
	struct pcie_ep_notify_file *f = filp->private_data;

	dev_dbg(f->n->misc.this_device, "release\n");
	kfree(f);
	return 0;
}

/* Is there a report that this file has not seen? */
static bool pcie_ep_notify_pending(struct pcie_ep_notify_file *f)
{
	struct pcie_ep_notify *n = f->n;
	unsigned long flags;
	bool pending;

	spin_lock_irqsave(&n->lock, flags);
	pending = n->seq != f->seen;
	spin_unlock_irqrestore(&n->lock, flags);

	return pending;
}

/*
 * Any write raises the interrupt once; the data written is ignored.
 * Fails with -ENOTCONN if the endpoint is down or the host has not enabled
 * the vector, in which case the host has not been interrupted.
 */
static ssize_t pcie_ep_notify_write(struct file *filp, const char __user *buf,
				    size_t len, loff_t *ppos)
{
	struct pcie_ep_notify_file *f = filp->private_data;
	int ret;

	if (!len)
		return -EINVAL;

	dev_dbg(f->n->misc.this_device, "write of %zu bytes, raising channel %u\n",
		len, f->n->ch);
	ret = pcie_ep_raise(f->n->ch);
	dev_dbg(f->n->misc.this_device, "raise channel %u returned %d\n",
		f->n->ch, ret);
	if (ret)
		return ret;

	return len;
}

static ssize_t pcie_ep_notify_read(struct file *filp, char __user *buf,
				   size_t len, loff_t *ppos)
{
	struct pcie_ep_notify_file *f = filp->private_data;
	struct pcie_ep_notify *n = f->n;
	unsigned long flags;
	u32 count;
	int ret;

	if (len < sizeof(count))
		return -EINVAL;

	if (!pcie_ep_notify_pending(f)) {
		if (filp->f_flags & O_NONBLOCK) {
			dev_dbg(n->misc.this_device, "read, no kick pending, returning -EAGAIN\n");
			return -EAGAIN;
		}

		dev_dbg(n->misc.this_device, "read, waiting for a kick of the host\n");
		ret = wait_event_interruptible(n->wq, pcie_ep_notify_pending(f));
		if (ret) {
			dev_dbg(n->misc.this_device, "read, wait interrupted: %d\n",
				ret);
			return ret;
		}
	}

	spin_lock_irqsave(&n->lock, flags);
	f->seen = n->seq;
	f->poll_traced = false;
	count = n->count;
	spin_unlock_irqrestore(&n->lock, flags);

	dev_dbg(n->misc.this_device, "read returns host_kick count %u\n",
		count);
	if (copy_to_user(buf, &count, sizeof(count)))
		return -EFAULT;

	return sizeof(count);
}

static __poll_t pcie_ep_notify_poll(struct file *filp, poll_table *wait)
{
	struct pcie_ep_notify_file *f = filp->private_data;
	__poll_t mask = EPOLLOUT | EPOLLWRNORM;	/* write() never blocks */

	poll_wait(filp, &f->n->wq, wait);
	if (pcie_ep_notify_pending(f)) {
		mask |= EPOLLIN | EPOLLRDNORM;
		/* Once per kick: poll() is called again until read() */
		if (!f->poll_traced) {
			f->poll_traced = true;
			dev_dbg(f->n->misc.this_device, "poll reports EPOLLIN\n");
		}
	}

	return mask;
}

static const struct file_operations pcie_ep_notify_fops = {
	.owner		= THIS_MODULE,
	.open		= pcie_ep_notify_open,
	.release	= pcie_ep_notify_release,
	.write		= pcie_ep_notify_write,
	.read		= pcie_ep_notify_read,
	.poll		= pcie_ep_notify_poll,
};

static void pcie_ep_notify_up(void *ctx, void *virt, dma_addr_t phys,
			      size_t size)
{
	struct pcie_ep_notify *n = ctx;

	dev_dbg(n->misc.this_device, "endpoint is up\n");
}

static void pcie_ep_notify_down(void *ctx)
{
	struct pcie_ep_notify *n = ctx;

	dev_dbg(n->misc.this_device, "endpoint is down\n");
}

/* Called with the endpoint function's lock held: must not sleep */
static void pcie_ep_notify_host_kick(void *ctx, u32 count)
{
	struct pcie_ep_notify *n = ctx;
	unsigned long flags;

	spin_lock_irqsave(&n->lock, flags);
	n->count = count;
	n->seq++;
	spin_unlock_irqrestore(&n->lock, flags);

	dev_dbg(n->misc.this_device, "host kick, count %u, waking up the readers\n",
		count);
	wake_up_interruptible(&n->wq);
}

static const struct pcie_ep_client_ops pcie_ep_notify_ops = {
	.up		= pcie_ep_notify_up,
	.down		= pcie_ep_notify_down,
	.host_kick	= pcie_ep_notify_host_kick,
};

static void pcie_ep_notify_remove(struct pcie_ep_notify *n)
{
	pcie_ep_unregister_client(n->ch);
	misc_deregister(&n->misc);
}

static int pcie_ep_notify_add(unsigned int ch)
{
	struct pcie_ep_notify *n = &notify[ch];
	int ret;

	n->ch = ch;
	init_waitqueue_head(&n->wq);
	spin_lock_init(&n->lock);
	snprintf(n->name, sizeof(n->name), "pcie-ep-notify%u", ch);
	n->misc.minor = MISC_DYNAMIC_MINOR;
	n->misc.name = n->name;
	n->misc.fops = &pcie_ep_notify_fops;
	n->misc.mode = 0600;

	ret = misc_register(&n->misc);
	if (ret)
		return ret;

	ret = pcie_ep_register_client(ch, &pcie_ep_notify_ops, n);
	if (ret)
		misc_deregister(&n->misc);
	else
		dev_dbg(n->misc.this_device, "/dev/%s registered for channel %u\n",
			n->name, ch);

	return ret;
}

static int __init pcie_ep_notify_init(void)
{
	unsigned int ch;
	int ret;

	if (!nchan || nchan > PCIE_EP_MAX_CHAN)
		return -EINVAL;

	for (ch = 0; ch < nchan; ch++) {
		ret = pcie_ep_notify_add(ch);
		if (ret)
			goto err;
	}

	return 0;

err:
	while (ch--)
		pcie_ep_notify_remove(&notify[ch]);

	return ret;
}
module_init(pcie_ep_notify_init);

static void __exit pcie_ep_notify_exit(void)
{
	unsigned int ch;

	for (ch = nchan; ch--;)
		pcie_ep_notify_remove(&notify[ch]);
}
module_exit(pcie_ep_notify_exit);

MODULE_DESCRIPTION("User space interface to the PCIe endpoint function notifications");
MODULE_LICENSE("GPL");
