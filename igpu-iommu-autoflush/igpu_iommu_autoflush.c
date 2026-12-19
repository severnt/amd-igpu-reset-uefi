// SPDX-License-Identifier: GPL-2.0
/*
 * Workaround for AMD Granite Ridge iGPU (1002:13c0) passthrough: after a VM stop/start the
 * hardware reports IO_PAGE_FAULTs for addresses that are correctly mapped, until the cached
 * translations are flushed. When the iGPU faults while a VM owns it, flush them.
 *
 * No mappings are changed. Idle unless the iGPU faults.
 */
#include <linux/iommu.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/spinlock.h>
#include <linux/tracepoint.h>
#include <linux/workqueue.h>
#include <trace/events/iommu.h>

#define FLUSH_DELAY	msecs_to_jiffies(200)	/* after the first fault */
#define FLUSH_INTERVAL	msecs_to_jiffies(1000)	/* at most one flush per second */
#define SWITCH_QUIET	msecs_to_jiffies(2000)	/* no flush this soon after a domain switch */
#define MAX_FLUSHES	60			/* per domain switch, in case flushing does not help */

static void autoflush_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(autoflush_work, autoflush_fn);

/*
 * Held across a flush. The domain switch probe takes it too, so a switch, and with it the
 * freeing of the old domain, waits for a running flush.
 */
static DEFINE_SPINLOCK(flush_lock);
static unsigned long last_switch, last_flush;
static unsigned int flushes;

static bool is_igpu(struct device *dev)
{
	return dev_is_pci(dev) && to_pci_dev(dev)->vendor == PCI_VENDOR_ID_ATI &&
	       to_pci_dev(dev)->device == 0x13c0;
}

/* Runs for every IOMMU fault, before the kernel's log rate limit. Must not sleep. */
static void fault_probe(void *data, struct device *dev, unsigned long iova, int flags)
{
	if (is_igpu(dev) && READ_ONCE(flushes) < MAX_FLUSHES)
		schedule_delayed_work(&autoflush_work, FLUSH_DELAY);
}

/*
 * Runs after the hardware was switched to another domain, just before the group's domain
 * pointer is updated and well before the old domain is freed. SWITCH_QUIET covers that gap.
 */
static void switch_probe(void *data, struct device *dev)
{
	if (!is_igpu(dev))
		return;

	spin_lock(&flush_lock);
	last_switch = jiffies;
	WRITE_ONCE(flushes, 0);
	spin_unlock(&flush_lock);
}

static void autoflush_fn(struct work_struct *work)
{
	struct pci_dev *pdev = pci_get_device(PCI_VENDOR_ID_ATI, 0x13c0, NULL);
	struct iommu_domain *domain;
	unsigned int n = 0;
	bool again = false;

	if (!pdev)
		return;

	spin_lock(&flush_lock);
	if (time_before(jiffies, last_switch + SWITCH_QUIET) ||
	    time_before(jiffies, last_flush + FLUSH_INTERVAL)) {
		again = true;
	} else if (flushes < MAX_FLUSHES) {
		domain = iommu_get_domain_for_dev(&pdev->dev);
		/* UNMANAGED: owned by VFIO, not by the host */
		if (domain && domain->type == IOMMU_DOMAIN_UNMANAGED) {
			iommu_flush_iotlb_all(domain);
			last_flush = jiffies;
			n = flushes + 1;
			WRITE_ONCE(flushes, n);
		}
	}
	spin_unlock(&flush_lock);

	if (n)
		pci_info(pdev, "igpu_iommu_autoflush: faults seen, flushed (%u)\n", n);
	if (n == MAX_FLUSHES)
		pci_warn(pdev, "igpu_iommu_autoflush: flushing does not help, stopped until the next VM start\n");
	if (again)
		schedule_delayed_work(&autoflush_work, FLUSH_DELAY);

	pci_dev_put(pdev);
}

static int __init autoflush_init(void)
{
	int ret;

	last_switch = jiffies;
	last_flush = jiffies - FLUSH_INTERVAL;

	/* The switch probe first: it is what makes flushing safe. */
	ret = register_trace_attach_device_to_domain(switch_probe, NULL);
	if (ret)
		return ret;

	ret = register_trace_io_page_fault(fault_probe, NULL);
	if (ret) {
		unregister_trace_attach_device_to_domain(switch_probe, NULL);
		tracepoint_synchronize_unregister();
		return ret;
	}

	pr_info("igpu_iommu_autoflush: watching for iGPU faults\n");
	return 0;
}

static void __exit autoflush_exit(void)
{
	unregister_trace_io_page_fault(fault_probe, NULL);
	tracepoint_synchronize_unregister();
	cancel_delayed_work_sync(&autoflush_work);
	unregister_trace_attach_device_to_domain(switch_probe, NULL);
	tracepoint_synchronize_unregister();
}

module_init(autoflush_init);
module_exit(autoflush_exit);
MODULE_DESCRIPTION("Flush stale IOMMU translations when a passed-through AMD iGPU faults");
MODULE_LICENSE("GPL");
MODULE_VERSION("1.0");
