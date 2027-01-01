#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu
tmp=$(mktemp -d)
trap 'rm -f "$tmp"/*-client-protocol.h "$tmp"/*-protocol.c && rmdir "$tmp"' EXIT
protocols=$(pkg-config --variable=pkgdatadir wayland-protocols)
for name in xdg-shell presentation-time; do
    xml="$protocols/stable/$name/$name.xml"
    wayland-scanner client-header "$xml" "$tmp/$name-client-protocol.h"
    wayland-scanner private-code "$xml" "$tmp/$name-protocol.c"
done
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I"$tmp" $(pkg-config --cflags vulkan wayland-client) \
    vulkan-wayland.c "$tmp"/*-protocol.c -o vulkan-wayland $(pkg-config --libs vulkan wayland-client)
