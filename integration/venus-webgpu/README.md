# WSX browser Vulkan interoperability

Community releases use the distribution's installed Mesa and Venus ICD.
The browser launcher follows the active desktop session and preserves
explicit Vulkan loader settings. Without a loader override it selects the
system virtio ICD when present. No Mesa version comparison or separate
browser driver is required. Confined browsers use their package graphics
provider. The launcher does not replace compositor components.

The browser adapter preserves user-owned desktop entries, enables the
Firefox WebGPU default on supported Arch desktops and keeps the Chromium
interop feature for compatible native launches. Omarchy keeps its native
Chrome launcher. During upgrades WSX retires its old driver selectors
without deleting the distribution's driver or an unrelated user setting.
Restart the entire browser process before checking the loaded library.

## Historical driver experiments

The following notes document earlier driver experiments for source
correspondence. Community builds do not stage this ICD. Use only the
distribution's stack for performance measurements and acceptance.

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

The adapted ICD enables small upload reuse for any application when the
SectionFS Host advertises its submit acknowledgement capability. The cache's
device, allocation and completion eligibility checks still apply. Set
`WSX_VENUS_SMALL_UPLOAD_REUSE=0` before launch to opt out independently of
merged acknowledgements. Setting it to `1` preserves explicit opt-in on
other Venus paths.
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

The virtgpu renderer enables imported GEM handle retention by default when
the WSX SectionFS submit acknowledgement capability is available. Set
`WSX_VENUS_DMA_BUF_REUSE=0` to opt out. The renderer
keeps up to four idle, non-mappable imported image blobs of at most 16 MiB
each. PRIME still resolves the incoming fd and the renderer validates the
resource and mapping properties on every import. The Vulkan image, its
memory import and its external synchronization follow their usual lifetime.
Device shutdown and renderer shutdown close retained handles.

Set `WSX_VENUS_DMA_BUF_REUSE_STATS=1` to report idle-cache hits and
retentions when the cache is drained.

## Experimental SectionFS submit acknowledgement

The adapted ICD defaults to merged acknowledgements for all applications
when the SectionFS Host advertises the extension in the Venus capset. The
combined packet still requires a native queue fence. The Host submits the
real Vulkan fence before publishing the virtqueue sequence. Older Hosts and
unsupported submissions keep the original separate packets. Set
`WSX_VENUS_MERGE_SUBMIT_ACK=0` before launch to opt out.

## Graphics acceptance

### Main driver acceptance

Use the [Khronos Vulkan CTS](https://github.com/KhronosGroup/VK-GL-CTS/blob/main/external/vulkancts/README.md)
as the primary driver acceptance suite. Run the full official
`vk-default.txt` must-pass list from the same release as the CTS binary
for the target Vulkan version. Select the distribution’s Venus ICD and confirm its
physical device and driver in the CTS information results before
interpreting the outcome. Record the CTS source revision, Windows GPU
and driver, WSL kernel, Guest ICD build and paired Host build. Preserve
the full QPA and console log. Use the upstream verification tools for a
conformance submission.

```sh
integration/venus-webgpu/run-vulkan-cts.sh \
  /path/to/deqp-vk /path/to/cts/resources /usr/share/vulkan/icd.d/virtio_icd.json \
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
where the canvas permits it. The solid-color tests should be green.
The indirect mesh tile should show a small red triangle over a larger
green triangle on blue. The red triangle moves right in the second frame.
Use `?case=Indirect%20mesh&featureLevel=core` to isolate this case.
It uses compute-generated draw arguments, a nonzero first vertex, a
zero-instance draw, depth testing and an R32Uint visibility texture.
The test samples four object IDs and four resolved canvas colors per frame
to detect missing geometry, stale frames and channel swaps. It uses local
geometry and does not test network delivery or a site's model parser.
The presentation-only case deliberately has no readback. A lost GPU device
can affect later cases in the same browser process. Reproduce individual
cases with `?case=RGBA8%20presentation%20only` and a fresh browser process
to distinguish an independent failure from a cascade.

For an automated run, launch the installed Firefox from the admitted desktop
user's graphical environment. Use `--firefox` to select the distribution's
executable when its path differs. The runner serves the local page on an
ephemeral loopback port and starts a new instance with a temporary profile.
The temporary profile routes background HTTP and HTTPS requests to an
unused loopback proxy. It leaves graphics preferences and the user's
normal profile alone.

```sh
python3 -I integration/venus-webgpu/firefox-regression.py
python3 -I integration/venus-webgpu/firefox-regression.py --level compatibility
```

Keep the JSON result and check the exit status for each run. Both runs
require the complete case list, no unhandled errors and correct pixel values
for each readback. The compatibility level can skip the two core view cases.
BGRA8 storage may be unavailable when the adapter lacks that optional feature.
Verify native presentation separately.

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
