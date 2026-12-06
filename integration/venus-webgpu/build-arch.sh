#!/usr/bin/env bash
# Build the distro-matched ICD in the Arch build container.
set -euo pipefail
pacman -Syu --noconfirm --needed archlinux-keyring curl git meson ninja \
  python-mako python-pyaml python-packaging libdrm \
  wayland wayland-protocols glslang \
  spirv-tools lua libelf expat
work=$(mktemp -d)
curl -fsSL --retry 3 https://archive.mesa3d.org/mesa-26.3.1.tar.xz -o "$work/mesa-26.3.1.tar.xz"
python /recipe/build.py "$work/mesa-26.3.1.tar.xz" "$work/build" --jobs "$(nproc)"
pacman -Q > "$work/build/prefix/arch-build-packages.txt"
mv "$work/build/prefix" /output/venus-linux-x64
