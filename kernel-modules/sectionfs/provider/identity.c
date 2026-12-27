// SPDX-License-Identifier: GPL-2.0
/* One software PCI function for the SectionFS virtio GPU. DRM uses this
 * function as its identity, as with the HDV carrier. All DMA, queues and
 * interrupts remain on the virtio-msg platform child. */
#include <linux/pci.h>
#include <linux/virtio_ids.h>
#include "identity.h"

static struct pci_host_bridge *bridge;
static struct pci_dev *gpu;
static DECLARE_COMPLETION(released);
static bool allocated;
static struct pci_sysdata sysdata = { .domain = 0xfff0, .node = NUMA_NO_NODE };

#define WSX_GPU_ID (0x1040 + VIRTIO_ID_GPU)
static const u32 config[PCI_CFG_SPACE_SIZE / 4] = {
	[PCI_VENDOR_ID / 4] = (WSX_GPU_ID << 16) | PCI_VENDOR_ID_REDHAT_QUMRANET,
	[PCI_CLASS_REVISION / 4] = (PCI_CLASS_DISPLAY_OTHER << 16) | 1,
	[PCI_SUBSYSTEM_VENDOR_ID / 4] = (VIRTIO_ID_GPU << 16) | PCI_VENDOR_ID_REDHAT_QUMRANET,
};

static int read_config(struct pci_bus *bus, unsigned int fn, int pos, int size, u32 *value)
{
	*value = ~0U;
	if (fn || bus->number)
		return PCIBIOS_DEVICE_NOT_FOUND;
	if (pos < 0 || pos >= PCI_CFG_SPACE_SIZE ||
	    (size != 1 && size != 2 && size != 4) || pos % size)
		return PCIBIOS_BAD_REGISTER_NUMBER;
	*value = (config[pos / 4] >> ((pos % 4) * 8)) & (~0U >> (32 - size * 8));
	return PCIBIOS_SUCCESSFUL;
}

/* No BARs, writable command bits, bus mastering or physical config cycles. */
static int write_config(struct pci_bus *bus, unsigned int fn, int pos, int size, u32 value)
{
	u32 ignored;

	return read_config(bus, fn, pos, size, &ignored);
}

static struct pci_ops ops = { .read = read_config, .write = write_config };

static void bridge_released(struct pci_host_bridge *host)
{
	complete_all(&released);
}

struct device *wsx_identity_open(struct device *carrier)
{
	int ret = -EBUSY;

	pci_lock_rescan_remove();
	for (int bus = 0; bus <= 255; bus++)
		if (pci_find_bus(sysdata.domain, bus))
			goto out;
	bridge = pci_alloc_host_bridge(0);
	if (!bridge) {
		ret = -ENOMEM;
		goto out;
	}
	allocated = true;
	pci_set_host_bridge_release(bridge, bridge_released, NULL);
	bridge->dev.parent = carrier;
	bridge->sysdata = &sysdata;
	bridge->ops = &ops;
	bridge->busnr = 0;
	ret = pci_scan_root_bus_bridge(bridge);
	if (ret) {
		pci_free_host_bridge(bridge);
		bridge = NULL;
		goto out;
	}
	gpu = pci_get_slot(bridge->bus, 0);
	if (!gpu || gpu->vendor != PCI_VENDOR_ID_REDHAT_QUMRANET || gpu->device != WSX_GPU_ID) {
		ret = -ENODEV;
		goto out;
	}
	/* Never let virtio-pci claim a device served by virtio-msg. */
	ret = device_set_driver_override(&gpu->dev, "wsx-sectionfs-identity");
	if (!ret)
		pci_bus_add_device(gpu);
out:
	pci_unlock_rescan_remove();
	return ret ? ERR_PTR(ret) : &gpu->dev;
}

void wsx_identity_retire(void)
{
	if (!bridge)
		return;
	pci_lock_rescan_remove();
	pci_stop_root_bus(bridge->bus);
	pci_remove_root_bus(bridge->bus);
	pci_dev_put(gpu);
	gpu = NULL;
	pci_free_host_bridge(bridge);
	bridge = NULL;
	pci_unlock_rescan_remove();
}

bool wsx_identity_released(void)
{
	return !allocated || completion_done(&released);
}
