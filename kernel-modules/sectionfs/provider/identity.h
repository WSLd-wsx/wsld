/* SPDX-License-Identifier: GPL-2.0 */
#pragma once
#include <linux/completion.h>
#include <linux/pci.h>

/* One zero-initialized, single-use identity per owner. Keep it alive until
 * retire has run and released reports the last bridge reference is gone.
 * Slot zero preserves the original fff0:00:00.0 desktop ABI. */
#define WSX_PCI_DOMAIN_BASE 0xfff0
#define WSX_PCI_SLOTS (0xffff - WSX_PCI_DOMAIN_BASE)

struct wsx_identity {
	struct pci_host_bridge *bridge;
	struct pci_dev *gpu;
	struct pci_sysdata sysdata;
	struct completion released;
	bool allocated;
};

struct device *wsx_identity_open(struct wsx_identity *id, struct device *carrier,
				 unsigned int slot);
void wsx_identity_retire(struct wsx_identity *id);
bool wsx_identity_released(struct wsx_identity *id);
