// SPDX-License-Identifier: GPL-2.0
/*
 * crc32_pl.c -- Linux driver for the PL CRC32 accelerator (SAMBA_CRC32_PL)
 *
 *   data path : user buffer -> DMA buffer (DDR) -> AXI DMA MM2S (S_AXI_HP0)
 *               -> AXI4-Stream -> crc32_axis_top
 *   control   : crc32_axis_top AXI4-Lite registers + AXI DMA registers
 *   completion: crc32_axis_top irq (DONE after TLAST) -> IRQ_F2P[1]
 *
 * The AXI DMA is driven directly in simple (register) mode, so the
 * device-tree node of axi_dma_0 must NOT be claimed by the kernel's
 * xilinx_dma driver (system-user.dtsi changes its compatible).
 *
 * Large inputs are cut into chunk_kb pieces and sent through two DMA
 * buffers (ping-pong): the next piece is copied while the previous one is
 * being transferred. The CRC carries across pieces inside the IP.
 *
 * Interface: /dev/crc32pl  (see crc32_pl_ioctl.h)
 * API level : Linux 4.14 (PetaLinux 2018.3)
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/dma-mapping.h>
#include <linux/uaccess.h>
#include <linux/completion.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/slab.h>

#include "crc32_pl_ioctl.h"

#define DRV_NAME "crc32pl"

static unsigned int chunk_kb = 1024;
module_param(chunk_kb, uint, 0444);
MODULE_PARM_DESC(chunk_kb, "bytes per DMA transfer in KB (two buffers are allocated)");

struct crc32pl_dev {
	struct device     *dev;
	void __iomem      *crc;          /* crc32_axis_top registers */
	void __iomem      *dma;          /* axi_dma registers        */
	int                irq;
	struct miscdevice  misc;
	void              *buf[2];
	dma_addr_t         buf_phys[2];
	size_t             chunk;
	int                cur;
	bool               pending;      /* a DMA transfer is in flight */
	struct completion  done;
	struct mutex       lock;
	atomic_t           opened;
	u64                total;
	u32                transfers;
};

static inline u32 crc_rd(struct crc32pl_dev *d, u32 o) { return ioread32(d->crc + o); }
static inline void crc_wr(struct crc32pl_dev *d, u32 o, u32 v) { iowrite32(v, d->crc + o); }
static inline u32 dma_rd(struct crc32pl_dev *d, u32 o) { return ioread32(d->dma + o); }
static inline void dma_wr(struct crc32pl_dev *d, u32 o, u32 v) { iowrite32(v, d->dma + o); }

static irqreturn_t crc32pl_isr(int irq, void *data)
{
	struct crc32pl_dev *d = data;

	if (!(crc_rd(d, CRC_REG_STATUS) & CRC_ST_DONE))
		return IRQ_NONE;
	crc_wr(d, CRC_REG_STATUS, CRC_ST_DONE);       /* W1C -> irq low */
	complete(&d->done);
	return IRQ_HANDLED;
}

static int dma_reset(struct crc32pl_dev *d)
{
	int i;

	dma_wr(d, DMA_MM2S_DMACR, DMA_CR_RESET);
	for (i = 0; i < 1000; i++) {
		if (!(dma_rd(d, DMA_MM2S_DMACR) & DMA_CR_RESET))
			break;
		udelay(10);
	}
	if (dma_rd(d, DMA_MM2S_DMACR) & DMA_CR_RESET)
		return -EIO;
	dma_wr(d, DMA_MM2S_DMACR, DMA_CR_RS);         /* run, no DMA interrupts */
	return 0;
}

/* wait for the transfer in flight (if any) */
static int crc32pl_wait(struct crc32pl_dev *d)
{
	long t;
	u32 sr;

	if (!d->pending)
		return 0;
	t = wait_for_completion_timeout(&d->done, msecs_to_jiffies(2000));
	d->pending = false;
	sr = dma_rd(d, DMA_MM2S_DMASR);
	if (!t || (sr & DMA_SR_ERR_MASK)) {
		dev_err(d->dev, "transfer %s: DMASR=0x%08x CRC STATUS=0x%08x\n",
			t ? "error" : "timeout", sr, crc_rd(d, CRC_REG_STATUS));
		dma_reset(d);
		return -EIO;
	}
	return 0;
}

static void crc32pl_start(struct crc32pl_dev *d, dma_addr_t phys, size_t len)
{
	int i;

	/* DMA becomes idle right after the last beat; normally immediate */
	for (i = 0; i < 100 && !(dma_rd(d, DMA_MM2S_DMASR) & (DMA_SR_IDLE | DMA_SR_HALTED)); i++)
		udelay(1);
	reinit_completion(&d->done);
	d->pending = true;
	wmb();                                        /* buffer data before DMA start */
	dma_wr(d, DMA_MM2S_SA, (u32)phys);
	dma_wr(d, DMA_MM2S_LENGTH, (u32)len);         /* starts the transfer */
}

static void crc32pl_clear(struct crc32pl_dev *d)
{
	crc_wr(d, CRC_REG_CTRL, CRC_CTRL_IRQ_EN | CRC_CTRL_CLEAR);
	d->total = 0;
	d->transfers = 0;
}

static int crc32pl_open(struct inode *inode, struct file *f)
{
	struct crc32pl_dev *d = container_of(f->private_data, struct crc32pl_dev, misc);

	if (atomic_xchg(&d->opened, 1))
		return -EBUSY;
	if (f->f_flags & O_TRUNC) {                   /* "cat file > /dev/crc32pl" */
		mutex_lock(&d->lock);
		crc32pl_wait(d);
		crc32pl_clear(d);
		mutex_unlock(&d->lock);
	}
	return 0;
}

static int crc32pl_release(struct inode *inode, struct file *f)
{
	struct crc32pl_dev *d = container_of(f->private_data, struct crc32pl_dev, misc);

	mutex_lock(&d->lock);
	crc32pl_wait(d);
	mutex_unlock(&d->lock);
	atomic_set(&d->opened, 0);
	return 0;
}

static ssize_t crc32pl_write(struct file *f, const char __user *ubuf, size_t len, loff_t *off)
{
	struct crc32pl_dev *d = container_of(f->private_data, struct crc32pl_dev, misc);
	size_t done = 0;
	int ret = 0;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	while (done < len) {
		size_t n = min(len - done, d->chunk);
		void *b = d->buf[d->cur];

		/* copy the next piece while the previous one is still in flight */
		if (copy_from_user(b, ubuf + done, n)) {
			ret = -EFAULT;
			break;
		}
		ret = crc32pl_wait(d);
		if (ret)
			break;
		crc32pl_start(d, d->buf_phys[d->cur], n);
		d->cur ^= 1;
		d->total += n;
		d->transfers++;
		done += n;
	}
	mutex_unlock(&d->lock);
	return done ? done : ret;
}

static int crc32pl_get(struct crc32pl_dev *d, struct crc32pl_result *r)
{
	int ret;

	mutex_lock(&d->lock);
	ret = crc32pl_wait(d);
	r->crc         = crc_rd(d, CRC_REG_RESULT);
	r->bytes       = crc_rd(d, CRC_REG_BYTES);
	r->beats       = crc_rd(d, CRC_REG_BEATS);
	r->hw_cycles   = crc_rd(d, CRC_REG_CYCLES);
	r->transfers   = d->transfers;
	r->chunk_size  = d->chunk;
	r->total_bytes = d->total;
	mutex_unlock(&d->lock);
	return ret;
}

static ssize_t crc32pl_read(struct file *f, char __user *ubuf, size_t len, loff_t *off)
{
	struct crc32pl_dev *d = container_of(f->private_data, struct crc32pl_dev, misc);
	struct crc32pl_result r;
	char kbuf[128];
	int n, ret;

	if (*off)
		return 0;
	ret = crc32pl_get(d, &r);
	if (ret)
		return ret;
	n = scnprintf(kbuf, sizeof(kbuf),
		      "crc32=0x%08X bytes=%llu transfers=%u hw_cycles=%u\n",
		      r.crc, (unsigned long long)r.total_bytes, r.transfers, r.hw_cycles);
	if (len < n)
		return -EINVAL;
	if (copy_to_user(ubuf, kbuf, n))
		return -EFAULT;
	*off = n;
	return n;
}

static long crc32pl_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct crc32pl_dev *d = container_of(f->private_data, struct crc32pl_dev, misc);
	struct crc32pl_result r;
	int ret;

	switch (cmd) {
	case CRC32PL_IOC_CLEAR:
		mutex_lock(&d->lock);
		crc32pl_wait(d);
		crc32pl_clear(d);
		mutex_unlock(&d->lock);
		return 0;
	case CRC32PL_IOC_GET:
		ret = crc32pl_get(d, &r);
		if (copy_to_user((void __user *)arg, &r, sizeof(r)))
			return -EFAULT;
		return ret;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations crc32pl_fops = {
	.owner          = THIS_MODULE,
	.open           = crc32pl_open,
	.release        = crc32pl_release,
	.write          = crc32pl_write,
	.read           = crc32pl_read,
	.unlocked_ioctl = crc32pl_ioctl,
	.llseek         = no_llseek,
};

static int crc32pl_probe(struct platform_device *pdev)
{
	struct crc32pl_dev *d;
	struct resource *res;
	struct device_node *dma_np;
	u32 id;
	int ret, i;

	d = devm_kzalloc(&pdev->dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->dev = &pdev->dev;
	init_completion(&d->done);
	mutex_init(&d->lock);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	d->crc = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(d->crc))
		return PTR_ERR(d->crc);
	id = crc_rd(d, CRC_REG_ID);
	if (id != CRC_ID_VALUE) {
		dev_err(&pdev->dev, "bad ID 0x%08x (expected 0x%08x)\n", id, CRC_ID_VALUE);
		return -ENODEV;
	}

	dma_np = of_parse_phandle(pdev->dev.of_node, "ego,dma", 0);
	if (!dma_np) {
		dev_err(&pdev->dev, "missing \"ego,dma = <&axi_dma_0>\" in device tree\n");
		return -ENODEV;
	}
	d->dma = of_iomap(dma_np, 0);
	of_node_put(dma_np);
	if (!d->dma)
		return -ENOMEM;
	ret = dma_reset(d);
	if (ret) {
		dev_err(&pdev->dev, "AXI DMA reset failed\n");
		goto err_unmap;
	}

	d->irq = platform_get_irq(pdev, 0);
	if (d->irq < 0) {
		ret = d->irq;
		goto err_unmap;
	}
	ret = devm_request_irq(&pdev->dev, d->irq, crc32pl_isr, 0, DRV_NAME, d);
	if (ret)
		goto err_unmap;

	ret = dma_set_coherent_mask(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		goto err_unmap;
	/* chunk_kb = 0 would make write() loop forever; > 8191 KB overflows the
	 * 23-bit DMA LENGTH register (max 8,388,607 bytes) */
	if (chunk_kb < 1 || chunk_kb > 8191) {
		dev_warn(&pdev->dev, "chunk_kb=%u out of range 1..8191, using 1024\n", chunk_kb);
		chunk_kb = 1024;
	}
	d->chunk = (size_t)chunk_kb * 1024;
	for (i = 0; i < 2; i++) {
		d->buf[i] = dmam_alloc_coherent(&pdev->dev, d->chunk, &d->buf_phys[i], GFP_KERNEL);
		if (!d->buf[i]) {
			dev_err(&pdev->dev, "cannot allocate 2 x %zu KB DMA buffers\n", d->chunk / 1024);
			ret = -ENOMEM;
			goto err_unmap;
		}
	}
	crc32pl_clear(d);

	d->misc.minor  = MISC_DYNAMIC_MINOR;
	d->misc.name   = DRV_NAME;
	d->misc.fops   = &crc32pl_fops;
	d->misc.parent = &pdev->dev;
	d->misc.mode   = 0666;
	ret = misc_register(&d->misc);
	if (ret)
		goto err_unmap;

	platform_set_drvdata(pdev, d);
	dev_info(&pdev->dev, "CRC32 PL ready: /dev/%s, crc %pa, irq %d, chunk %zu KB x2\n",
		 DRV_NAME, &res->start, d->irq, d->chunk / 1024);
	return 0;

err_unmap:
	iounmap(d->dma);
	return ret;
}

static int crc32pl_remove(struct platform_device *pdev)
{
	struct crc32pl_dev *d = platform_get_drvdata(pdev);

	misc_deregister(&d->misc);
	crc_wr(d, CRC_REG_CTRL, 0);
	dma_wr(d, DMA_MM2S_DMACR, 0);
	iounmap(d->dma);
	return 0;
}

static const struct of_device_id crc32pl_of_match[] = {
	{ .compatible = "ego,crc32-axis" },
	{ .compatible = "xlnx,crc32-axis-1.0" },   /* name generated from the packaged IP */
	{ /* end */ }
};
MODULE_DEVICE_TABLE(of, crc32pl_of_match);

static struct platform_driver crc32pl_driver = {
	.probe  = crc32pl_probe,
	.remove = crc32pl_remove,
	.driver = {
		.name           = DRV_NAME,
		.of_match_table = crc32pl_of_match,
	},
};
module_platform_driver(crc32pl_driver);

MODULE_DESCRIPTION("PL CRC32 accelerator (AXI DMA MM2S + AXI4-Stream CRC32 IP)");
MODULE_LICENSE("GPL");
