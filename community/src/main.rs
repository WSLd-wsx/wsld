//! Community edition integration slice: one binary, three executable names.
use std::{env, process::ExitCode, sync::Arc};
#[cfg(windows)]
use wsx_community_slice::elevation;

const GUI_EXECUTABLE: &str = "wsxdesk.exe";

fn main() -> ExitCode {
    let is_gui = env::current_exe().ok().and_then(|path| path.file_name().map(|name| name.to_string_lossy().eq_ignore_ascii_case(GUI_EXECUTABLE))).unwrap_or(false);
    let result = (|| -> Result<(), String> {
        let path = env::current_exe().map_err(|e| e.to_string())?;
        let name = path.file_name().and_then(|s| s.to_str()).unwrap_or("").to_ascii_lowercase();
        let args: Vec<_> = env::args().skip(1).collect();
        #[cfg(windows)]
        if matches!(name.as_str(), "wsld.exe" | "wsx.exe") {
            check_distribution(&args)?;
        }
        #[cfg(windows)]
        match name.as_str() {
            "wsld.exe" | "wsx.exe" if cli_requires_administrator(&args)? => {
                if !elevation::is_elevated()
                    .map_err(|error| format!("Cannot check Windows elevation: {error}"))?
                {
                    return Err(
                        "This command requires administrator rights. Open Command Prompt or PowerShell with Run as administrator, then run the command again."
                            .into(),
                    );
                }
            }
            _ => {}
        }
        match name.as_str() {
            "wsld.exe" | "wsx.exe" => wsx_host::execute_cli(&args),
            GUI_EXECUTABLE if args.is_empty() => wsx_community_slice::run_gui(Arc::new(wsx_community_slice::CommunityEdition), None),
            GUI_EXECUTABLE => Err("GUI entry accepts no mode switches".into()),
            _ => Err("Unknown executable name".into()),
        }
    })();
    match result { Ok(()) => ExitCode::SUCCESS, Err(e) => { eprintln!("{e}"); if is_gui { wsx_community_slice::report_gui_error(&e); } ExitCode::FAILURE } }
}

#[cfg(windows)]
fn check_distribution(args: &[String]) -> Result<(), String> {
    if !matches!(args.first().map(String::as_str), Some("-d" | "--distribution")) {
        return Ok(());
    }
    if args.len() == 1 {
        wsx_core::desktop::distro::default_name()?;
        return Ok(());
    }

    let (name, _) = wsx_core::desktop::distro::parse(args)?;
    let registrations = wsx_core::platform::registration::list()?;
    if !registrations.iter().any(|entry| entry.name.eq_ignore_ascii_case(name)) {
        return Err(format!(
            "WSL distribution {name:?} is not registered for this Windows user. Run wsld.exe -l -v to list available distributions."
        ));
    }
    Ok(())
}

#[cfg(windows)]
fn cli_requires_administrator(args: &[String]) -> Result<bool, String> {
    if wsx_host::is_list_command(args) {
        return Ok(false);
    }
    if matches!(args.first().map(String::as_str), Some("-d" | "--distribution" | "-t" | "--terminate" | "--install" | "--check-environment")) {
        return wsx_host::requires_administrator(args);
    }
    Ok(match args {
        [] => false,
        [flag, kind] if flag == "--internal-graphics-identity" && matches!(kind.as_str(), "display" | "vulkan") => false,
        [flag] if matches!(flag.as_str(), "--help" | "-h" | "help" | "--version") => false,
        _ => true,
    })
}

#[cfg(all(windows, test))]
#[test]
fn install_inspection_uses_shared_cli_policy() {
    for (args, required) in [
        (vec!["-t"], false),
        (vec!["--terminate"], false),
        (vec!["--check-environment"], false),
        (vec!["--internal-graphics-identity", "display"], false),
        (vec!["--internal-graphics-identity", "vulkan"], false),
        (vec!["--internal-graphics-identity", "unknown"], true),
        (vec!["--install", "WSX-omarchy", "--check"], false),
        (vec!["--install", "wsx-cachyos-261123"], !wsx_core::desktop::sectionfs_desktop()),
        (vec!["--install", "WSX-omarchy", "--no-launch"], false),
    ] {
        let args = args.into_iter().map(String::from).collect::<Vec<_>>();
        assert_eq!(cli_requires_administrator(&args), Ok(required), "{args:?}");
    }
    let invalid = ["--install", "--check"].map(String::from);
    assert!(cli_requires_administrator(&invalid).unwrap_err().starts_with("Usage:"));
}
