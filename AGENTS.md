# Public shell contributor guide

- `core/`, `host/`, and `gui/` contain the public desktop orchestration, Windows launcher, and shared frontend. `abi-sdk/` and `include/` define the public integration interfaces.
- `community/`, `scripts/`, and `.github/` contain packaging and build tooling. `kernel-modules/` contains separately distributed kernel sources. Public integration fixtures and tests live in `integration/` and `tests/`.
- Build on Windows with the pinned Rust toolchain, MSVC x64, and the Windows SDK. Run `cargo fmt --all -- --check`, `cargo test --locked --target x86_64-pc-windows-msvc`, and `python3 scripts/check-licenses.py`. See [development](docs/DEVELOPMENT.md) for packaging with `build.cmd`.
- Keep public changes focused. Use English for repository prose and commit messages, preserve license notices, and report the checks run.
- The core Host/Guest transport and rendering components are supplied as precompiled closed-source binaries. Public shell changes must preserve and use their public contract interfaces.
- Treat this guide and every repository-tracked `AGENTS.md` as public. Include only
  public contracts and contributor guidance. Keep private repository names and paths,
  developer-specific absolute paths, unpublished implementation details, internal test
  or acceptance records, and credentials out of these files. Review the diff for those
  details whenever editing agent guidance.

## Windows standard-user operation

WSX must run under a standard Windows account on a supported, already configured
WSL 2 system. This requirement takes precedence over new features, performance
optimizations, and compatibility changes. It covers installation, first launch,
normal operation, session switching, shutdown, updates, and failure recovery.

Do not request UAC elevation or depend on Windows administrator privileges,
Hyper-V Administrators membership, or administrator provisioning specific to
WSX. Do not delegate privileged work to a Windows service, driver, scheduled
task, or helper to bypass this requirement. Controlled Linux Guest root
operations remain permitted within the existing security model.

Verify affected workflows with a standard Windows account that has no delegated
Hyper-V management rights. Check child process tokens and failure paths as well
as successful runs. Report any missing Windows validation explicitly.

Apply the same policy to the CLI, GUI, installers, and launchers. If a runtime
cannot be verified for standard-user operation, fail the affected operation
with an actionable error. Never retry with elevation or direct the user to run
WSX as administrator.
