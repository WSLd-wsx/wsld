// SPDX-License-Identifier: GPL-2.0
/* One software PCI function for the SectionFS virtio GPU. DRM uses this
 * function as its identity, as with the HDV carrier. All DMA, queues and
 * interrupts remain on the virtio-msg platform child. */
#include <linux/pci.h>
#include <linux/virtio_ids.h>
#include "identity.h"

/* A removed bus disappears from pci_find_bus before its last DRM
 * reference is necessarily gone. Reserve its domain through release. */
static DECLARE_BITMAP(reserved_slots, WSX_PCI_SLOTS);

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
	struct wsx_identity *id = host->release_data;

	clear_bit(id->sysdata.domain - WSX_PCI_DOMAIN_BASE, reserved_slots);
	complete_all(&id->released);
}

struct device *wsx_identity_open(struct wsx_identity *id, struct device *carrier,
				 unsigned int slot)
{
	struct pci_host_bridge *bridge;
	struct pci_dev *gpu;
	int ret = -EBUSY;

	if (slot >= WSX_PCI_SLOTS)
		return ERR_PTR(-EINVAL);
	pci_lock_rescan_remove();
	if (id->allocated || test_and_set_bit(slot, reserved_slots))
		goto out;
	id->sysdata.domain = WSX_PCI_DOMAIN_BASE + slot;
	id->sysdata.node = NUMA_NO_NODE;
	for (int bus = 0; bus <= 255; bus++)
		if (pci_find_bus(id->sysdata.domain, bus))
			goto unreserve;
	bridge = pci_alloc_host_bridge(0);
	if (!bridge) {
		ret = -ENOMEM;
		goto unreserve;
	}
	init_completion(&id->released);
	id->allocated = true;
	pci_set_host_bridge_release(bridge, bridge_released, id);
	bridge->dev.parent = carrier;
	bridge->sysdata = &id->sysdata;
	bridge->ops = &ops;
	bridge->busnr = 0;
	ret = pci_scan_root_bus_bridge(bridge);
	if (ret) {
		pci_free_host_bridge(bridge);
		goto out;
	}
	id->bridge = bridge;
	gpu = pci_get_slot(bridge->bus, 0);
	id->gpu = gpu;
	if (!gpu || gpu->vendor != PCI_VENDOR_ID_REDHAT_QUMRANET || gpu->device != WSX_GPU_ID) {
		ret = -ENODEV;
		goto out;
	}
	/* Never let virtio-pci claim a device served by virtio-msg. */
	ret = device_set_driver_override(&gpu->dev, "wsx-sectionfs-identity");
	if (!ret)
		pci_bus_add_device(gpu);
	goto out;
unreserve:
	clear_bit(slot, reserved_slots);
out:
	pci_unlock_rescan_remove();
	return ret ? ERR_PTR(ret) : &id->gpu->dev;
}

void wsx_identity_retire(struct wsx_identity *id)
{
	if (!id->bridge)
		return;
	pci_lock_rescan_remove();
	pci_stop_root_bus(id->bridge->bus);
	pci_remove_root_bus(id->bridge->bus);
	pci_dev_put(id->gpu);
	id->gpu = NULL;
	pci_free_host_bridge(id->bridge);
	id->bridge = NULL;
	pci_unlock_rescan_remove();
}

bool wsx_identity_released(struct wsx_identity *id)
{
	return !id->allocated || completion_done(&id->released);
}
