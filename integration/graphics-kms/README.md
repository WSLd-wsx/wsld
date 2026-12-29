# Desktop-independent DRM and GBM probes

Use an isolated WSX graphics session with an admitted primary node, the shipped
Mesa environment and no desktop. The runner must select its own session's node.
Never assume card numbering or acquire master from another seat.

## Automated two-stage run

Compile the six binaries below into one directory with their documented
names. Launch the runner from the admitted login session using the same
`WSX_DESKTOP_INSTANCE` and `WSX_DRM_CARD` for both stages. Start the Windows
pattern observer in advance. Use a new evidence directory for each run.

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

Build on Linux with libdrm and libgbm development headers.

```sh
cc -std=c11 -Wall -Wextra -Werror $(pkg-config --cflags libdrm) dumb.c -o dumb
cc -std=c11 -Wall -Wextra -Werror $(pkg-config --cflags libdrm gbm) gbm-share.c -o gbm-share $(pkg-config --libs gbm)
./dumb "$WSX_DRM_CARD"
./gbm-share "$WSX_DRM_CARD" 7f57535800000001
```

The modifier above requires the paired EGL profile. Test linear separately with
argument 0 when advertised. A layout must never be silently substituted.
Record the adapter, driver, kernel, module build IDs, Mesa version and negotiated
modifier with each result. A missing device or admission failure is not a pass.

The dumb probe covers the 32x32 depth-24/bpp-32 modesetting probe, padded
framebuffers, bounds, CPU mappings and PRIME lifetime. The GBM probe uses
two independent file descriptions and checks descriptor identity after the
producer closes. Its sync file covers a newly allocated idle buffer only.
Neither probe validates scanout, GPU writes, frame completion or session drain.

## Cross-device GPU readback

Use the render node associated with the admitted primary. No display server
is needed. This test requires the shared non-linear modifier, device-local
image memory and interoperable DMA-BUF and sync-file handles.

```sh
cc -std=c11 -O2 -Wall -Wextra -Werror $(pkg-config --cflags vulkan) vulkan-dmabuf.c -o vulkan-dmabuf $(pkg-config --libs vulkan)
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

## Desktop lifecycle coverage

After a normal desktop close, use the original diagnostic directory containing
the first-frame snapshot, module group and native log. From the repository root
run `python3 scripts/check-graphics-runs.py DIRECTORY...`. The command checks
the selected adapter, kernel CRC report, module files, session identity, fitted
display and ordered retirement receipts. Keep the original evidence locally.

For release comparison, supply `--matrix cases.json`. Each array element must
pin the expected registration (`distro`), adapter implementation (`desktop`),
numeric PCI `vendor` and `device`, full kernel release (`kernel`), virtio-gpu
module SHA-256 (`module`) and Guest manifest SHA-256 (`guest`). Use the release
plan and reviewed artifacts to supply the cases independently of test results.
Missing cases, duplicate sessions and rejected drains fail the check. Without a
matrix the output describes only the supplied runs.

These are local consistency checks. They do not attest to the origin of logs,
identify the Windows executable build, exercise apps, or establish completion
of an individual GPU submission. Keep those checks separate in release review.

## CPU framebuffer scanout

Run only with a dedicated session, an admitted upload worker, and an inactive
card. This test changes the display mode. It refuses active CRTCs and never
requests transfer of DRM master.

```sh
cc -std=c11 -Wall -Wextra -Werror $(pkg-config --cflags libdrm) cpu-scanout.c -o cpu-scanout $(pkg-config --libs libdrm)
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
event and increment the acknowledged FLUSH count. Keep this session alive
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
advertised modifier, pixmap transfer, server
writes, XCB readback and reimport. Vulkan XCB tests 32 FIFO presents with
a real color attachment, swapchain replacement and three XCB pixel checks.

For visual checks set `WSX_PATTERN_MARKER` in the two probe processes to
a file named `wsx-pattern-<instance>` in a dedicated, shared test directory.
Use the canonical lowercase UUID with hyphens and no braces. The file must
not exist at startup. Both probes publish the current test phase in this
file only while displaying their test patterns.

Start `check-window-patterns.ps1` before the first modeset, with `-Receipt`
pointing to the dedicated session's native.json and `-Executable` set to the
independently selected native executable path. Set `-MarkerDirectory` to
the same shared directory on Windows. Leave the client unobscured.
The script checks nine points twice at each of six checkpoints without saving
a screenshot. Keep its JSON as window-patterns.json in the session diagnostic
directory. After normal shutdown, run the lifecycle checker with `--patterns`.
This additionally requires distinct successful native presenters and rejects
a handoff that only received deferred frames. Always check the exit statuses
of the Guest probes too. Client samples alone cannot establish their results.
