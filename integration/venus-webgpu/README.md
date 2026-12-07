# WSX browser Vulkan interoperability

Community packages provide a side-by-side x86-64 Linux Mesa Venus ICD. The
WSX desktop stages it for the session user when the negotiated graphics path
supports modifier ABI 2 and the guest can load the packaged library. Guest
discovery does not use the distribution name. The default Mesa and the
original rootfs image remain available. Guests that lack the matching
userspace ABI continue to use their existing graphics stack.

WSX adapts the existing **Google Chrome** and **Chromium** desktop entries
for installed browsers. They use the side-by-side Venus
ICD in the admitted desktop session and add the WebGPU interop feature for
browser versions 158 and newer. The Omarchy wrapper integration retains
the user's other flags and replaces the GLES compatibility selection for
that launch. Omarchy's original Chrome entry invokes a standalone launcher
compatible with its browser hotkey and Web App command. Omarchy's
prewarm service skips the launcher, so Chrome starts with the adapted
environment when the user opens it. Elsewhere, browsers with an explicit backend in their user
flags and browsers with interop explicitly disabled launch normally.
An already running browser must fully exit before it can load the new
runtime. Snap and Flatpak require separate integration.

The [Mesa release archive](https://archive.mesa3d.org/mesa-26.3.1.tar.xz)
and [Venus protocol sources](https://gitlab.freedesktop.org/virgl/venus-protocol/-/tree/ca19b6358d7cc491bc3e4de76f04c6700876a8fa)
are fixed build inputs. The package retains the Mesa notices, file hashes,
patch identity and Arch build package inventory. The patch normalizes the
tested shared image descriptors before forwarding them to the Host and
preserves the Host's dedicated image import checks.

The browser requires the process-scoped interop flag because
[Chromium GPU rule 186](https://chromium.googlesource.com/chromium/src/+/refs/heads/main/gpu/config/software_rendering_list.json)
does not admit this virtual adapter by default. The initial end-to-end
qualification covers native Chrome on Omarchy 4.6 with ABI 2.

## Graphics acceptance

Run the [WebGPU CTS](https://gpuweb.github.io/cts/) with hardware acceleration
in Chrome, Chromium and Firefox. Record the browser version, backend, guest
ICD build, Host build, Windows GPU and driver for each run. Use the
[Khronos Vulkan CTS](https://github.com/KhronosGroup/VK-GL-CTS) for Vulkan
conformance and use vkmark, vkcube and glmark2 for native graphics smoke tests.

Serve this directory on guest loopback with
`python3 -m http.server 8765 --bind 127.0.0.1`. Open
`http://127.0.0.1:8765/canvas-regression.html` with the original browser
launcher. This exercises the compatibility adapter by default. Use
`?featureLevel=core` for the core adapter. Each case reports pixel readback
where the canvas permits it. Verify that the visible canvas tiles are green.
The presentation-only case deliberately has no readback. A lost GPU device
can affect later cases in the same browser process. Reproduce individual
cases with `?case=RGBA8%20presentation%20only` and a fresh browser process
to distinguish an independent failure from a cascade.

Also run the built-in demo at
[Stem Visualizer](https://jewgah.github.io/stem-visualizer/) and observe moving
particles while it plays. This exercises a real WebGPU canvas with
premultiplied alpha and a shared image imported for browser composition.

Compile the external-image query from the repository root on Linux.

```sh
cc -std=c11 -Wall -Wextra -Werror \
  -I integration/graphics-opaque-probe/venus-protocol \
  integration/venus-webgpu/query-external-images.c -ldl -o query-external-images
./query-external-images
```

Run it in the guest with the intended Vulkan loader and ICD environment.
The TSV records image format, usage profile, handle type, tiling,
DRM modifier, plane count and Vulkan capabilities. The semaphore rows
record opaque and synchronization FD support. A successful image query
with zero external features provides no sharing capability. To qualify
a combination, verify its export, import, synchronization and visible
presentation on the target renderer. Repeat on each supported GPU family.
[External image format query](https://docs.vulkan.org/refpages/latest/refpages/source/VkPhysicalDeviceExternalImageFormatInfo.html)
