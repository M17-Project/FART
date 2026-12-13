// SPDX-License-Identifier: GPL-2.0-only
/*
 * linht-m33: SAI1 of the LinHT held for the Cortex-M33, in place of fsl-sai.
 *
 * The M33 firmware of FART (platform/linht/m33/firmware) reads and writes
 * the SX1255 through SAI1 and eDMA1 channels 22 and 21 itself. The driver
 * is bound to the SAI1 node (443b0000.sai) through driver_override after
 * fsl-sai was unbound, so the device tree stays as it is. While it is
 * bound:
 *
 *  - it holds the bus clock of SAI1 ("bus" of the node) on, which the M33
 *    cannot do itself, and the pins of SAI1 (the driver core selects
 *    their "default" state before probe);
 *  - it gives the shared region m33-shm (compatible "linht,m33-shm" under
 *    /reserved-memory, in the device tree of the image or added by the
 *    boot script of platform/linht/m33/boot) to user space as
 *    /dev/linht-m33, mapped without cache;
 *  - it watches the frame count of the M33 in the status page of the
 *    region every 20 ms, and when the page says "live" and the count has
 *    moved since the probe (or the last trip) and then stands still for
 *    stall_ms (100), it stops the hardware as below, because the firmware
 *    has died with the eDMA still running. A page left "live" by a
 *    firmware that died earlier does not arm the watch, because its count
 *    never moves.
 *
 * Stopping the hardware ("reset"): the two eDMA1 channels of SAI1 (rx =
 * 22, tx = 21) are requested through the DMA engine with the names of the
 * node, terminated and released, which disables their requests and waits
 * for the active minor loop, and the receiver and the transmitter of SAI1
 * are disabled, reset and their FIFOs cleared. This runs at probe, on
 * remove, on a write to the attribute "reset" and when the watch trips.
 * fsl-sai writes all its registers again at its next stream, so it gets
 * a clean SAI1 back.
 *
 * The driver never touches the SX1255, LPSPI3 or a GPIO, and no eDMA
 * channel but 21 and 22.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dmaengine.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

#define SAI_TCSR	0x08
#define SAI_RCSR	0x88
#define SAI_CSR_TERE	BIT(31)
#define SAI_CSR_FR	BIT(25)
#define SAI_CSR_SR	BIT(24)
#define SAI_CSR_FLAGS	(BIT(20) | BIT(19) | BIT(18))	/* WSF, SEF, FEF: write 1 to clear */

/* Status page of the region, the fields of struct linht_m33_status
 * (platform/linht/m33/m33_shm.h) that are read here */
#define SHM_MAGIC	0x4633334d
#define ST_MAGIC	0x00
#define ST_STATE	0x0c
#define ST_FRAMES_LO	0x10
#define ST_FRAMES_HI	0x14
#define ST_LIVE		1

#define WATCH_MS	20

struct lm33 {
	struct device *dev;
	void __iomem *sai;
	struct clk *bus;
	phys_addr_t shm_phys;
	resource_size_t shm_size;
	void __iomem *status;
	struct miscdevice misc;
	struct delayed_work watch;
	struct mutex lock;		/* serialises reset */
	u64 last_frames;
	unsigned long last_change;	/* jiffies of the last change of the count */
	bool armed;			/* the count moved since the probe or the last trip */
	unsigned int stall_ms;
	unsigned int trips;
	unsigned int resets;
};

static void lm33_sai_off(struct lm33 *m)
{
	u32 v;
	int ret;

	writel(0, m->sai + SAI_RCSR);
	writel(0, m->sai + SAI_TCSR);
	/* TERE clears at the end of the frame; without the bit clock of the SX1255 it never does */
	ret = readl_poll_timeout(m->sai + SAI_RCSR, v, !(v & SAI_CSR_TERE), 10, 10000);
	if (ret)
		dev_warn(m->dev, "receiver did not stop (rcsr %08x)\n", v);
	ret = readl_poll_timeout(m->sai + SAI_TCSR, v, !(v & SAI_CSR_TERE), 10, 10000);
	if (ret)
		dev_warn(m->dev, "transmitter did not stop (tcsr %08x)\n", v);
	writel(SAI_CSR_SR, m->sai + SAI_RCSR);
	writel(SAI_CSR_SR, m->sai + SAI_TCSR);
	writel(0, m->sai + SAI_RCSR);
	writel(0, m->sai + SAI_TCSR);
	writel(SAI_CSR_FR | SAI_CSR_FLAGS, m->sai + SAI_RCSR);
	writel(SAI_CSR_FR | SAI_CSR_FLAGS, m->sai + SAI_TCSR);
}

static void lm33_dma_off(struct lm33 *m, const char *name)
{
	struct dma_chan *c = dma_request_chan(m->dev, name);

	if (IS_ERR(c)) {
		dev_warn(m->dev, "dma %s: %ld\n", name, PTR_ERR(c));
		return;
	}
	dmaengine_terminate_sync(c);
	dma_release_channel(c);
}

static void lm33_reset(struct lm33 *m, const char *why)
{
	mutex_lock(&m->lock);
	lm33_dma_off(m, "rx");
	lm33_dma_off(m, "tx");
	lm33_sai_off(m);
	m->resets++;
	mutex_unlock(&m->lock);
	dev_info(m->dev, "SAI1 and eDMA channels 21, 22 stopped (%s)\n", why);
}

static u64 lm33_frames(struct lm33 *m)
{
	u32 hi, lo;

	do {
		hi = readl(m->status + ST_FRAMES_HI);
		lo = readl(m->status + ST_FRAMES_LO);
	} while (hi != readl(m->status + ST_FRAMES_HI));
	return ((u64)hi << 32) | lo;
}

static bool lm33_live(struct lm33 *m)
{
	return readl(m->status + ST_MAGIC) == SHM_MAGIC &&
	       readl(m->status + ST_STATE) == ST_LIVE;
}

static void lm33_watch(struct work_struct *w)
{
	struct lm33 *m = container_of(to_delayed_work(w), struct lm33, watch);
	u64 f = lm33_frames(m);

	if (!lm33_live(m)) {
		m->armed = false;
		m->last_frames = f;
		m->last_change = jiffies;
	} else if (f != m->last_frames) {
		m->armed = true;
		m->last_frames = f;
		m->last_change = jiffies;
	} else if (m->armed &&
		   time_after(jiffies, m->last_change + msecs_to_jiffies(m->stall_ms))) {
		m->armed = false;
		m->trips++;
		dev_warn(m->dev, "M33 frame count stalled at %llu for %u ms\n", f, m->stall_ms);
		lm33_reset(m, "stall");
	}
	schedule_delayed_work(&m->watch, msecs_to_jiffies(WATCH_MS));
}

static int lm33_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct lm33 *m = container_of(file->private_data, struct lm33, misc);
	unsigned long size = vma->vm_end - vma->vm_start;
	unsigned long off = vma->vm_pgoff << PAGE_SHIFT;

	if (off >= m->shm_size || size > m->shm_size - off)
		return -EINVAL;
	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
	vm_flags_set(vma, VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
	return remap_pfn_range(vma, vma->vm_start, (m->shm_phys + off) >> PAGE_SHIFT, size,
			       vma->vm_page_prot);
}

static const struct file_operations lm33_fops = {
	.owner = THIS_MODULE,
	.mmap = lm33_mmap,
};

static ssize_t reset_store(struct device *dev, struct device_attribute *attr, const char *buf,
			   size_t n)
{
	lm33_reset(dev_get_drvdata(dev), "reset attribute");
	return n;
}
static DEVICE_ATTR_WO(reset);

static ssize_t status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct lm33 *m = dev_get_drvdata(dev);

	return sysfs_emit(buf, "live=%d frames=%llu armed=%d trips=%u resets=%u stall_ms=%u\n",
			  lm33_live(m), lm33_frames(m), m->armed, m->trips, m->resets,
			  m->stall_ms);
}
static DEVICE_ATTR_RO(status);

static ssize_t stall_ms_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", ((struct lm33 *)dev_get_drvdata(dev))->stall_ms);
}

static ssize_t stall_ms_store(struct device *dev, struct device_attribute *attr, const char *buf,
			      size_t n)
{
	unsigned int v;

	if (kstrtouint(buf, 0, &v) || v < 2 * WATCH_MS)
		return -EINVAL;
	((struct lm33 *)dev_get_drvdata(dev))->stall_ms = v;
	return n;
}
static DEVICE_ATTR_RW(stall_ms);

static struct attribute *lm33_attrs[] = {
	&dev_attr_reset.attr,
	&dev_attr_status.attr,
	&dev_attr_stall_ms.attr,
	NULL,
};
ATTRIBUTE_GROUPS(lm33);

static int lm33_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np;
	struct resource r;
	struct lm33 *m;
	int ret;

	if (!of_device_is_compatible(dev->of_node, "fsl,imx93-sai"))
		return -ENODEV;
	np = of_find_compatible_node(NULL, NULL, "linht,m33-shm");
	if (!np)
		return dev_err_probe(dev, -ENODEV, "no linht,m33-shm region under /reserved-memory\n");
	ret = of_address_to_resource(np, 0, &r);
	of_node_put(np);
	if (ret)
		return ret;

	m = devm_kzalloc(dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	m->dev = dev;
	m->shm_phys = r.start;
	m->shm_size = resource_size(&r);
	m->stall_ms = 100;
	mutex_init(&m->lock);
	INIT_DELAYED_WORK(&m->watch, lm33_watch);
	platform_set_drvdata(pdev, m);

	m->sai = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(m->sai))
		return PTR_ERR(m->sai);
	m->status = devm_ioremap(dev, m->shm_phys, PAGE_SIZE);
	if (!m->status)
		return -ENOMEM;
	m->bus = devm_clk_get(dev, "bus");
	if (IS_ERR(m->bus))
		return dev_err_probe(dev, PTR_ERR(m->bus), "bus clock\n");
	ret = clk_prepare_enable(m->bus);
	if (ret)
		return ret;

	lm33_reset(m, "probe");

	m->misc.minor = MISC_DYNAMIC_MINOR;
	m->misc.name = "linht-m33";
	m->misc.fops = &lm33_fops;
	m->misc.parent = dev;
	ret = misc_register(&m->misc);
	if (ret) {
		clk_disable_unprepare(m->bus);
		return ret;
	}
	m->last_frames = lm33_frames(m);
	m->last_change = jiffies;
	schedule_delayed_work(&m->watch, msecs_to_jiffies(WATCH_MS));
	dev_info(dev, "SAI1 held for the M33, region %pa size %pa as /dev/linht-m33\n",
		 &m->shm_phys, &m->shm_size);
	return 0;
}

static int lm33_remove(struct platform_device *pdev)
{
	struct lm33 *m = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&m->watch);
	misc_deregister(&m->misc);
	lm33_reset(m, "remove");
	clk_disable_unprepare(m->bus);
	return 0;
}

/* No match table: the driver binds only through driver_override. */
static struct platform_driver lm33_driver = {
	.probe = lm33_probe,
	.remove = lm33_remove,
	.driver = {
		.name = "linht-m33",
		.dev_groups = lm33_groups,
	},
};
module_platform_driver(lm33_driver);

MODULE_DESCRIPTION("SAI1 of LinHT held for the Cortex-M33, shared region and stall watch");
MODULE_LICENSE("GPL");
