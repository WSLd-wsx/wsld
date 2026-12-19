# WSX browser Vulkan interoperability

Community packages provide a side-by-side x86-64 Linux Mesa Venus ICD. The
WSX desktop stages it for the session user when the negotiated graphics path
supports modifier ABI 2 and the guest can load the packaged library. Guest
discovery does not use the distribution name. The default Mesa and the
original rootfs image remain available. Guests that lack the matching
userspace ABI continue to use their existing graphics stack.

WSX discovers **Google Chrome**, **Chromium**, and **Firefox** entries
in system XDG application directories. User-level overrides keep each original
desktop ID, command arguments, URL field codes, and supported actions. Existing
user-managed entries are preserved. The user manager watches the standard
system and Snap application directories so that browsers can be installed
after the desktop starts.

The launch wrapper checks the active WSX Wayland session before selecting
the side-by-side Venus ICD. Chrome and Chromium require version 158 or newer
and receive the Chromium interop feature. An explicit WebGPU backend, a
different Ozone platform, or an explicit interop disable keeps the original
launch behavior. Native Firefox uses Zink and Venus with its own WebGPU
configuration.

On Omarchy with the 26.3.2 ICD, Chrome keeps the package's desktop entry and
launcher. WSX configures the browser's native flags file and publishes the
validated ICD and GPU defaults in the desktop user's systemd environment.
Chrome must fully exit before it can load a newly selected driver. Chromium
and Firefox Snaps use their respective common data directories.

Firefox Snap uses the WSX path when its `gpu-2604` plug is connected to
`mesa-2604` and that provider is version 26.2.4 or newer. Ubuntu 26.10
was verified from the GNOME application entry with Mozilla Firefox 161.0.1
from `latest/stable` and Canonical Mesa 26.2.4 from `latest/beta`.
The Firefox core24 Snap's Mesa 25.2.8 and the core26 provider's Mesa 26.0.3
both reported `VK_ERROR_MEMORY_MAP_FAILED` during startup. Older provider
and Flatpak launches retain their package defaults.

Ubuntu 26.10's native Firefox passed with Mesa 26.2.4. Native Firefox on
Ubuntu 26.04.1 with Mesa 26.0.8 still reports
`VK_ERROR_MEMORY_MAP_FAILED` with the same WSX ICD. Validate the guest's
Zink runtime with the browser checks below when qualifying another image.

The [Mesa release archive](https://archive.mesa3d.org/mesa-26.3.2.tar.xz)
and [Venus protocol sources](https://gitlab.freedesktop.org/virgl/venus-protocol/-/tree/ca19b6358d7cc491bc3e4de76f04c6700876a8fa)
are fixed build inputs. The package retains the Mesa notices, file hashes,
patch identity and Arch build package inventory. The ICD keeps the Wayland
1.22 client ABI available to older confined runtimes and uses optional
registry fixes when the browser supplies those symbols. The patch normalizes
the tested shared image descriptors before forwarding them to the Host and
preserves the Host's dedicated image import checks.

The browser requires the process-scoped interop flag because
[Chromium GPU rule 186](https://chromium.googlesource.com/chromium/src/+/refs/heads/main/gpu/config/software_rendering_list.json)
does not admit this virtual adapter by default. The initial end-to-end
qualification covers native Chrome on Omarchy 4.6 with ABI 2.

## Experimental explicit-sync fence export

Set `WSX_VENUS_ASYNC_SYNC_FILE_EXPORT=1` for a tested application that passes
pending native fences to an explicit-sync consumer. The ICD returns a pending
`sync_file` when the SectionFS kernel verifies that it belongs to one native
submit on the same GPU device. Use this setting on the process that owns the
explicit Wayland acquire and release protocol.

Vulkan WSI present workers and exports without a verified SectionFS identity
use the synchronous path. Validate the compositor's acquire, presentation and
release events alongside the visible browser regression output.

## Small upload reuse

WSX enables small upload reuse for Chrome and Chromium launches that use the
adapted ICD. Set `WSX_VENUS_SMALL_UPLOAD_REUSE=0` before launch to opt out.
Other applications can opt in by setting it to `1` before loading the ICD.
Fully restart the application after changing the option. For diagnostics,
`WSX_VENUS_SMALL_UPLOAD_REUSE_STATS=1` prints the hit and retention counts
when an enabled Vulkan device is destroyed.

The cache retains up to four existing mappings per single-queue device.
It admits private transfer-only buffers backed by plain allocations up to one
4 KiB SectionFS page. The buffer must use the entire allocation at offset zero
and must support its memory type without requiring a dedicated allocation.
The memory must be host-visible, coherent and cached, and may also be
device-local. Reuse matches the allocation size and memory type. The
transfer-source buffer must have been destroyed after a copy, and an observed
renderer fence must cover all submissions through the current queue serial.
If no matching slot has an observed completion, the driver can query one
independent sync_file tied to the original submission. Pending fences and
errors use the normal allocation path. Device destruction releases the
retained allocations, mappings and completion references.

## Experimental DMA-BUF import retention

Set `WSX_VENUS_DMA_BUF_REUSE=1` before launching an application to enable
retention of imported GEM handles. The Omarchy desktop profile enables this together with asynchronous fence
export and SectionFS dependency admission. The virtgpu renderer
keeps up to four idle, non-mappable imported image blobs of at most 16 MiB
each. PRIME still resolves the incoming fd and the renderer validates the
resource and mapping properties on every import. The Vulkan image, its
memory import and its external synchronization follow their usual lifetime.
Device shutdown and renderer shutdown close retained handles.

Set `WSX_VENUS_DMA_BUF_REUSE_STATS=1` to report idle-cache hits and
retentions when the cache is drained.

## Experimental SectionFS submit acknowledgement

Set `WSX_VENUS_MERGE_SUBMIT_ACK=1` before launching the application. The
combined packet is used only when the SectionFS Host also advertises the
extension in the Venus capset and the submission uses a native queue fence.
The Host submits the real Vulkan fence before publishing the virtqueue
sequence. Old Hosts and unsupported submission paths keep the original
separate packets. WSX defaults the switch to on for Chrome and Chromium launches
using the adapted ICD. Set it to `0` before launch to opt out. Other launch
paths require an explicit opt-in.

## Graphics acceptance

### Main driver acceptance

Use the [Khronos Vulkan CTS](https://github.com/KhronosGroup/VK-GL-CTS/blob/main/external/vulkancts/README.md)
as the primary driver acceptance suite. Run the full official
`vk-default.txt` must-pass list from the same release as the CTS binary
for the target Vulkan version. Select the WSX Guest ICD and confirm its
physical device and driver in the CTS information results before
interpreting the outcome. Record the CTS source revision, Windows GPU
and driver, WSL kernel, Guest ICD build and paired Host build. Preserve
the full QPA and console log. Use the upstream verification tools for a
conformance submission.

```sh
integration/venus-webgpu/run-vulkan-cts.sh \
  /path/to/deqp-vk /path/to/cts/resources /path/to/virtio_icd.json \
  /path/to/vulkancts/mustpass/main/vk-default.txt ./vulkan-cts-evidence
```

A subset is a diagnostic run. Record excluded cases and fractions
explicitly and retain their QPA results. Use vkmark, vkcube and glmark2
for shorter native smoke tests.

### Guest and Host interoperability

Exercise real image export and import through the paired renderer. Include
opaque memory and advertised DMA-BUF/modifier combinations, dedicated
allocation identity, semaphore wait and signal, and ownership transfer.
Verify shared pixels after the consumer samples the image. Check the actual
Windows client frame after first presentation and again after canvas resize
or compositor reload. Record capability query results separately from
allocations, submissions and visible presentation. Repeat on each supported
GPU family.

### Browser regressions

Keep a short hardware-accelerated WebGL 1 and WebGL 2 draw/readback check,
a real WebGPU canvas with alpha and resize, and the Stem Visualizer demo.
Run these across the supported browser launch paths. Record the browser
version and backend. Use the [WebGPU CTS](https://gpuweb.github.io/cts/) and
[WebGL CTS](https://registry.khronos.org/webgl/conformance-suites/) to
investigate browser conformance and regressions.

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
