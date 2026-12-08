# Development and evidence

Core builds do not require sibling repositories. Product packaging requires
explicitly supplied graphics and Guest component inputs; a sibling checkout is
not a substitute for those inputs or a runtime dependency.

Use native Windows Rust 1.95.0, x86_64-pc-windows-msvc, Visual Studio x64 tools
and Windows SDK. `build.cmd -Evidence <unused path> [-Toolchain <Rust directory>]`
requires `-GraphicsReference` (one or more verified bundle directories) for
product packages, and uses an isolated NTFS cache
under TEMP, overridable with WSX_BUILD_CACHE. Core Cargo builds remain independent
of component bundles. Sources
may reside on WSL; Cargo output and registry SQLite must reside on NTFS. Cache
contents are disposable development prerequisites, never deployment dependencies.
Display and Vulkan identity queries are compiled into Core and run through an
isolated invocation of the same product executable.
Both builds use lockfiles. No Node, Python or gh is needed by the product.

Public: cargo test --locked --target x86_64-pc-windows-msvc; build.cmd archives
one PE under three names and rejects differing hashes. Pro builds independently
and consumes ../wsld/abi-sdk at the fixed SDK package version. Its SDK validation
checks the shared authoritative header/source digest. Package the resulting DLL
beside the public EXEs in a fresh local NTFS test directory; the GUI deliberately
rejects UNC paths. Archive logs, PE imports/exports, hashes and screenshots back
into each repository's artifacts directory. Do not run existing deployments.

Acceptance-only code is selected by explicit Cargo features. Keep diagnostic
counting tasks distinct from real operations. Never claim Windows, GUI, WSL or
GPU acceptance based on source assertions or simulated fixtures. Timeouts preserve
processes and logs instead of force-killing them into a passing result.

The public dependency notices and their exact-version inventory are documented in
[licensing scope](../LICENSING.md) and [third-party notices](../THIRD-PARTY-NOTICES.md).
Run `python3 scripts/check-licenses.py` after changing dependencies. The Windows
build copies the public notices beside the three unchanged copies of the PE.
External graphics, toolchain runtime and WebView2 deployment terms still require
their own distribution review before shipping.
Tauri/Wry declare MIT OR Apache-2.0, Tao Apache-2.0, webview2-com MIT in the
inspected pinned baseline. This is not a complete transitive audit or acceptance
of WebView2 redistribution terms. No runtime auto-installer is included.

## Community graphics pairing

The Community release audit requires the EGL-compatible opaque modifier in the
zero-copy Native pair and ABI 2 in every packaged kernel group. Publish the
updated Native runtime and rebuild the kernel-module release before running
the Community release workflow. Core still negotiates the original modifier
with older verified components and uses the available linear path when needed.

## Graphics acceptance

Use the Vulkan CTS as the main driver test. Qualify Guest/Host image and
semaphore sharing and Windows presentation separately, then run browser
smoke tests. See the [graphics acceptance procedure](../integration/venus-webgpu/README.md#graphics-acceptance).

## Guest protocol regression

See [ADR 013](ADR-013.md) for the current wire boundary and evidence.
`tests/test_guest_boundary.py` checks Core/Native rejection and delegation without
WSL side effects. Rootfs conformance, declaration, staging and schema tests remain
in its independent checkout. They are development checks only; the public Core
checkout still builds independently. Do not test a new protocol by modifying a
running image or reinterpret fixture success as GPU acceptance.

## GUI diagnostics

`wsxdesk.exe` detaches from its console at startup; CLI entry points retain their
normal console and redirection. GUI diagnostic output is discarded by default.
Set `WSX_GUI_LOG` to an absolute writable file path before launching Desk to
append GUI diagnostic output to that file. A
console-subsystem executable can briefly show a console before it detaches.
Startup errors are shown in a message box. WSL inventory captures bounded query
output in memory rather than creating discovery logs at every refresh.

Desktop operation journals and Native Host lifecycle evidence are retained
separately: they support recovery and retirement checks and must not be removed
or disabled as ordinary diagnostic logging. WebView2 controls its own cache.

### Locally tested Community releases

Build on your local Windows installation with Rust 1.95.0 and the MSVC
toolset and Windows SDK versions selected for the `windows-2022` runner.
The local and runner Windows versions are recorded in release provenance.
Provide Ubuntu 24.04 x86-64 with Docker for the Linux build inputs. Use a
clean checkout of the exact `main` commit to release.
The Windows runner and the local VM both call
`scripts/build-community-package.ps1`. The script builds the CLI and GUI,
runs the same test and package audits, and writes the toolchain receipt in
the build evidence directory.

Prepare inputs locally with the same recipes as CI:

- Build the service image with `sudo bash scripts/build-service-image.sh OUTPUT`
  after installing `debootstrap` and `debian-archive-keyring`. Build the guest
  driver with `bash scripts/build-community-venus.sh OUTPUT`.
- Download the selected `wsx-runtime.zip` from the private Host release and
  extract it with `scripts/extract-community-runtime.py`. Download the kernel
  assets from the chosen published release, stage the stable subset with
  `scripts/stage-kernel-assets.py --wsl-stable`, and use
  `scripts/collect-community-kernel-evidence.py` to produce the evidence ZIP and
  source links. Use the paths and arguments in the Community workflow.
- Run `scripts/build-community-package.ps1` with the selected source commit,
  intended release version, asset tags, and the paths produced above. Use
  its Windows ZIP for local functional acceptance.

After acceptance, record the tested inputs with the same paths. This example
runs from the clean source root in PowerShell:

```powershell
$lock = python scripts/community-build-inputs.py --source . --evidence $Evidence `
  --runtime $RuntimeZip --host-tag $HostTag --kernel-tag $KernelTag `
  --kernel-modules "$RuntimeRoot/runtime/kernel-modules" --service $Service `
  --venus $Venus --package "$Package/wsx-community-windows-x64.zip"
if ($LASTEXITCODE -ne 0) { throw 'Cannot record the tested build inputs' }
$lock | Set-Content -Encoding utf8 tested-community-inputs.json
gh workflow run community-release.yml --ref main -f release=true -f "tested_inputs=$lock"
```

The publishing run uses the dispatched commit and the recorded Host and kernel
tags. It compares the executable version, toolchain, dependency inventories,
component digests, and package file layout before publishing. It records both
the local test ZIP digest and the separate remote ZIP digest in release
provenance. Changes to a package mirror or an installed toolchain can cause
the input check to fail. Reproduce the tested inputs or validate a new local
build before submitting its record. This check establishes build input parity.
Desktop and device behavior is covered by the functional acceptance performed
on the local package and the tests executed during the remote build.

### Independent Community runtime updates

After upgrading once to a Core build that supports local runtime validation,
download the Community `wsx-runtime.zip` from the project release channel.
Stop active desktop owners and the Community launcher, then extract the
runtime ZIP into a new directory with `scripts/extract-community-runtime.py`.
In a copy of the Community installation, replace these directories as complete
sets from the extracted `runtime` directory:

- `graphics/product`
- `guest-adapters`
- `licenses/native-host` and `licenses/guest-adapters`

Launch the copied installation with its existing EXEs. Keep the previous
installation for rollback. Core validates the component hashes against the
local manifests and checks the ABI and required capabilities. The hashes
detect corruption and mixed components. Trust the identified project release
as the source of the ZIP.

The operation leaves kernel modules, WSX-Service, and the Guest Venus driver
in place. Update those separately if their compatibility requirements change.
Community release builds still check and record their exact build inputs.
