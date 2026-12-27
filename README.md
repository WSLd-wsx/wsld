# wsld

**A Linux desktop on Windows, powered by WSL 2 and your GPU.**

`wsld` is the WSX engine and CLI. It installs supported Linux desktop images
into WSL 2, manages their lifecycle, and connects the desktop to a Windows
graphics runtime so it can use the host GPU in a desktop window on Windows.

<p align="center">
  <img src="docs/assets/wsx-omarchy-demo.png" alt="PowerShell and Windows Task Manager beside an Omarchy Hyprland desktop displaying vkmark results">
  <br>
  <strong>Left.</strong> PowerShell runs <code>wsl.exe --version</code> and
  <code>wsld.exe --install wsx-omarchy-4.5.0-r3</code>. Windows Task Manager shows active GPU utilization.
  <br>
  <strong>Right.</strong> WSX Desk Community Edition runs Hyprland with
  <code>Virtio-GPU Venus</code> hardware acceleration and <code>vkmark</code> frame-rate output.
</p>

> **Alpha software:** compatibility and features are changing. Use a test
> environment, keep backups, and do not depend on this build for critical work.
> An available download or successful build does not mean that every desktop,
> GPU or update path has passed acceptance.

## What wsld does

WSX shares the Windows GPU through paired Windows Host, Linux Guest and
kernel-module components. This is not exclusive physical PCIe passthrough.
Hardware acceleration and desktop startup depend on compatible components and
runtime checks. Support varies by GPU, driver, WSL kernel and Linux desktop.

- Finds and installs supported WSX desktop images into new WSL 2 distributions.
- Checks the Windows, WSL and graphics environment before installation, and
  verifies downloaded image and component data.
- Starts, observes and stops supported WSX desktops; fits the desktop to the
  current Windows monitor work area and DPI.
- Provides a Windows manager for viewing WSL distributions and opening a
  terminal. The community command line remains available without the Store
  edition.
- Reuses a verified local image cache when available. Component and kernel
  compatibility are checked separately from a successful image download.

The current catalog focuses on WSX images, including Omarchy-based builds.
CachyOS Plasma has also been exercised as a specific pre-release candidate;
availability and compatibility vary by exact release. `wsld` does not adopt or
convert arbitrary existing WSL installations into WSX desktops. See
[installation](docs/INSTALL.md) and [desktop commands](docs/DISTRO-DESKTOP.md).

## Requirements

- **Windows:** 64-bit Windows on an x86-64 PC, with hardware virtualization
  enabled and WSL 2 available. The installer checks for WSL **3.0.3 or later**.
- **Windows permissions (Community Edition)** — With WSL 2 already configured,
  install and launch a SectionFS desktop from a standard terminal under the
  Windows account that will own the distribution. WSX prefers a standard user graphics process and can retain
  the caller's level when restricted launch is unavailable. Desktop startup
  does not request elevation. The same account can run `wsx.exe -t <distribution>`
  or `--terminate <distribution>` without elevation to stop the desktop and all
  processes in that distribution. Enabling Windows features or setting up WSL
  itself can require administrator access.
- **Graphics:** a Windows GPU and driver with the Vulkan capabilities required by
  the selected WSX graphics path, plus a compatible WSL kernel, WSX modules and
  matching Host/Guest components. The current desktop requires Vulkan
  `dynamicRendering` for both zero-copy and staging-copy.
  `wsld.exe --check-environment` and the installer check this feature on the
  active display adapter before any rootfs download.
- **CPU:** image requirements vary. For example, the recorded CachyOS Plasma
  candidate requires x86-64-v3; WSX checks declared requirements before import.
- **Desktop manager:** Microsoft Edge WebView2 Runtime is required for the GUI.
  The package does not install it automatically.
- **Storage and network:** a local fixed drive with enough free space for the
  download, extracted image and WSL virtual disk, plus internet access to obtain
  the release metadata and image. Space requirements vary by image.

Install or update WSL using Microsoft's instructions, then restart Windows if
its setup asks you to. Open a standard PowerShell window, change
to the extracted WSX directory, and run:

```powershell
wsl.exe --version
.\wsld.exe --check-environment
```

The environment check reports observed prerequisites; it does not guarantee a
successful desktop session or replace a hardware acceptance test.

## Author-tested environments

The project has been tested on the author's Windows/WSL environments, with
results limited to the specific builds and operations recorded in the project:

| Hardware | Recorded observations |
| --- | --- |
| Intel Iris Xe integrated graphics | A CachyOS Plasma candidate displayed a desktop with mouse and keyboard; an Omarchy candidate also has a recorded zero-copy desktop lifecycle. |
| NVIDIA GeForce RTX 3080 Ti | Omarchy candidate desktop and selected graphics lifecycle tests were exercised on the active NVIDIA adapter. |
| Intel Core i5-11320H, eight logical processors | CPU and image-admission checks were exercised; those checks alone did not install an image or test a desktop. |

These are observations from different recorded tests, not a compatibility matrix
or a guarantee for the latest build. AMD GPUs, different drivers, mixed-GPU
systems and untested Windows/WSL versions need independent validation. See
[project status](docs/STATUS.md), [CachyOS integration](docs/ADR-012.md) and
[CPU compatibility](docs/CPU-COMPATIBILITY.md).

## Community Edition: download and use

1. **Download the release files.** Select a Community Edition release on
   [GitHub Releases](https://github.com/WSLd-wsx/wsld/releases). During alpha,
   candidates may appear under **Pre-release**. Download
   `wsx-community-windows-x64.zip`, `wsx-community-materials.zip` and
   `SHA256SUMS` from the **same release**.

2. **Verify and extract.** Run this command in the download directory or provide
   the full path to the ZIP.

   ```powershell
   Get-FileHash .\wsx-community-windows-x64.zip -Algorithm SHA256
   ```

   Compare the hash with the corresponding line in `SHA256SUMS` and repeat for
   the materials ZIP, which contains component notices and source evidence.
   Extract the Windows ZIP to a local fixed drive. Keep the extracted files and
   directories together because the paired runtime needs more than the executables.

3. **Check the environment.** Open a standard Command Prompt or PowerShell
   window using the Windows account that will own the WSL distribution.
   Change to the extracted directory and run the environment check.

   ```powershell
   .\wsld.exe --check-environment
   ```

   Use that terminal for installation. After installation you can start the
   SectionFS desktop from a regular terminal or open `wsxdesk.exe` from Explorer.

4. **Choose and install an image.** List eligible stable desktop images and
   install Omarchy.

   ```powershell
   .\wsld.exe -l -o
   .\wsld.exe --install wsx-omarchy
   ```

   The install command chooses the newest eligible stable Omarchy image. If the
   stable catalog is empty, there may be no eligible stable image yet; check the
   [rootfs Releases](https://github.com/WSLd-wsx/wsx-rootfs/releases) page for an
   available pre-release instead. Use the exact tag
   shown by the catalog to select a specific version. A pre-release requires its
   exact published tag and `--pre-release`:

   ```powershell
   .\wsld.exe --install --pre-release <EXACT_RELEASE_TAG>
   ```

   Installation imports a new WSL distribution and normally continues to first
   launch. Follow the local terminal prompts to create the Linux account. Use
   `--no-launch` to import without starting it, or `--check` to check release
   metadata without downloading or importing. If first launch fails after import,
   resume with the distribution name instead of reinstalling.

5. **Manage the desktop.** Find the actual distribution name in WSL and use it
   to launch the desktop, check status, fit the window or stop the session.

   ```powershell
   wsl.exe -l -v
   .\wsld.exe -d "DISTRO_NAME"
   .\wsld.exe -d "DISTRO_NAME" desktop status
   .\wsld.exe -d "DISTRO_NAME" desktop fit
   .\wsld.exe -d "DISTRO_NAME" desktop stop
   ```

   Replace `DISTRO_NAME` with the value in WSL's **NAME** column; quote names
   containing spaces. `desktop stop` stops the WSX desktop. For the separate
   WSL distribution termination command, run `wsld.exe --help`.

`wsld.exe` and `wsx.exe` are equivalent command-line entry points, so the same
commands also work with `.\wsx.exe`. Run `--help` for available commands and
see [installation details](docs/INSTALL.md) for exact versions, caching and
recovery behavior.

## Community GUI

Launch `wsxdesk.exe` from the extracted package to open the WSX manager. Its
community interface shows registered WSL distributions and their running state,
identifies verified WSX desktops, refreshes the inventory, and opens a terminal
for a selected distribution. It also shows the CLI command when an action requires
the Store edition.

Community desktop installation and desktop launch use the CLI described above;
one-click installation and desktop launch in the manager are Pro features of the
Store edition. The GUI and GPU desktop are different components: a visible manager
window does not establish that a Linux desktop or GPU path has passed validation.

## Alpha status and planned work

The alpha is being updated frequently. Areas under active development and
validation include broader GPU and driver coverage, additional WSL kernel and
Linux desktop combinations, more complete display and lifecycle testing, and
improvements to installation, recovery and desktop management. Exact features
and availability may change between builds; consult release notes and
[project status](docs/STATUS.md) for the scope of each candidate.

Please report reproducible issues with the WSX version, Windows and WSL versions,
GPU and driver, image tag, command and relevant error output. Remove passwords,
tokens and other personal information before sharing logs. During this rapid
alpha phase, **pull requests are temporarily not being accepted**; issue reports
and feedback are welcome.

## Licenses and binary terms

**Repository source.** Original WGY-owned material in this repository is licensed under the
[Business Source License 1.1](LICENSE), with a noncommercial production-use
grant and an Apache-2.0 Change License after the applicable Change Date. BSL is
source-available and is not an OSI-approved open-source license. See
[licensing scope](LICENSING.md), [NOTICE](NOTICE) and
[third-party notices](THIRD-PARTY-NOTICES.md) for exceptions and retained rights.

**Precompiled components.** The proprietary, precompiled WSX Host and Guest components have separate binary
terms. The community grant permits authorized recipients to use them free for
noncommercial purposes; it restricts redistribution, modification and reverse
engineering, subject to the terms and applicable law. The complete
`WSX-PRODUCT-TERMS.md` is provided with the Host and Guest materials in the
community package. Those terms do not remove or narrow applicable third-party
license rights. Kernel modules, their source materials, and other third-party
components retain their own licenses and notices.

## WSX Desk and Pro

[WSX Desk](https://wsxdesk.com) is the commercial Microsoft Store edition built
on the `wsld` engine, with a separately maintained proprietary Store backend.
Its planned Pro experience includes one-click installation and launching of
verified WSX desktops from the manager, together with Store licensing and
purchase integration. The Store edition and its Pro entitlement are subject to
separate terms; Store availability and entitlement behavior depend on the
actual published product and have not been established by a community build.

## Development

For source builds, architecture and the current acceptance scope, see
[development](docs/DEVELOPMENT.md), [edition builds](docs/EDITION-BUILDS.md)
and [project status](docs/STATUS.md). The Community and Store editions are
built separately. Building the source does not by itself establish component
license completeness, Windows desktop acceptance or release readiness.

Copyright © 2026 WGY ([wgy-wsx](https://github.com/wgy-wsx)); contact:
[wgy@wsxdesk.com](mailto:wgy@wsxdesk.com).
