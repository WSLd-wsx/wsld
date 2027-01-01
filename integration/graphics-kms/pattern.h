// SPDX-License-Identifier: MIT
#ifndef WSX_PROBE_PATTERN_H
#define WSX_PROBE_PATTERN_H
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// The host observer may sample only during a dedicated test pattern.
// The caller binds the optional path to the session identity.
static inline int hold_pattern(unsigned phase)
{
    const char *marker = getenv("WSX_PATTERN_MARKER");
    if (!marker) {
        usleep(850000);
        return 0;
    }
    if (!*marker || phase > 6) return -1;
    int fd = open(marker, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    const char value = '0' + phase;
    int ok = write(fd, &value, 1) == 1;
    if (close(fd)) ok = 0;
    if (ok) usleep(1400000);
    return unlink(marker) || !ok ? -1 : 0;
}

// Non-symmetric 3x3 pattern. A stale frame, channel swap, or vertical flip
// changes several samples even if the client is scaled by the host.
static inline uint32_t pattern(unsigned phase, unsigned x, unsigned y,
                               unsigned width, unsigned height)
{
    static const uint32_t colors[] = {
        0xffe02040, 0xff20e060, 0xff2040e0,
        0xffe0c020, 0xffe020c0, 0xff20c0e0,
        0xff303030, 0xff909090, 0xffe0e0e0,
    };
    return colors[(phase + 3 * (y * 3 / height) + x * 3 / width) % 9];
}

/* Two C8 views of a single allocation. The second needs one damaged tile
 * repaired to complete phase 2 with the phase 1 palette. */
static inline void fill_index_views(uint8_t *pixels, unsigned pitch, unsigned w, unsigned h)
{
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            unsigned index = (y * 3 / h) * 3 + x * 3 / w;
            pixels[(size_t)y * pitch + x] = index;
            pixels[(size_t)(y + h) * pitch + x] = index ? (index + 1) % 9 : 0;
        }
}

static inline unsigned index_tile_extent(unsigned dimension)
{
    return (dimension + 2) / 3;
}

static inline void repair_index_view(uint8_t *pixels, unsigned pitch, unsigned w, unsigned h)
{
    for (unsigned y = 0; y < index_tile_extent(h); ++y)
        memset(pixels + (size_t)(y + h) * pitch, 1, index_tile_extent(w));
}
#endif
