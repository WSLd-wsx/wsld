// SPDX-License-Identifier: GPL-2.0
/* Offline PCI fixture. Delay the final bridge reference independently of
 * bus removal to exercise interleaved owner lifetimes without a live GPU. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>

typedef unsigned int u32;
struct completion { bool done; };
struct device { struct device *parent; };
struct pci_sysdata { int domain, node; };
struct pci_dev { struct device dev; int vendor, device; };
struct pci_bus { int number; struct pci_dev gpu; };
struct pci_ops {
	int (*read)(struct pci_bus *, unsigned, int, int, u32 *);
	int (*write)(struct pci_bus *, unsigned, int, int, u32);
};
struct pci_host_bridge {
	struct device dev;
	struct pci_sysdata *sysdata;
	struct pci_ops *ops;
	int busnr;
	struct pci_bus *bus;
	struct pci_bus root;
	void *release_data;
	void (*release)(struct pci_host_bridge *);
};

#define VIRTIO_ID_GPU 16
#define PCI_VENDOR_ID_REDHAT_QUMRANET 0x1af4
#define PCI_CFG_SPACE_SIZE 256
#define PCI_VENDOR_ID 0
#define PCI_CLASS_REVISION 8
#define PCI_SUBSYSTEM_VENDOR_ID 44
#define PCI_CLASS_DISPLAY_OTHER 0x0380
#define PCIBIOS_DEVICE_NOT_FOUND 1
#define PCIBIOS_BAD_REGISTER_NUMBER 2
#define PCIBIOS_SUCCESSFUL 0
#define NUMA_NO_NODE -1
#define ERR_PTR(n) ((void *)(long)(n))
#define DECLARE_BITMAP(name, size) bool name[size]
#define clear_bit(i, map) (map[i] = false)
#define test_and_set_bit(i, map) (map[i] ? true : (map[i] = true, false))
#define init_completion(c) ((c)->done = false)
#define complete_all(c) ((c)->done = true)
#define completion_done(c) ((c)->done)
#define pci_lock_rescan_remove() ((void)0)
#define pci_unlock_rescan_remove() ((void)0)
#define pci_find_bus(domain, bus) ((domain) == occupied && (bus) == 255)
#define pci_alloc_host_bridge(n) (oom ? NULL : calloc(1, sizeof(struct pci_host_bridge)))
#define pci_get_slot(bus, fn) (&(bus)->gpu)
#define device_set_driver_override(dev, name) 0
#define pci_bus_add_device(gpu) ((void)0)
#define pci_stop_root_bus(bus) ((void)0)
#define pci_remove_root_bus(bus) ((void)0)
#define pci_dev_put(gpu) ((void)0)

static int occupied, scan_error;
static bool oom;
static void pci_set_host_bridge_release(struct pci_host_bridge *b,
		void (*release)(struct pci_host_bridge *), void *data)
{
	b->release = release;
	b->release_data = data;
}

static int pci_scan_root_bus_bridge(struct pci_host_bridge *b)
{
	b->bus = &b->root;
	b->root.gpu.vendor = PCI_VENDOR_ID_REDHAT_QUMRANET;
	b->root.gpu.device = 0x1050;
	return scan_error;
}

static struct pci_host_bridge *pending[16];
static void pci_free_host_bridge(struct pci_host_bridge *b)
{
	unsigned i = b->sysdata->domain - 0xfff0;
	assert(i < 16 && !pending[i]);
	pending[i] = b;
}

static void release_slot(unsigned i)
{
	struct pci_host_bridge *b = pending[i];
	assert(b);
	b->release(b);
	free(b);
	pending[i] = NULL;
}

#include "../kernel-modules/sectionfs/provider/identity.c"

int main(void)
{
	struct device carrier[2] = {0};
	struct wsx_identity a = {0}, b = {0}, next = {0}, failed = {0};

	assert(wsx_identity_open(&a, carrier, WSX_PCI_SLOTS) == ERR_PTR(-EINVAL));
	occupied = 0xfff0;
	assert(wsx_identity_open(&a, carrier, 0) == ERR_PTR(-EBUSY));
	occupied = 0;
	oom = true;
	assert(wsx_identity_open(&a, carrier, 0) == ERR_PTR(-ENOMEM));
	oom = false;
	struct device *first = wsx_identity_open(&a, carrier, 0);
	assert(a.gpu && first == &a.gpu->dev && a.sysdata.domain == 0xfff0);
	assert(wsx_identity_open(&b, carrier + 1, 0) == ERR_PTR(-EBUSY));
	struct device *second = wsx_identity_open(&b, carrier + 1, 1);
	assert(b.gpu && second == &b.gpu->dev && b.sysdata.domain == 0xfff1);
	assert(first != second && b.bridge->dev.parent == carrier + 1);
	wsx_identity_retire(&a);
	wsx_identity_retire(&a);
	assert(!wsx_identity_released(&a) && !wsx_identity_released(&b));
	assert(wsx_identity_open(&next, carrier, 0) == ERR_PTR(-EBUSY));
	release_slot(0);
	assert(wsx_identity_released(&a) && !wsx_identity_released(&b));
	assert(wsx_identity_open(&a, carrier, 0) == ERR_PTR(-EBUSY));
	scan_error = -EIO;
	assert(wsx_identity_open(&failed, carrier, 0) == ERR_PTR(-EIO));
	scan_error = 0;
	wsx_identity_retire(&failed);
	assert(wsx_identity_open(&next, carrier, 0) == ERR_PTR(-EBUSY));
	release_slot(0);
	assert(wsx_identity_released(&failed));
	first = wsx_identity_open(&next, carrier, 0);
	assert(next.gpu && first == &next.gpu->dev);
	wsx_identity_retire(&b);
	wsx_identity_retire(&next);
	release_slot(0);
	assert(wsx_identity_released(&next) && !wsx_identity_released(&b));
	release_slot(1);
	assert(wsx_identity_released(&b));
}
