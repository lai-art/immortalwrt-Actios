// SPDX-License-Identifier: GPL-2.0
/*
 * smd_diag.c - Expose MSM8916 modem SMD "DIAG" channels as /dev/diag*
 *
 * Based on drivers/rpmsg/rpmsg_char.c (mainline Linux).
 * Binds to the modem's SMD DIAG / DIAG_CNTL channels and creates
 * character devices so userspace DIAG tools (QPST/QXDM/diag-router)
 * can talk to the modem's DIAG protocol (HDLC) directly.
 *
 * Target: MSM8916 (Snapdragon 410), kernel 6.12.49-msm8916
 *         msm8916-mainline/linux commit 93a71ee9468dd8d47a9e082e5d818608f08712e3
 *
 * This is a FEASIBILITY module: verify the DIAG SMD channel is reachable
 * from userspace. It does NOT implement IMEI writing itself.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/rpmsg.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <uapi/linux/rpmsg.h>

#include "rpmsg_internal.h"

#define SMD_DIAG_MAX (8)

static dev_t diag_major;
static DEFINE_IDA(diag_minor_ida);

/**
 * struct diag_eptdev - one /dev/diagN backed by one SMD channel
 */
struct diag_eptdev {
	struct device dev;
	struct cdev cdev;

	struct rpmsg_device *rpdev;
	struct rpmsg_channel_info chinfo;

	struct mutex ept_lock;
	struct rpmsg_endpoint *ept;

	spinlock_t queue_lock;
	struct sk_buff_head queue;
	wait_queue_head_t readq;
};

#define to_diag_eptdev(d) container_of(d, struct diag_eptdev, dev)
#define cdev_to_diag_eptdev(c) container_of(c, struct diag_eptdev, cdev)

static int diag_ept_cb(struct rpmsg_device *rpdev, void *buf, int len,
		       void *priv, u32 addr)
{
	struct diag_eptdev *eptdev = priv;
	struct sk_buff *skb;

	skb = alloc_skb(len, GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;
	skb_put_data(skb, buf, len);

	spin_lock(&eptdev->queue_lock);
	skb_queue_tail(&eptdev->queue, skb);
	spin_unlock(&eptdev->queue_lock);

	wake_up_interruptible(&eptdev->readq);
	return 0;
}

static int diag_eptdev_open(struct inode *inode, struct file *filp)
{
	struct diag_eptdev *eptdev = cdev_to_diag_eptdev(inode->i_cdev);
	struct rpmsg_endpoint *ept;

	mutex_lock(&eptdev->ept_lock);
	if (eptdev->ept) {
		mutex_unlock(&eptdev->ept_lock);
		return -EBUSY;
	}
	if (!eptdev->rpdev) {
		mutex_unlock(&eptdev->ept_lock);
		return -ENETRESET;
	}

	ept = rpmsg_create_ept(eptdev->rpdev, diag_ept_cb, eptdev,
			       eptdev->chinfo);
	if (!ept) {
		dev_err(&eptdev->dev, "failed to open %s\n", eptdev->chinfo.name);
		mutex_unlock(&eptdev->ept_lock);
		return -EINVAL;
	}

	eptdev->ept = ept;
	filp->private_data = eptdev;
	get_device(&eptdev->dev);
	mutex_unlock(&eptdev->ept_lock);
	return 0;
}

static int diag_eptdev_release(struct inode *inode, struct file *filp)
{
	struct diag_eptdev *eptdev = filp->private_data;

	mutex_lock(&eptdev->ept_lock);
	if (eptdev->ept) {
		rpmsg_destroy_ept(eptdev->ept);
		eptdev->ept = NULL;
	}
	mutex_unlock(&eptdev->ept_lock);

	skb_queue_purge(&eptdev->queue);
	put_device(&eptdev->dev);
	return 0;
}

static ssize_t diag_eptdev_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct diag_eptdev *eptdev = iocb->ki_filp->private_data;
	unsigned long flags;
	struct sk_buff *skb;
	int use;

	if (!eptdev->ept)
		return -EPIPE;

	spin_lock_irqsave(&eptdev->queue_lock, flags);
	if (skb_queue_empty(&eptdev->queue)) {
		spin_unlock_irqrestore(&eptdev->queue_lock, flags);
		if (iocb->ki_filp->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(eptdev->readq,
				!skb_queue_empty(&eptdev->queue) || !eptdev->ept))
			return -ERESTARTSYS;
		if (!eptdev->ept)
			return -EPIPE;
		spin_lock_irqsave(&eptdev->queue_lock, flags);
	}

	skb = skb_dequeue(&eptdev->queue);
	spin_unlock_irqrestore(&eptdev->queue_lock, flags);
	if (!skb)
		return -EFAULT;

	use = min_t(size_t, iov_iter_count(to), skb->len);
	if (copy_to_iter(skb->data, use, to) != use)
		use = -EFAULT;
	kfree_skb(skb);
	return use;
}

static ssize_t diag_eptdev_write_iter(struct kiocb *iocb,
				      struct iov_iter *from)
{
	struct diag_eptdev *eptdev = iocb->ki_filp->private_data;
	size_t len = iov_iter_count(from);
	void *kbuf;
	int ret;

	kbuf = kzalloc(len, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;
	if (!copy_from_iter_full(kbuf, len, from)) {
		ret = -EFAULT;
		goto free_kbuf;
	}

	if (mutex_lock_interruptible(&eptdev->ept_lock)) {
		ret = -ERESTARTSYS;
		goto free_kbuf;
	}
	if (!eptdev->ept) {
		ret = -EPIPE;
		goto unlock;
	}
	ret = rpmsg_sendto(eptdev->ept, kbuf, len, eptdev->chinfo.dst);
unlock:
	mutex_unlock(&eptdev->ept_lock);
free_kbuf:
	kfree(kbuf);
	return ret < 0 ? ret : len;
}

static __poll_t diag_eptdev_poll(struct file *filp, poll_table *wait)
{
	struct diag_eptdev *eptdev = filp->private_data;
	__poll_t mask = 0;

	if (!eptdev->ept)
		return EPOLLERR;
	poll_wait(filp, &eptdev->readq, wait);
	if (!skb_queue_empty(&eptdev->queue))
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static const struct file_operations diag_eptdev_fops = {
	.owner = THIS_MODULE,
	.open = diag_eptdev_open,
	.release = diag_eptdev_release,
	.read_iter = diag_eptdev_read_iter,
	.write_iter = diag_eptdev_write_iter,
	.poll = diag_eptdev_poll,
};

static ssize_t name_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct diag_eptdev *eptdev = dev_get_drvdata(dev);
	return sprintf(buf, "%s\n", eptdev->chinfo.name);
}
static DEVICE_ATTR_RO(name);

static struct attribute *diag_eptdev_attrs[] = {
	&dev_attr_name.attr,
	NULL
};
ATTRIBUTE_GROUPS(diag_eptdev);

static void diag_eptdev_release_device(struct device *dev)
{
	struct diag_eptdev *eptdev = to_diag_eptdev(dev);
	ida_free(&diag_minor_ida, MINOR(dev->devt));
	kfree(eptdev);
}

static int diag_eptdev_add(struct rpmsg_device *rpdev)
{
	struct diag_eptdev *eptdev;
	struct device *dev;
	int ret;

	eptdev = kzalloc(sizeof(*eptdev), GFP_KERNEL);
	if (!eptdev)
		return -ENOMEM;

	dev = &eptdev->dev;
	eptdev->rpdev = rpdev;
	mutex_init(&eptdev->ept_lock);
	spin_lock_init(&eptdev->queue_lock);
	skb_queue_head_init(&eptdev->queue);
	init_waitqueue_head(&eptdev->readq);

	memcpy(eptdev->chinfo.name, rpdev->id.name, RPMSG_NAME_SIZE);
	eptdev->chinfo.src = rpdev->src;
	eptdev->chinfo.dst = rpdev->dst;

	device_initialize(dev);
	dev->class = &rpmsg_class;
	dev->parent = &rpdev->dev;
	dev->groups = diag_eptdev_groups;
	dev_set_drvdata(dev, eptdev);

	cdev_init(&eptdev->cdev, &diag_eptdev_fops);
	eptdev->cdev.owner = THIS_MODULE;

	ret = ida_alloc_max(&diag_minor_ida, SMD_DIAG_MAX - 1, GFP_KERNEL);
	if (ret < 0)
		goto free_eptdev;
	dev->devt = MKDEV(MAJOR(diag_major), ret);

	dev_set_name(dev, "diag%d", ret);
	ret = cdev_device_add(&eptdev->cdev, &eptdev->dev);
	if (ret)
		goto free_minor;

	dev->release = diag_eptdev_release_device;
	dev_set_drvdata(&rpdev->dev, eptdev);
	dev_info(&rpdev->dev, "created /dev/%s for SMD channel '%s'\n",
		 dev_name(dev), eptdev->chinfo.name);
	return 0;

free_minor:
	ida_free(&diag_minor_ida, MINOR(dev->devt));
free_eptdev:
	put_device(dev);
	kfree(eptdev);
	return ret;
}

static int smd_diag_probe(struct rpmsg_device *rpdev)
{
	return diag_eptdev_add(rpdev);
}

static void smd_diag_remove(struct rpmsg_device *rpdev)
{
	struct diag_eptdev *eptdev;

	eptdev = dev_get_drvdata(&rpdev->dev);
	if (!eptdev)
		return;

	mutex_lock(&eptdev->ept_lock);
	eptdev->rpdev = NULL;
	if (eptdev->ept) {
		rpmsg_destroy_ept(eptdev->ept);
		eptdev->ept = NULL;
	}
	mutex_unlock(&eptdev->ept_lock);

	wake_up_interruptible(&eptdev->readq);
	cdev_device_del(&eptdev->cdev, &eptdev->dev);
	put_device(&eptdev->dev);
}

/* Bind the primary DIAG channel and its control companion.
 * DIAG_CMD / DIAG_2 are optional and can be added if needed. */
static struct rpmsg_device_id smd_diag_id_table[] = {
	{ .name = "DIAG" },
	{ .name = "DIAG_CNTL" },
	{ },
};
MODULE_DEVICE_TABLE(rpmsg, smd_diag_id_table);

/* NOTE: no .callback here! rpmsg core auto-creates an endpoint with
 * priv=NULL for drivers that provide one, which would crash our cb.
 * We create our own endpoint in probe() with correct priv. */
static struct rpmsg_driver smd_diag_driver = {
	.probe = smd_diag_probe,
	.remove = smd_diag_remove,
	.id_table = smd_diag_id_table,
	.drv.name = "smd_diag",
};

static int __init smd_diag_init(void)
{
	int ret;

	ret = alloc_chrdev_region(&diag_major, 0, SMD_DIAG_MAX, "smd_diag");
	if (ret < 0) {
		pr_err("failed to allocate char dev region\n");
		return ret;
	}

	ret = register_rpmsg_driver(&smd_diag_driver);
	if (ret < 0) {
		pr_err("failed to register rpmsg driver\n");
		unregister_chrdev_region(diag_major, SMD_DIAG_MAX);
		return ret;
	}

	pr_info("smd_diag loaded: major=%d, binding DIAG/DIAG_CNTL\n",
		MAJOR(diag_major));
	return 0;
}

static void __exit smd_diag_exit(void)
{
	unregister_rpmsg_driver(&smd_diag_driver);
	unregister_chrdev_region(diag_major, SMD_DIAG_MAX);
	pr_info("smd_diag unloaded\n");
}

module_init(smd_diag_init);
module_exit(smd_diag_exit);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Expose MSM8916 SMD DIAG channels as /dev/diag* (feasibility)");
MODULE_AUTHOR("for lai-art UFI003");
