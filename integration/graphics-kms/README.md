# Desktop-independent DRM and GBM probes

Use an isolated WSX graphics session with an admitted primary node, the shipped
Mesa environment and no desktop. The runner must select its own session's node.
Never assume card numbering or acquire master from another seat.

## Automated two-stage run

Compile the six binaries below into one directory with their documented
names. Launch the runner from the admitted login session using the same
`WSX_DESKTOP_INSTANCE` and `WSX_DRM_CARD` for both stages. Start the Windows
pattern observer in advance. Use a new evidence directory for each run.
For cross-machine testing, compile all probes for a common CPU baseline
including any linked compiler runtime. For example, use `-march=x86-64`
with GCC or `-mcpu=baseline` with Zig on x86-64. An illegal instruction
can abort a probe before it prints the first DRM result.

```sh
# Before the display server starts. This stage can change the display mode.
python3 -I run-probes.py kms --isolated-inactive-card --bin-dir "$BIN" \
  --marker-directory "$MARKERS" > "$EVIDENCE/gpu-kms.json"
# After Xorg has started and the initial display fit has completed.
python3 -I run-probes.py x11 --bin-dir "$BIN" \
  --marker-directory "$MARKERS" > "$EVIDENCE/gpu-x11.json"
```

The runner checks the active session and device nodes before each probe.
It clears display variables for the first stage and derives the render
node from sysfs. Stop on any nonzero exit. Each successful stage emits one
JSON object with executable hashes, device identity and test output. Keep
both files with the original lifecycle receipts and `window-patterns.json`.
After a normal close, run `python3 scripts/check-graphics-runs.py --probes
DIRECTORY` from the repository root to check the two stages, the visible
patterns and the final resource retirement together. The optional release
matrix can be supplied to the same command.

For application coverage, keep the sibling `venus-webgpu` directory beside
`graphics-kms`. Add `--firefox /usr/bin/firefox-esr` (or the installed
absolute path) to the X11 stage. Allow time for two new browser profiles
after the visible WSI patterns. The runner checks both WebGPU feature levels,
including compute-generated indirect geometry, and stores their reports
in `gpu-x11.json` alongside the session identity and node numbers.
Add `--require-firefox` to the checker to require these reports. Verify with
the same revision of the page and Firefox runner. Their hashes and the
selected browser executable hash must stay constant across repetitions.
This tests application canvas output separately from native window samples.

Build on Linux with libdrm and libgbm development headers.

```sh
cc -std=c11 -Wall -Wextra -Werror $(pkg-config --cflags libdrm) dumb.c -o dumb
cc -std=c11 -Wall -Wextra -Werror $(pkg-config --cflags libdrm gbm) gbm-share.c -o gbm-share $(pkg-config --libs gbm)
./dumb "$WSX_DRM_CARD"
./gbm-share "$WSX_DRM_CARD" 7f57535800000001
```

The modifier above requires the paired EGL profile. Add `--layouts` to
the KMS stage and `--require-layouts` to the checker to record the plane
count and DMA-BUF import, export and dedicated allocation requirements
for each of the five Vulkan formats. The probe checks the advertised
modifier list and queries external memory support for the same image usage
as the readback tests. An unlisted modifier has zero planes. Run
`./vulkan-dmabuf "$WSX_RENDER_NODE" --layouts` for just the queries.
The checker also requires successful readbacks for every tested layout.
Capability queries do not enable linear transfers automatically.

For every format and extent, the Vulkan probe also transfers a separate
image with distinct test bytes across processes. The sender queues the
DMA-BUF and synchronization payload using SCM_RIGHTS, waits for the write
fence and destroys its Vulkan device. Only after successful sender exit
does the receiver initialize Vulkan and import the image for GPU readback.
Use `--require-vulkan-after-exit` to require exact byte comparisons in
every tested layout. Both process checks run automatically with the new
probes. Historical receipts without `after_exit=1` cannot satisfy these flags.

On Vulkan 1.3 devices with synchronization2, the separate processes use
`vkCmdPipelineBarrier2` and `vkQueueSubmit2` for external release, binary
semaphore signal, wait and acquire. The same-process exchange still uses
the original API. Require `--require-vulkan-ipc-sync2` or the matrix entry
`vulkan-ipc-sync2` for the cross-process path. All tested formats, sizes and
layouts must report the same API. The `ipc_sync_fds` count excludes the
same-process transfers and already-signalled payloads. A null count means
the receipt predates this distinction.

When the exact DMA-BUF modifier and format advertise both import and
export and include DMA-BUF in `exportFromImportedHandleTypes`, a second
Vulkan device imports the allocation after producer exit. It re-exports
the memory and destroys its image and memory before the final consumer
imports the new descriptor. Only the final consumer waits on the producer
semaphore and reads pixels. The intermediate device performs no queue work.
The receipt records `ipc_reexport=1` for this path and `ipc_reexport=0`
for direct import when the capability is absent. Add `vulkan-ipc-reexport`
to `required_probes` to require successful re-export and byte comparison
for every tested format, size and layout. Both sizes must agree on support.

Each final consumer imports two descriptors for the same allocation before
accessing it. The 257×129 case drops the first import and the 1005×1015 case
drops the second. Only the surviving image acquires ownership. Both the live
and post-exit transfers must agree on the release order and pass byte comparison.
Use `vulkan-repeated-imports` in `required_probes` to require both
`dropped_import` values across every selected layout and format. This tests
Vulkan sharing and readback. KMS presentation requires separate evidence.

On devices advertising
linear sharing for the tested formats, add `--linear` to the KMS stage and
`--require-linear` to the final checker. This requires both layouts with the
same binaries and device. A linear failure cannot fall back to the opaque
modifier. The receipt records twenty readbacks across both layouts. The pitch
may include padding while the GPU copies only the packed texel bytes.
To isolate a failure run `./gbm-share "$WSX_DRM_CARD" 0` and
`./vulkan-dmabuf "$WSX_RENDER_NODE" --linear`. A layout must never be silently substituted.
Record the adapter, driver, kernel, module build IDs, Mesa version and negotiated
modifier with each result. A missing device or admission failure is not a pass.

For a separate run with packed CPU formats, add `--packed` to the KMS stage
and `--require-packed` to the final checker. The three visible KMS patterns
then cover XRGB1555 (depth 15, bpp 16), RGB565 (16/16) and RGB888 (24/24).
Each uses legacy ADDFB, a padded pitch, GETFB2 format verification and a
dedicated modeset. The 32-bit DIRTYFB and flip loop still runs. Keep a
standard run as well to observe its 32-bit output. The two modes count as
separate suites for repeated-session checks. Both support `--linear`.

The primary plane offers RGB30 with both opaque modifiers when the host
and guest negotiate support for both packed channel orders on this GPU.
Without that agreement the default plane omits RGB30. To test the GPU path,
use `--direct-rgb30`, `-Suite rgb30` on the Windows observer and
`--require-direct-rgb30` in the checker or `direct-rgb30` in `kms_suites`.
The Vulkan probe supplies explicit layout modifiers for XRGB2101010 and
XBGR2101010, then uses implicit layouts for ABGR2101010 and ARGB2101010.
The CPU upload counter must remain unchanged.
The output is SDR. These checks do not establish HDR output.

For an isolated CPU test,
load the test virtio-gpu module with `wsx_cpu_rgb30=1` before creating the
device. This read-only setting affects all devices on the loaded module.
Keep it off for desktop regression runs.

Use `--rgb30` in a separate KMS run with `-Suite rgb30` on the Windows
observer and `--require-rgb30` in the checker or `rgb30` in `kms_suites`.
The primary must expose XRGB2101010, ARGB2101010, XBGR2101010 and ABGR2101010
with LINEAR. Negotiated opaque modifiers may also be present.
Legacy ADDFB selects XRGB2101010 at depth 30 and 32 bpp.
Three explicit ADDFB2 calls use XBGR2101010, ABGR2101010 and ARGB2101010
at a one-byte offset. Each pattern checks the reported format and pitch
with GETFB2. The fourth KMS pattern uses marker 6 before XCB markers 3–5.
This path rounds each unsigned 10-bit channel
to 8-bit SDR for the existing opaque CPU upload. It ignores the upper
two bits and makes no HDR or native 10-bit output claim.

To verify all eight low-alpha or low-padding 16-bit layouts, use two
isolated sessions. Pair `run-probes.py kms --rgb4444` with `-Suite rgb4444`
on Windows, then pair `--rgb5551` with `-Suite rgb5551`. Set
`"kms_suites": ["rgb4444", "rgb5551"]` in one matrix case. Each session
requires the eighteen 16-bit dumb views and checks LINEAR-only primary
plane admission. Patterns 0, 1, 2 and 6 exercise RGBX, BGRX, RGBA and BGRA
respectively with a one-byte offset, padded rows and varying low bits.
Patterns 3 through 5 then check XCB presentation.

Keep the primary plane's modifier bitmaps compatible with libdrm readers
that use a sign-extended 32-bit mask for the 64-bit IN_FORMATS field.
For the 39-entry table, entries 32 through 38 must allow the same modifiers
as entries 0 through 6. Entry 31 must accept every modifier used above it.
The plane policy test compares both interpretations for every feature
combination. The distribution CI jobs also decode synthetic 35- and
39-format blobs through the installed libdrm iterator. They compare
each returned pair against the materialized driver callbacks and reject
missing pairs and duplicates. To run this check locally without a GPU,
install the libdrm development files and run from the repository root.

```sh
flags=$(pkg-config --cflags --libs libdrm) &&
LIBDRM_TEST_FLAGS="$flags" python3 -m unittest tests.test_sectionfs_unplug.SectionFSTests.test_primary_format_negotiation
```

Use `run-probes.py kms --unorm16` in a separate session with `-Suite unorm16`
on the Windows observer. Require `--require-unorm16` or include `unorm16`
in `kms_suites`. The probe checks LINEAR-only primary plane support for
XRGB16161616, XBGR16161616, ABGR16161616 and ARGB16161616. It displays
each with a padded pitch and one-byte offset using markers 0, 1, 2 and 6.
The producer keeps 16-bit unsigned normalized RGB components in the GEM
buffer. The CPU upload rounds each component to 8-bit SDR and ignores
alpha on the opaque primary. Floating-point and HDR output are outside
this test.

Use `--channels` in another KMS run and `--require-channels` in the checker.
The probe checks the primary plane's IN_FORMATS blob for eight linear
formats and both opaque tokens for the four 32-bit formats. It rejects
nonlinear modifiers on the packed formats. Its three visible patterns
use XBGR8888, ABGR8888 and BGR888 with a one-byte offset, a padded stride
and explicit LINEAR. The GBM probe also creates and reimports XRGB8888,
ARGB8888, XBGR8888 and ABGR8888, verifies ADDFB2 and GETFB2, then checks
that an established opaque image cannot be relabeled as linear. After
closing the producer BO, DMA-BUF, GBM device and DRM file, the consumer
re-exports its imported BO. The device and inode must identify the same
DMA-BUF. The consumer repeats the framebuffer checks using its own GEM
handle. It then queues the re-exported DMA-BUF on a private Unix socket.
A separate process waits for successful sender exit before receiving it,
opening a fresh DRM file and repeating the identity, fence and import checks.
Use `--require-gbm-after-exit` to require this evidence for all GBM rows. Include
`--linear` to exercise the same four GBM formats with linear allocation.
GBM registration alone does not verify presentation of those buffers.

Use `--gbm-rgb30` on a device with negotiated RGB30 scanout and require
`--require-gbm-rgb30` or `gbm-rgb30` in `required_probes`. This checks
explicit opaque GBM allocations in both channel orders with and without
alpha. Each framebuffer must survive DMA-BUF import after producer exit.
The probe rejects a conflicting linear layout, height or channel order.
Run it alongside `--direct-rgb30` to check Vulkan presentation separately.

Add `--gbm-implicit` and require `--require-gbm-implicit` to also test
`gbm_bo_create` with the scanout and rendering flags for the four 32-bit
formats. This always checks the opaque layout. When the admitted session
supplies `WSX_GBM_SCANOUT`, the runner verifies the instance-specific,
root-owned library, records its SHA-256 and loads it only for implicit probes.
Otherwise the test exercises the normal GBM environment. Explicit modifier
requests still run separately.

For all four packed RGB30 formats, add `--gbm-implicit-rgb30` and use
`--require-gbm-implicit-rgb30` or `gbm-implicit-rgb30` in `required_probes`.
This requests scanout with `gbm_bo_create` and no modifier argument. The
exported layout must match the opaque modifier and the receiving process
must recreate the framebuffer after the producer exits. When both implicit
probes run, the adapter digest must stay constant across them.

Use a separate `--direct` KMS run with `--require-direct` to present
Vulkan images through PRIME and the primary plane. The probe checks that
the inactive card belongs to the selected render node and that the WSX
CPU upload counter stays constant. It writes the test pattern through a
transfer buffer, releases the device-local image to the external queue
family and waits for completion. XRGB8888 and XBGR8888 use explicit
opaque modifiers. ABGR8888 exercises implicit layout discovery. After ADDFB2,
the probe closes the imported GEM handle and DMA-BUF FD and releases
the Vulkan image and allocation. Explicit layouts destroy the image first.
Implicit layouts free the allocation first after the final fence signals.
Use `direct-queue-replay` to require the release queue family and index
from the Guest and a matching native presentation for every image. A
single-queue device must use index 0 throughout. Earlier receipts without
queue information cannot meet this requirement.
When the same live device reuses its presenter on one queue, a new image
must have a fresh generation and a successful `reused=1` receipt. A
presenter handoff, restart or swapchain rebuild invalidates this reuse.
Replaying the original image through a recreated framebuffer still needs
two separate successful disable records.
When the chosen graphics family exposes two or more queues, direct
scanout requests two distinct queues and alternates release submissions
starting with queue 1. Require `direct-multi-queue` in the matrix for
these devices. The checker matches the Guest queue family and index to
the first completed presentation on each newly opened native presenter.
Both the original and recreated framebuffer must have successful disable
records with the same image identity and increasing completion counters.
Single-queue results cannot satisfy that requirement.
Combine `direct-live` and `direct-multi-queue` to require a switch on the same device.

For a separate live import run, combine `--direct-imported` with either
`--direct` or `--direct-rgb30`. One Vulkan device allocates the original
image without writing it. Another imports its DMA-BUF twice, discards one
import before queue submission and writes the pattern through the other.
The discarded import alternates by phase. The display uses the original
DMA-BUF for both the first framebuffer and its PRIME reconstruction.
Both devices stay alive through the second display disable.

Require `direct-imported` in the matrix to match the renderer's creator
and importer contexts to each queue release and both completed display
selections. The two contexts must be distinct. The first import record
must precede the queue release for that image. The second selection needs
its own import record after the first disable. Keep framebuffer-only,
original-producer and producer-exit checks in separate runs.

When the loader and Venus device support Vulkan 1.3 and the device exposes
`synchronization2`, the direct probe uses `vkCmdPipelineBarrier2` and
`vkQueueSubmit2` for phases 1 and 2. These cover an explicit and an
implicit framebuffer, on different queues when available. The remaining
phases use the original barrier and submit commands. Each release line
records the Guest submission API after its fence completes. Add
`direct-sync2` to `required_probes` to require the mixed sequence. Older
receipts and devices using only the original API cannot satisfy this pin.
Use `direct-queue-replay` for the accompanying native queue checks.

The software Vulkan test checks the outgoing release parameters and
replaces the external transfer with a local dependency for byte comparison.
It does not establish external ownership transfer or scanout.
The after-exit variant verifies selection of the original release queue
on each independently retired device.

Require `direct-release-orders` in the matrix to check the sequence for
each format. By default the producer device stays alive.
Add `--direct-after-exit` to either direct suite to run the stronger test.
The KMS process acknowledges import over a private socket. Each frame has a
separate producer process. It destroys its image, allocation, Vulkan
device and instance. The KMS process requires successful producer exit
before the first modeset for that framebuffer. Each producer must also
have a distinct native context epoch. The checker pairs each successful
retired-frame receipt with a completed swapchain presentation for the
same resource and checks the Vulkan format sequence.
Run each direct suite again with both `--direct-after-exit` and
`--direct-late-import`. The producer closes its DMA-BUF and exits without
waiting for KMS. The receiver waits for successful exit before receiving
the queued file descriptor, importing it or calling ADDFB2. The same
explicit and implicit layouts, release orders, framebuffer reconstruction
and visible pattern checks apply. Use separate matrix cases with
`direct-early-import` and `direct-late-import` to cover both orders.
The checker also accepts `--require-direct-late-import` for a single run.
Require `direct-native-replay` in both matrix cases or pass
`--require-direct-native-replay`. The renderer records whether the image
descriptor came from a live request or from the final release, and which
Vulkan object was released first. Each original and reconstructed
framebuffer must be disabled after a successful presentation. The checker
matches both events to the same resource, context, epoch, generation and
format, and requires the Host completion count to increase. Historical
logs without this evidence cannot qualify for native replay or late import.

The DRM framebuffer must keep the backing storage available through
scanout until the plane is disabled and the framebuffer is removed.
After checking the original modeset, the probe disables the plane,
queries GETFB2 and exports the returned handle to a new DMA-BUF FD.
It closes the handle and removes the original framebuffer before
reimporting the FD and replaying the reported layout through ADDFB2.
It closes both remaining handles before presenting the replacement.
The window markers cover the reconstructed framebuffers. The subsequent CPU exercise
still has to pass, but cannot supply the direct scanout observations.
Use `direct` and `direct-rgb30` in `kms_suites` for the 8-bit and 10-bit
channel runs. Include `direct-fb-only` in `required_probes` or pass
`--require-direct-fb-only` to reject older runs that kept producer
storage alive during presentation. Require `direct-recreate` or
`--require-direct-recreate` to check the full GETFB2 and PRIME sequence
on every format. Require `direct-after-exit` or `--require-direct-after-exit`
to also exclude runs that kept the Vulkan device alive through scanout.

The dumb probe covers the 32x32 depth-24/bpp-32 modesetting probe, padded
framebuffers, bounds, CPU mappings and PRIME lifetime. It queries legacy
and modern framebuffers, closes returned GEM handles, checks GETFB2 after
releasing the original handles, and verifies that RMFB and CLOSEFB remove
unused framebuffer IDs. The checker reports older receipts without this
sequence as `fb_lifetime: false`. Dual-layout runs require the full sequence.

Add `dumb-legacy` to `required_probes` for the seven legacy ADDFB
storage/depth pairs (8/8, 16/15, 16/16, 24/24, 32/24, 32/30 and 32/32).
The probe checks short-pitch and invalid-depth rejection, drops the
original handle, then compares GETFB depth and GETFB2 FourCC on the
surviving framebuffer. Both queries must either redact their handles
or provide independently releasable handles. RMFB must retire the ID.
This test uses inactive framebuffers and does not measure scanout.

Use `--require-dumb-after-exit` or `dumb-after-exit` in `required_probes`
to require the cross-process dumb buffer checks. The producer sends five
DMA-BUF descriptors through a private socket and exits. A new primary file
must reject mapping by offset before import and after handle release.
Repeated PRIME imports must return the same handle. The receiver keeps
only an inactive framebuffer with padded rows and a one-byte offset, then
recovers a handle via GETFB2, removes the framebuffer, maps the handle and
closes it. The surviving mapping must retain every byte of the allocation
at 8, 16, 24, 32 and 64 bpp. Require `dumb-views` to include 8 bpp and
multiple simultaneous views. Three 8-bit views (C8, RGB332 and BGR233) and at least ten
16-bit views (565, 1555 and 4444 channel layouts) share their respective
buffers with a surviving framebuffer. Each must return the correct layout
before alternating RMFB and CLOSEFB. These views use linear storage.
Require `dumb-rgb16` in the matrix for all eighteen 16-bit views. This includes
RGBX, RGBA, BGRX and BGRA with 4444 and 5551 storage. Linear primary scanout
discards the low padding or alpha bits and converts the remaining channels
to opaque SDR.
Require `--require-dumb-rgbx` or `dumb-rgbx` to also check RGB888 and BGR888
at 24 bpp and all eight RGB/BGR permutations with leading or trailing X
or alpha at 32 bpp. Each view uses a two-byte offset independent of the
one-byte survivor. These checks measure framebuffer identity and lifetime.
They do not establish native GPU modifier support for CPU-only formats.
Require `--require-dumb-wide` or `dumb-wide` for all four UNORM16 views,
including byte-for-byte recovery of the 64 bpp allocation after producer
exit. The `unorm16` KMS suite also requires this evidence.
Run on the isolated card as DRM master to retrieve
handles through GETFB2. No display configuration changes are required.

Use `run-probes.py kms --indexed` on an isolated inactive card with no
existing gamma table. Legacy ADDFB at depth and bpp 8 must return C8 via
GETFB2. A 255-entry table must fail without a flush. The first two frames
use the same indices with an atomic GAMMA_LUT and then legacy SETGAMMA
with GETGAMMA readback. A flip to the second view retains the palette.
DIRTYFB repairs one stale tile there. Each successful update must flush
once. The probe restores the saved legacy ramp and clears the atomic
table, checking both resets before the ordinary dirty and flip tests. Require `--require-indexed` or
use `indexed` in `kms_suites`. Require `clean-patterns` for visible output
evidence. Older two-view receipts cannot qualify this suite.

The CPU path uses 256 entries with eight significant bits per channel.
An unset table maps C8 to grayscale. GPU scanout accepts only identity
tables until the GPU path supports color correction.

Require `gbm-linear-first` in the matrix or use `--require-gbm-linear-first`
to check the order of framebuffer registration. On each opaque GBM format
the probe first tries LINEAR with a reduced height and then with the full
extent. Both must fail. The native modifier must then succeed, and another
LINEAR request must still fail. Older receipts covering only the last
rejection do not qualify. Include an opaque framebuffer suite such as
`--gbm-implicit` or `--channels` in the run.

Use `gbm-fb-replay` or `--require-gbm-fb-replay` to require an implicit
ADDFB2 registration for every tested framebuffer format, independently
of how GBM chose the allocation modifier. The probe needs DRM master or
CAP_SYS_ADMIN for GETFB2 to return a fresh handle. It removes the first
framebuffer, reuses the returned layout and handle for explicit ADDFB2,
closes that handle, then reads back the replacement. Opaque images must
report their logical pitch and linear images their native byte pitch.
The check runs on both sides of the DMA-BUF transfer and after producer exit.

On systems advertising both layouts, run `kms --channels --linear` with
the paired Host and kernel. Require `gbm-linear-plane` in the matrix or
use `--require-gbm-linear-plane`. A reduced-height linear view and a
shifted view must both fail before the correct framebuffer succeeds.
Both implicit and explicit LINEAR registrations must reject a mismatched
row pitch and accept the native pitch before reporting `pitch_checked=1`.
The same checks run on the importer after producer exit. Only a confirmed
linear plane authorizes the stride path for a shareable GPU image. Older
hosts that return only a generic error cannot confirm this layout.

The GBM probe uses
two independent file descriptions and checks descriptor identity after the
producer closes. Its sync file covers a newly allocated idle buffer only.
Neither probe validates scanout, GPU writes, frame completion or session drain.

## Cross-device GPU readback

Use the render node associated with the admitted primary. No display server
is needed. This test requires the shared non-linear modifier, device-local
image memory and interoperable DMA-BUF and sync-file handles.

```sh
cc -std=c11 -pthread -O2 -Wall -Wextra -Werror $(pkg-config --cflags libdrm vulkan) vulkan-dmabuf.c kms-direct.c -o vulkan-dmabuf $(pkg-config --libs libdrm vulkan)
env -u DISPLAY -u WAYLAND_DISPLAY ./vulkan-dmabuf "$WSX_RENDER_NODE"
```

The producer and consumer each create their own Vulkan instance and logical
device on the selected Venus GPU. A dedicated image is exported with an
explicit plane layout and imported before the first write. The producer
releases ownership, exports a sync file and signals the consumer. The
consumer compares every byte after a GPU copy, then poisons its readback
buffer and repeats the copy after the producer releases its image and memory.
The test checks both 257×129 and 1005×1015 for BGRA8, RGBA8, their sRGB
variants and RGBA16F. An already completed semaphore payload is reported
separately from a real file descriptor. Retain all ten results with the
hardware and lifecycle evidence.

Add `--delayed` to the KMS runner and `--require-delayed` to the checker
to require an additional 257×129 BGRA8 exchange per layout. The producer
queue waits on a timeline semaphore signalled by a separate thread after
250 ms. The test exports the submission fence as a SYNC_FD and requires it
to remain pending for a 10 ms poll before import into the consumer's
temporary semaphore. Both the first readback and the readback after
producer release must match. A synchronous export cannot satisfy this
check. The ten ordinary semaphore exchanges per layout still run separately.
Use `--linear` as well to test both layouts. The checker reports additional
exchanges in `delayed_readbacks`.

The default FP16 payload includes NaNs. A changed NaN payload fails the
byte comparison and is counted separately from all other mismatches.
For diagnosis, append `--normal-fp16` after the optional `--linear` flag.
This remaps binary16 exponent fields 0 and 31 to normal finite values
while retaining the sign and mantissa. The command emits a diagnostic
header so its output cannot satisfy the full readback check. Compare the
same device and layout in both runs before attributing a failure to image
layout, memory sharing or synchronization.

## Local Vulkan copy control

Use `vulkan-local-copy.c` to isolate a driver copy issue from cross-device
sharing. It uses a single device with no external handles or display server.
It covers every 16-bit pattern as RGBA16F and RGBA16_UINT, checks row
padding and compares optimal and linear tiling. The color attachment cases
compare a fixed format, a mutable image with a single permitted view format,
and a mutable image without a view list. Any changed word fails the control,
including a NaN with a different payload. Keep the output separate from the
DMA-BUF receipts.

On Linux use the admitted render node. On Windows link the same source with
`vulkan-1.lib` from the Vulkan SDK and pass the selected adapter's eight LUID
bytes in Vulkan order as 16 lowercase hex digits. Resolve the LUID for each
run. A device name or UUID alone can match multiple Windows adapter entries.

```sh
cc -std=c11 -Wall -Wextra -Werror $(pkg-config --cflags vulkan) vulkan-local-copy.c -o vulkan-local-copy $(pkg-config --libs vulkan)
./vulkan-local-copy "$WSX_RENDER_NODE"
```

## Desktop lifecycle coverage

After a normal desktop close, use the original diagnostic directory containing
the first-frame snapshot, module group and native log. From the repository root
run `python3 scripts/check-graphics-runs.py DIRECTORY...`. The command checks
the selected adapter, kernel CRC report, module files, session identity, fitted
display and ordered retirement receipts. Keep the original evidence locally.
Retain `component-source.json` and `native.stderr` alongside the native log.
The checker rejects exhausted
scanout retries even after a clean shutdown. The dual-layout check
(`--require-linear`) also rejects missing standard error logs.

### Preparing a release matrix

Use Python 3.11 or later and an unpacked Community bundle. Prepare a JSON array
of planned cases before testing. For example, a single adapter on one GPU
with two required sessions could use this plan.

```json
[
  {
    "distro": "WSX-Kali-2026.4",
    "desktop": "xfce",
    "vendor": 32902,
    "device": 39497,
    "kernel": "6.18.58.1-microsoft-standard-WSL2",
    "kernel_version": "6.18.58.1-1",
    "min_runs": 2
  }
]
```

Use the intended running kernel for `kernel` and the module build from
`kernel-modules/index.json` for `kernel_version`. Repeat the object for each
required hardware, distribution and adapter combination. Run from the repository
root and stop if matrix preparation fails.

```sh
python3 scripts/prepare-graphics-matrix.py "$BUNDLE" plan.json > cases.json &&
python3 scripts/check-graphics-runs.py --matrix cases.json --require-linear \
  --require-atomic --require-pending --require-delayed "$RUN1" "$RUN2"
```

The first command checks the indexed archive and declared component bytes,
then computes launcher, Guest, runtime and module pins without reading session logs.
It hashes `wsld.exe` from the unpacked bundle. Run cases through that executable
or a byte-identical alias. The launcher embeds the lifecycle scripts and records
its own SHA-256 in the instance-bound `guest-adapter.json` receipt. A missing
launcher hash cannot satisfy a new matrix. Repetitions and companion desktop
runs must use the same launcher even when a historical plan omitted the pin.

Before scheduling, preparation inspects the launcher's embedded JSON catalogs.
The zero-copy runtime and each selected desktop adapter must match the exact
manifest bytes admitted at build time. Packaged copies of `wsx.exe` and
`wsxdesk.exe` must match `wsld.exe` byte for byte. Rebuild all three from
the reviewed catalogs after changing a component. This offline check detects
stale packaging inputs. Runtime admission and desktop tests remain necessary.

Use `--module-inventory` for an offline list of expected module identities.

```sh
python3 scripts/prepare-graphics-matrix.py "$BUNDLE" plan.json --probe-dir "$BIN" \
  --module-inventory > module-notes.json
```

Each package version lists the group digest and each module's name, file
digest, GNU build ID and full build note. Compare the full note with
`/sys/module/<module_name>/notes/.note.gnu.build-id` on the test machine.
This command never loads or removes modules. A match alone cannot establish
ownership, zero references or completed session retirement.

During KMS, X11, Wayland and desktop process observations, the non-root
observer reads each module's live state and full GNU build note. The session
identity checks include these notes before and after the observation. Release
review compares them against all five original module files in the session's
verified group. A changed provider or an incomplete set of observations fails
the check. Historical reports without notes remain readable for diagnostics
and show `loaded_modules_verified=false`.
For release runs, pass `--probe-dir "$BIN"` to the preparation command.
To preview the sessions from the same bundle and plan, write a separate file.

```sh
python3 scripts/prepare-graphics-matrix.py "$BUNDLE" plan.json --probe-dir "$BIN" --schedule > schedule.json
```

After moving a kit, verify the unpacked bundle, binaries and staged script
copies against both saved files before choosing sessions. Put the observer
scripts alongside the probes in `$BIN`. Use the full WSL kernel release and
the 32 lowercase hex digits of the Vulkan device UUID observed on the target.

```sh
python3 scripts/prepare-graphics-matrix.py "$BUNDLE" plan.json --probe-dir "$BIN" \
  --verify-kit . --kernel "$(uname -r)" --device-uuid "$DEVICE_UUID" > selected.json
```

Omit either filter to keep all jobs on that axis. A device filter excludes
cases without a device pin. This offline check compares the complete plan
before filtering. It cannot admit a device, start sessions or replace the
full evidence matrix.

For automatic selection in WSL, first establish trust in the kit independently.
The following command verifies the saved release matrix and schedule, then
executes the kit's `wsld.exe` for read-only display and Vulkan inventory and
adapter matching. WSL interoperability, `wslpath` and an executable launcher
are required.

```sh
python3 scripts/prepare-graphics-matrix.py "$BUNDLE" plan.json --probe-dir "$BIN" \
  --release --verify-kit . --local-wsl > selected.json
```

Selection requires the running kernel, PCI vendor and device, Vulkan device
and driver UUIDs and node mask to match the pinned case. A driver change
can invalidate a plan. To review a saved inventory offline, replace
`--local-wsl` with `--adapter-report graphics-adapter-diagnostics.json --kernel "$KERNEL"`.
The saved report describes the earlier machine state only. Neither selection
mode starts a desktop or supplies token, presentation or retirement evidence.

To resume an interrupted release run, supply the original diagnostic
directories from completed sessions. Keep them separate from plans and
summary JSON files.

```sh
python3 scripts/prepare-graphics-matrix.py "$BUNDLE" plan.json --probe-dir "$BIN" \
  --release --verify-kit . --local-wsl --resume-from "$EVIDENCE"/* > remaining.json
```

The planner rechecks the receipts using the release checker. Invalid or
duplicate sessions stop planning. Only matching runs reduce the selected
session counts. While a stack still needs desktop repetitions, independent
probe progress is preserved. Rerun the planner after collecting those
desktop receipts to identify any probes that lack a matching desktop.
An empty array applies only to the selection. Use the original full matrix
for final review.

Before opening a graphics session, check the trusted probes on each
target distribution as a non-root Linux user. Use the verified schedule
with `--local-wsl` to select the current `WSL_DISTRO_NAME` and running kernel.
Both must match the schedule before any probe runs.

```sh
python3 -I check-probe-startup.py selected.json --bin-dir "$BIN" --local-wsl
```

For portability checks on a different distribution, replace `--local-wsl`
with `--distro "$DISTRO"` to filter the plan only, or omit both to check all
scheduled probes. The report separates the planned name from the local
registration. The command checks hashes and executes the pinned binaries
without arguments or display settings, with immediate symbol resolution
against the system libraries. It requires their usage errors and reports
the local OS and libc. This checks startup only. It cannot establish CPU
compatibility for unexecuted paths, device admission or successful rendering.

Each full job contains the pinned `case` and one session specification per KMS
suite. Resumed jobs keep the original case and list only the outstanding
sessions with their remaining repetition counts. Run each repetition in a fresh instance. Each array in `stages`
contains the stage name and feature arguments for `run-probes.py`. Supply
the admitted binary directory and fresh marker directory at run time.
Use `window_suite` for the window observer's `-Suite` parameter. Resolve
`<absolute-firefox-path>` only for an approved browser test. An empty stage
list still requires the lifecycle and any process or token observations
in the case. Hardware requirements such as multiple queues are checked
against actual receipts.

The preview never launches probes or grants device access. Confirm isolation
and an inactive card before supplying `--isolated-inactive-card` for KMS.
Window placement stays under separate operator control. Keep using
`cases.json` for evidence checks.

Cases declaring `kms_suites`, `required_layouts` or `required_probes` then pin
the six KMS and X11 binaries and the Windows observer
`check-window-patterns.ps1`. Cases declaring `"wayland": true` pin
`vulkan-wayland`. With `--probe-dir`, the preparation script also pins
`run-probes.py` from the checkout for these cases and for cases with
`desktop_processes`. The latter additionally pin `desktop-processes.py`.
Lifecycle cases without probes or process observations have no script pins.
The checker requires matching SHA-256 values across the relevant receipts.
Older receipts without script hashes can still be inspected against their
original matrices. They cannot satisfy a new script pin.
Keep the generated matrix with the evidence so a later probe rebuild
cannot silently qualify old observations for new checks.
Use the bundle prepared for the specific suite. A probe-only Guest adapter
has its own manifest and cannot qualify a different production adapter.
Use a separate plan and omit `--require-linear` for desktop lifecycle checks.
For desktop process coverage, add a sorted `desktop_processes` list to the
plan, for example `["xfce4-session", "xfwm4"]`. Select the actual executable
basenames for the session manager and compositor in the release under test.
Run the following from the admitted non-root session after the desktop settles,
with the session UUID and primary node exported as for the graphics probes.

```sh
python3 desktop-processes.py "$SESSION_PID" "$WM_PID" > desktop-processes.json
```

Keep the receipt beside prepared.json in that session's diagnostics. The
observer checks the owner and instance marker on each selected process before
and after three seconds, watching for exit via pidfds. Only provide PIDs from
the test session. The checker requires the same admitted user, kernel and DRM
nodes. The runner resolves the active session slot to its assigned PCI device
before accessing the DRM nodes. Another live session's card fails this check
even when it has a valid render sibling. Missing receipts cannot satisfy a process pin. A null desktop_processes
result means no observation. Stable processes alone do not establish input
responsiveness or correct rendering of desktop applications.

For a release review that requires desktop evidence on every stack, use
the following commands with a plan containing explicit process cases.

```sh
python3 scripts/prepare-graphics-matrix.py "$BUNDLE" plan.json --probe-dir "$BIN" > cases.json &&
python3 scripts/check-graphics-runs.py --matrix cases.json --require-desktop-coverage \
  "$PROBE_RUN" "$DESKTOP_RUN"
```

SectionFS startup waits for both DRM registration and a complete input
listener record before Guest preparation. If the listener fails or times
out after registration, WSX requests cancellation for that instance.
A cancellation request alone does not prove that the transport drained.
Older companions report bind and listen failures together without a
Winsock error code, so that record cannot establish a port conflict.

Desktop coverage also requires the input listener to match the runtime port
plus one, the native PID and the session UUID. The Guest must associate with
that instance and the companion must attach to a nonzero window before
retirement. Use `--require-input-attachment` for this check independently.
These records establish attachment only. They do not test event delivery.

For example, a KMS case can have a companion case with the same target
fields and `"desktop_processes": ["xfce4-session", "xfwm4"]` in place of
the KMS requirements. A Wayland case can require both the compositor
process and presentation feedback in one session. Specify the expected
executables for each distribution. Each companion must pass its own pins
and repetition count. The checker pairs sessions only when distribution,
desktop, GPU IDs, Vulkan device and driver UUIDs, node mask, kernel, module hashes, Guest and runtime
hashes and the complete recorded component versions match. The XCB and
Wayland Venus names must identify the GPU in the matched Windows adapter
report. DMA-BUF producer and consumer names and driver strings must match
XCB. Repetitions cannot combine different reported Vulkan drivers. The name
check supplements the Host UUID, node mask and display path checks. Keep runs
from an instrumented Guest in a separate diagnostic matrix if its hash
differs from the release Guest.

`desktop_coverage_missing` lists cases without matching evidence and
causes a nonzero exit when nonempty. An empty array means the gate passed.
A null value means the gate was skipped. The ordinary `missing` list
still reports unmet requirements independently.

Read `matrix_progress` in the order of `cases.json`. Each entry lists the
credited instance IDs and remaining repetitions per KMS suite, or under
`session` for cases without named suites. The checker selects one compatible
stack per case and one path per suite to minimize missing repetitions.
Look up the IDs in `runs` to reproduce that stack and path.
`desktop_coverage_progress` uses only stacks with a complete desktop witness
and is null when that gate is disabled. Check ordinary progress first when a
missing desktop observation prevents credit for otherwise valid KMS runs.

Bundle integrity and publisher provenance must be established separately.

### Graphics release review

Use `--release` at both preparation and review. For each case pin the GPU
and driver UUIDs and node mask, set `standard_tokens` to true and provide
`--probe-dir` during preparation. Keep a single launcher and runtime across
the matrix. Include a compatible desktop process case for each GPU, kernel,
distribution and desktop. A Wayland case needs `wayland_session` and one
compositor. KMS cases can use separate desktop sessions.

```sh
python3 scripts/prepare-graphics-matrix.py "$BUNDLE" plan.json --release --probe-dir "$BIN" > cases.json &&
python3 scripts/prepare-graphics-matrix.py "$BUNDLE" plan.json --release --probe-dir "$BIN" --schedule > schedule.json
python3 scripts/check-graphics-runs.py --matrix cases.json --release "$EVIDENCE"/*
```

For comprehensive KMS coverage add `--full-kms` alongside `--release`
during preparation, selection and review. The check runs before filtering.
Each target with KMS probes must explicitly list all 13 suites across its
cases. Keep the same GPU, driver, kernel, distro, desktop, component pins,
runtime, launcher, modules, KMS binaries and observers for the set.
Use `["pan"]` with `"damage"` in `required_probes` for damage clips.
The other suites are `standard`, `channels`, `direct`, `direct-rgb30`, `fenced`,
`handoff`, `indexed`, `packed`, `rgb30`, `rgb4444`, `rgb5551` and `unorm16`.
For both `direct` and `direct-rgb30`, schedule separate cases for
`direct-live`, `direct-imported`, `direct-early-import` and `direct-late-import`.
Include `direct-queue-replay` and `direct-recreate` in each case's
`required_probes`. A case can list both bit depths for the same lifetime.
Desktop-only and Wayland-only targets do not add KMS sessions.

Review the complete matrix even if each machine ran a filtered schedule.
The review checks desktop coverage and input attachment and requires
`native.stderr` and `graphics-tokens.json` in every supplied run. The
matrix defines which devices, suites and distributions are in scope.
Preflight alone supplies no passing evidence. This graphics review does
not cover installation, updates or recovery under a standard account.

### Windows token evidence

For a standard-account graphics case, set `"standard_tokens": true` and
prepare the matrix with `--probe-dir` to pin `check-graphics-tokens.ps1`.
Use the same script bytes on the Windows test machine. Before launching,
check the account in a fresh non-elevated Windows PowerShell process.

```powershell
powershell.exe -NoProfile -File .\check-graphics-tokens.ps1 -Preflight
if ($LASTEXITCODE) { throw 'Check the test account before starting' }
```

After the admitted desktop reaches its first frame, point `$Run` at
its original diagnostic directory and `$Executable` at the absolute path
of the expected native host in the test bundle. Use a new evidence
directory for each session. Collect while both children are still live.

```powershell
powershell.exe -NoProfile -File .\check-graphics-tokens.ps1 -Directory $Run -Executable $Executable |
    Set-Content -Encoding ASCII -LiteralPath (Join-Path $Evidence 'graphics-tokens.json')
if ($LASTEXITCODE) { throw 'Token evidence failed' }
```

Keep `session-pid.json` alongside `native.json` and the other run receipts.
The observer checks the calling PowerShell process, native graphics host
and WSL session client. Both children must match the expected image,
PID and creation time. The check requires the same user, medium integrity,
default elevation type, no elevation and no Administrators or Hyper-V
Administrators SID, including deny-only groups. A filtered administrator
cannot qualify. A failed token receipt rejects the run. A missing receipt
cannot satisfy a pinned token case.

Run the pinned window observer script directly for release evidence. Mark
interactive diagnostics with `diagnostic_interactive` or
`interactive_command_sha256` in `window-patterns.json`. Either field excludes
the run from release review and standard-account coverage even when the
source script digest matches.

This snapshot covers the two long-lived desktop children. Verify delegated
management rights separately, and check short-lived helpers, installation,
updates and recovery in their own standard-account tests.

For release comparison, supply `--matrix cases.json`. Each array element must
pin the expected registration (`distro`), adapter implementation (`desktop`),
numeric PCI `vendor` and `device`, full kernel release (`kernel`), virtio-gpu
module SHA-256 (`module`), SHA-256 of the full `module-group.json` (`module_group`),
Guest manifest SHA-256 (`guest`) and the SHA-256
of the exact released zero-copy `component-manifest.json` bytes (`runtime`).
The latter binds the Host, renderer and companion tools as one bundle.
The checker hashes the verified manifest preserved at startup, including
whitespace and line endings. It never consults the current installation.
Older diagnostics without this snapshot report a null runtime and cannot
satisfy a release case. Use the release
plan and reviewed artifacts to supply the cases independently of test results.
Missing cases, duplicate sessions and rejected drains fail the check. The
`rejected` list identifies failed directories even when other runs pass. Without a
matrix the output describes only the supplied runs.

A case can require several KMS suites on the same stack. Set
`"kms_suites": ["channels", "fenced", "packed", "pan"]` in the plan and
pass all four session directories to the checker. Use sorted, distinct
names. Include `"standard"` to require the default 32-bit sequence too.
Each suite must independently meet `min_runs`, with identical probe binaries,
layouts, synchronization options, driver and package versions across the
set. Within each suite, repetitions must also match the scanout path.
For example, an early and a late PRIME import cannot together satisfy
`min_runs: 2`. A CPU suite can share a case with direct Vulkan scanout
without reporting a Vulkan queue family. These cases require framebuffer lifetime, atomic and fence chain
receipts. Use `--require-pending` to require an observed pending fence.
Use single-suite flags such as `--require-pan` only when every supplied
directory is expected to contain that suite.

For mixed hardware, set `"required_layouts": ["opaque", "linear"]` on cases
that require transfers on both layouts and `"required_layouts": ["opaque"]`
on cases requiring only the opaque path. Each case checks actual transfers,
including their readbacks. A successful query cannot replace a transfer.
Omit the global `--require-linear` when only some cases require it.
Dual-layout cases also require a checked native stderr log with no exhausted
scanout retries.

Set `required_probes` per case to apply checks to **every** session counted
for that case. Use a sorted, nonempty list without duplicates. See
`PROBE_REQUIREMENTS` in `scripts/check-graphics-runs.py` for the full list.
Use separate cases for CPU suites and requirements starting with `direct-`.
For a case combining direct scanout with CPU patterns, choose checks
that apply to all of the selected suites.

```json
{
  "kms_suites": ["channels", "direct", "fenced", "packed", "pan"],
  "required_layouts": ["opaque"],
  "required_probes": ["atomic", "delayed", "gbm-implicit", "layouts", "pending"]
}
```

Here `layouts` requires modifier queries, while `required_layouts` selects
the transfers to verify. A separate desktop lifecycle case can omit these
fields and require `desktop_processes`. Global flags still apply to all
directories, including those supplied for lifecycle checks.

To require repeated clean shutdowns, set `min_runs` to a positive integer
on a case (default 1). Each run must have a distinct session UUID. Duplicate
cases are rejected. To target a particular adapter, copy `device_uuid` and
`node_mask` from a verified run. Pin the Vulkan driver with `driver_uuid`.
Both UUIDs use 32 lowercase hex digits in Vulkan byte order. The node mask
is a positive 32-bit unsigned integer. Select exact Guest package versions
with `components`, for example `{"mesa":"26.2.7-1","xfwm4":"4.20.0-1"}`.
These pins are optional. Extra verified packages are allowed. Each run
must report matching adapter identities in its diagnostics and runtime
profile. Repetitions must agree on both UUIDs, the node mask, verified
package map and probe hashes even when the case omits those pins.

These are local consistency checks. They do not attest to the origin of logs,
prove which DLLs were actually loaded, exercise apps, or establish completion
of an individual GPU submission. The desktop field names the adapter. A probe
session using that adapter does not prove a complete desktop session ran.
Keep those checks separate in release review.

## CPU framebuffer scanout

Use `run-probes.py kms --fenced` with the regular isolated KMS arguments and
`check-graphics-runs.py --require-fenced` for nonblocking synchronization.
After the ordinary flip and DMA-BUF chain tests, a Venus timeline holds a
fresh SYNC_FD pending for each of two commits. The first uses IN_FENCE_FD.
The second attaches a write fence to the DMA-BUF and relies on implicit
synchronization. Both ioctls must return before the input signals. Neither
a flip event, an output signal nor an upload acknowledgement may arrive
while the input is held. The probe writes the visible pattern into the
inactive slot after the ioctl returns, then signals the timeline. A two
second watchdog releases a stalled submission and fails the test. The
window observer must see both late writes in order. Run this separately
from packed formats and panning, which use the same markers.

Use `run-probes.py kms --handoff` on an isolated inactive card to check that
a producer can call CLOSEFB and exit while its image stays visible. A new DRM
master reopens the device, recovers the active framebuffer through GETFB2,
updates it with DIRTYFB and flips to an offset view of the same buffer. The
probe checks that the old ID disappears and RMFB detaches the active image.
Require the three observed patterns with `--require-handoff` or include
`handoff` in `kms_suites`.

The offline `test_sectionfs_unplug.py` layout test compiles the DRM core
CLOSEFB, RMFB and file release callbacks with the WSX framebuffer destructor
and layout checks. It simulates the plane and file references, including
two views of one allocation. Opaque publication must remain blocked until
the last linear view loses all references. This test does not observe pixels.

Use `run-probes.py kms --pan` with the regular isolated KMS arguments and
`check-graphics-runs.py --require-pan` to include a panned framebuffer.
The first pattern starts one quarter of the mode width and height into a
larger framebuffer with padded rows and a 16-byte offset. The probe moves
from the origin to the last valid viewport, tries to move one pixel past
each edge and checks for ENOSPC, unchanged CRTC state and no additional
flush. The host samples the visible pattern after both rejected moves.
With the viewport still panned, the probe changes nine disjoint patches
around the sample points. It submits the clips in reverse order in one
DIRTYFB using framebuffer coordinates. It then repaints the entire view
and submits DIRTYFB with zero clips. Each call must produce one flush
and the expected visible colors. This checks the effect of the updates
without assuming the driver copies only the damaged pixels.

The CPU path pins the viewport origin and extent with the framebuffer.
It uses the original pitch, offset and source pixel size when reading
each row. The worker receives a tightly packed snapshot of the visible
rectangle, so scanout and FLUSH both start at zero in that image.
Every update copies the full viewport, even for partial damage. GPU
framebuffers retain their original image and scanout coordinates.

Use `--require-damage` to exclude older panning runs without these updates.
For a mixed matrix, put `"kms_suites": ["pan"]` and
`"required_probes": ["damage"]` in a dedicated case. Probe requirements
apply to every suite in their case.

Choose a mode that fits the enlarged framebuffer within the device limits.
Run `--packed` separately since both suites need the first marker.

Run only with a dedicated session, an admitted upload worker, and an inactive
card. This test changes the display mode. It refuses active CRTCs and never
requests transfer of DRM master.

```sh
cc -std=c11 -Wall -Wextra -Werror -pthread $(pkg-config --cflags libdrm vulkan) cpu-scanout.c kms-gate.c -o cpu-scanout $(pkg-config --libs libdrm vulkan)
./cpu-scanout --isolated-inactive-card "$WSX_DRM_CARD"
```

The probe uses a padded XRGB8888 framebuffer with a nonzero offset. It requires
a new exclusive FLUSH acknowledgement for the modeset and each of two DIRTYFB
updates, then disables the CRTC. Capture the displayed pixels and check session
drain separately. A successful control response alone does not measure visual
correctness.

### Visible patterns and application presentation

Use `--exercise` after the card argument to alternate two offsets in a
padded allocation for 32 page flips. Each flip must receive its own CRTC
event and increment the acknowledged FLUSH count.

Both exercise modes then disconnect and reconnect the primary plane,
connector and CRTC with atomic commits and a mode blob. Each modeset is
first checked with TEST_ONLY. A valid framebuffer swap and an invalid source
rectangle are tested without changing the active framebuffer or FLUSH count.
Eight nonblocking atomic flips must each return the expected event, one
successful sync file and one acknowledged FLUSH. The last seven also import
the previous, already signalled fence. Use `--require-atomic` to exclude
historical receipts that stopped after the legacy flips.

Four additional pairs of flips exercise outstanding dependencies. The
first flip produces an output fence. The client imports it as a write
dependency on the shared DMA-BUF, exports a read dependency and submits it
as the next flip's input fence. It verifies DMA-BUF readiness, ordered
events, successful fence timestamps and FLUSH counts. The standard run
samples the final pattern at frame 50. Use `--require-pending` to require
at least one re-exported fence still pending immediately before submission.
All four may already be signalled on a slow client. In that case the
strict check fails. The source pixels remain fixed for these pairs, so
this checks synchronization and presentation order without a racing CPU write.

Keep this session alive
for the following X server probes. Start the distribution X server on the
same card, without a window manager or other clients, then run these as the
admitted desktop user. The render node must match the selected primary.

```sh
cc -std=c11 -Wall -Wextra -Werror $(pkg-config --cflags libdrm gbm xcb-dri3 xcb) dri3.c -o dri3 $(pkg-config --libs libdrm gbm xcb-dri3 xcb)
cc -std=c11 -Wall -Wextra -Werror $(pkg-config --cflags vulkan xcb) vulkan-xcb.c -o vulkan-xcb $(pkg-config --libs vulkan xcb)
./dri3 "$WSX_RENDER_NODE"
./vulkan-xcb "$WSX_RENDER_NODE"
```

DRI3 checks the render FD or a non-master primary FD on the same device,
advertised modifier and pixmap transfer. The first client draws a nine-color
grid on a private 257×129 pixmap and checks all 33,153 pixels. It exports
the buffer and releases its pixmap, GBM device and X connection. A second
GBM device imports and re-exports the DMA-BUF. After that device closes,
another X client imports the buffer, checks every original pixel, rewrites
the grid and verifies the new colors. Require `dri3-replay` in
`required_probes` or pass `--require-dri3-replay` to exclude older
metadata-only reimports.

Both X11 probes read the root TrueColor visual and require 32 bits per
pixel. They select XRGB or XBGR ordering for 24-bit or 30-bit color
and must report the same layout. Use separate matrix cases with
`x11-rgb24` and `x11-rgb30` to require both root depths. Check one depth
with `--require-x11-rgb24` or `--require-x11-rgb30`. Repeated runs
must share the same channel order and depth.
An 8-bit X11 session cannot satisfy the RGB30 case even when a separate
KMS probe passes all four RGB30 scanout formats.

Vulkan XCB tests 32 FIFO presents with a color attachment and swapchain
replacement after frame 15. It reads nine pixels from its own X window
on each frame, retrying while the X server shows stale content. Each
frame has a distinct pattern. The checker validates the 288 reported
pixels using the DRI3 visual's channel order and depth. Require
`--require-xcb-frames` or add `xcb-frames` to `required_probes` to
exclude older receipts with only 27 samples. The host still observes
only the three XCB markers on frames 0, 15 and 31.

For visual checks set `WSX_PATTERN_MARKER` in the two probe processes to
a file named `wsx-pattern-<instance>` in a dedicated, shared test directory.
Use the canonical lowercase UUID with hyphens and no braces. The file must
not exist at startup. Both probes publish the current test phase in this
file only while displaying their test patterns.

Start `check-window-patterns.ps1` before the first modeset, with `-Receipt`
pointing to the dedicated session's native.json and `-Executable` set to the
independently selected native executable path. Set `-MarkerDirectory` to
the same shared directory on Windows. Leave the client unobscured.
With explicit operator approval, `-TemporaryTopmost` raises only the
identified test window during each pattern observation without activating,
moving or resizing it. The observer restores its original topmost state
after sampling and still rejects points covered by another window.
The observer waits for the first successful native presentation in the
session log before reading any points. A Guest modeset can return before
the host has acquired its first swapchain image. If the marker expires
first, the observation fails. The receipt records the resource ID, Windows
performance counter frequency and timestamps for each sample. The checker
replays the observations and checks the first resource against the log.
Use `--require-clean-patterns` or `clean-patterns` in `required_probes` to
reject any unavailable or mismatched sample, including transient ones.
The receipt records unavailable reasons and transient mismatches. A
pattern requires two consecutive matching observations under the same
marker. An unobserved pattern fails the run.
The script checks nine points twice at each of six checkpoints without saving
a screenshot. Keep its JSON as window-patterns.json in the session diagnostic
directory. After normal shutdown, run the lifecycle checker with `--patterns`.
This additionally requires distinct successful native presenters and rejects
a handoff that only received deferred frames. Always check the exit statuses
of the Guest probes too. Client samples alone cannot establish their results.

## Native Wayland WSI

Build the optional Wayland probe in this directory with a C11 compiler,
Vulkan and Wayland client development files, pkg-config, wayland-scanner
and wayland-protocols. The build generates xdg-shell and presentation-time
bindings in a temporary directory. Both WSI probes use vulkan-wsi.h.

```sh
sh build-wayland.sh
```

Use a separate dedicated WSX test session. Start a compositor on the
admitted GPU with stable xdg-shell and wp_presentation support. Wait for
display fit. Run as the admitted user with a private XDG_RUNTIME_DIR and
a WAYLAND_DISPLAY socket name owned by that user. The runner rejects
inherited WAYLAND_SOCKET descriptors and removes X11 variables. Keep the
test surface visible for the duration of the probe.
The connected compositor must run as the admitted user with the same
`WSX_DESKTOP_INSTANCE`. If a desktop process witness is supplied, include
the compositor PID. The checker matches it to the socket peer.

The runner and desktop process witness accept the primary node from
`WSX_DRM_CARD`, `WSX_MUTTER_DRM_CARD`, `AQ_DRM_DEVICES` or `KWIN_DRM_DEVICES`.
All supplied values must name the same single primary. If a compositor
uses an isolated device view without a selector, supply `WSX_DRM_CARD`
from the session's admitted device list.

Start from the admitted desktop process tree or a transient service under
the desktop user's app.slice. A separate WSL shell may see the correct DRM
node and pass a file permission check while its open request is denied.
The runner tests a real render-node open before starting Vulkan. For a
user manager that already has the session's graphics environment, run:

```sh
systemd-run --user --wait --pipe --collect --slice=app.slice \
  --setenv=WSX_DESKTOP_INSTANCE --setenv=WSX_DRM_CARD --setenv=WAYLAND_DISPLAY \
  /usr/bin/python3 -I "$PWD/run-probes.py" wayland --bin-dir "$BIN" \
  > "$EVIDENCE/gpu-wayland.json"
```

```sh
python3 -I run-probes.py wayland --bin-dir "$BIN" > "$EVIDENCE/gpu-wayland.json"
```

When the user manager lacks the compositor environment, collect both
receipts together after display fit. Supply the instance UUID and primary
card from the admitted session and the actual executable basename, such
as `gnome-shell` or `Hyprland`. Use a fresh evidence directory per session.

```sh
systemd-run --user --wait --pipe --collect --slice=app.slice \
  /usr/bin/python3 -I "$PWD/wayland-session.py" "$INSTANCE" "$CARD" "$COMPOSITOR" \
  --bin-dir "$BIN" > "$EVIDENCE/session.json" &&
python3 - "$EVIDENCE" <<'PY'
import json, pathlib, sys
root = pathlib.Path(sys.argv[1])
data = json.loads((root / 'session.json').read_bytes())
for name in ('desktop-processes', 'gpu-wayland'):
    with (root / (name + '.json')).open('x') as out:
        json.dump(data[name], out)
PY
```

The helper requires one matching user process and one listening
`wayland-*` socket in its private runtime directory. It selects graphics
variables from that process, holds a pidfd through both probes and checks
the socket identity, device, runner hash and actual Wayland peer. An
ambiguous session or a compositor restart fails the collection. Use
`--require-desktop-coverage` with the pinned matrix to evaluate the receipts.

The probe selects Mesa Venus by the session render node, checks native
Wayland presentation support and draws 16 FIFO frames at 640×480. It
recreates the swapchain at 512×384 and draws 16 more. Each frame requires
a separate compositor presentation confirmation before the next submit.
The probe requires transfer source support for BGRA8 swapchain images.
Before presenting each image it copies nine color samples from its own
render target. After the submission fence signals it checks the samples
against the expected pattern and records them with the presentation feedback.
Each frame uses all nine colors. The palette stride changes after each
nine-frame cycle, so all 32 patterns are distinct across the resize.
A discarded frame, a close request or the 45-second timeout fails the run.

CI runs `tests/graphics-wsi-readback.c` twice with Mesa software Vulkan.
The first run uses ordinary offscreen images. The `--headless` run creates
a `VK_EXT_headless_surface` swapchain, acquires images, waits and signals
semaphores, submits 32 presents and checks 288 pre-presentation samples
per mode. It alternates between 641×479 and 513×385 using `oldSwapchain`.
During the first two replacements the test holds one acquired image from
each generation with separate semaphores. It presents the last old frame
before the first new frame and verifies both patterns. The third replacement
destroys the retired chain before acquiring the next image. FIFO is required. The test also exercises mailbox, immediate
and relaxed FIFO when advertised. Neither run needs a desktop. Hardware
sharing, compositor feedback and visible pixels require separate evidence.

After normal session retirement, keep the receipt beside the lifecycle
evidence and run the following from the repository root:

```sh
python3 scripts/check-graphics-runs.py --require-wayland-unique-frames "$EVIDENCE"
```

For mixed release plans use `"wayland": true, "wayland_unique_frames": true`
to require 288 matching samples across 32 distinct patterns. The older
`wayland_readback` and `--require-wayland-readback` checks also accept
288 matching samples from the original nine-pattern sequence. Historical feedback-only receipts still
qualify for `--require-wayland` and cases with only `"wayland": true`.
Add `desktop_processes` to require evidence of a particular compositor.
With one compositor, add `"wayland_session": true` and prepare with
`--probe-dir` to pin `wayland-session.py` as well. Save both records from
the same invocation. The desktop and Wayland receipts must agree on the
collector hash. Older separately collected receipts remain usable for
cases without this requirement.
Keep KMS/X11 cases separate unless all stages ran in one session. The
Wayland stage does not capture desktop pixels or verify final window
colors. The KMS/X11 pattern checks require separate observations.
