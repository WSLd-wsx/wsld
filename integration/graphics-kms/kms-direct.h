// SPDX-License-Identifier: MIT
#ifndef WSX_KMS_DIRECT_H
#define WSX_KMS_DIRECT_H

#include <stdint.h>
#include <sys/types.h>
#include <xf86drmMode.h>

struct direct_display {
    int fd;
    uint32_t crtc, connector, uploads;
    drmModeModeInfo mode;
};

int direct_open(struct direct_display *display, const char *card, dev_t render);
int direct_present(struct direct_display *display, unsigned phase, int rgb30, uint32_t fb,
                   uint64_t modifier, int after_exit, int late_import, unsigned dropped_import);
int direct_import(struct direct_display *display, unsigned phase, int rgb30, int dma,
                   uint32_t pitch, uint64_t modifier, uint32_t *fb);
#endif
