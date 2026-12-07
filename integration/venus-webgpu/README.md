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
