use std::{thread, time::Duration};

pub fn requires_administrator(args: &[String]) -> Result<bool, String> {
    requires_administrator_with(args, wsx_core::desktop::sectionfs_desktop)
}

fn requires_administrator_with(
    args: &[String],
    sectionfs: impl FnOnce() -> bool,
) -> Result<bool, String> {
    use wsx_core::desktop::distro::{parse, Command};
    match args.first().map(String::as_str) {
        Some("--install") => {
            // WSL import belongs to the caller. Only an immediate desktop
            // launch needs the same transport check as a standalone -d.
            let (_, _, check, no_launch) = parse_install(&args[1..])?;
            Ok(!check && !no_launch && !sectionfs())
        }
        Some("-t" | "--terminate") => Ok(args.len() == 2 && !sectionfs()),
        Some("-d" | "--distribution") if args.len() == 1 => Ok(!sectionfs()),
        Some("-d" | "--distribution") => {
            let (_, command) = parse(args)?;
            Ok(match command {
                Command::Launch
                | Command::Fit
                | Command::Terminate
                | Command::Stop
                | Command::Start { check: false, .. } => !sectionfs(),
                _ => false,
            })
        }
        Some("candidate") => Ok(args.get(1).is_some_and(|operation| {
            matches!(
                operation.as_str(),
                "import-test" | "desktop-start" | "desktop-retry" | "desktop-stop"
            )
        })),
        _ => Ok(false),
    }
}

pub fn execute(args: &[String]) -> Result<(), String> {
    if let [flag, kind] = args {
        if flag == "--internal-graphics-identity" {
            return wsx_core::graphics_identity_probe(kind);
        }
    }
    if args
        .first()
        .is_some_and(|s| s == "-t" || s == "--terminate")
    {
        return terminate(args);
    }
    if args
        .first()
        .is_some_and(|s| s == "-d" || s == "--distribution")
    {
        let default_args;
        let actual_args = if args.len() == 1 {
            default_args = vec![args[0].clone(), wsx_core::desktop::distro::default_name()?];
            default_args.as_slice()
        } else {
            args
        };
        let (distro, command) = wsx_core::desktop::distro::parse(actual_args)?;
        let launch = command == wsx_core::desktop::distro::Command::Launch;
        let result = if launch {
            wsx_core::first_run::launch(distro, None)?
        } else {
            wsx_core::desktop::distro::execute(distro, command)?
        };
        if launch {
            println!("Desktop started: {distro}");
        } else {
            println!("{result}");
        }
        return Ok(());
    }
    if args.first().is_some_and(|s| s == "--install") {
        let (request, channel, check, no_launch) = parse_install(&args[1..])?;
        let result = if check {
            wsx_core::install::check(request, channel)?
        } else {
            wsx_core::install::run(request, channel, no_launch)?
        };
        if check {
            println!("{result}");
        } else {
            let name = result["distro_name"]
                .as_str()
                .ok_or("Installation result lacks distro name")?;
            if no_launch {
                println!("Installation completed: {name}");
            } else {
                println!("Installation and desktop startup completed: {name}");
            }
        }
        return Ok(());
    }
    if args.first().is_some_and(|arg| arg == "service") {
        use wsx_core::desktop::ServiceCommand;
        let command = match &args[1..] {
            [operation] if operation == "status" => ServiceCommand::Status,
            [operation] if operation == "verify" => ServiceCommand::Verify,
            [operation] if operation == "upgrade" => ServiceCommand::Upgrade,
            [operation, image, flag, sha256] if operation == "install" && flag == "--sha256" => {
                ServiceCommand::Install {
                    image: std::path::Path::new(image),
                    sha256,
                }
            }
            _ => return Err(
                "Usage: wsld.exe service status | verify | install IMAGE --sha256 SHA256 | upgrade"
                    .into(),
            ),
        };
        println!("{}", wsx_core::desktop::service(command)?);
        return Ok(());
    }
    if let Some(verbose) = local_list_mode(args) {
        return list_local(verbose);
    }
    match args {
        [s] if s == "--check-environment" => println!("{}", wsx_core::install::check_environment()?),
        [] => help(),
        [s] if matches!(s.as_str(), "--help" | "-h" | "help") => help(),
        [s] if s == "--version" => println!("WSX Core 0.2.0-dev (ABI 2)"),
        [s] if s == "timezone" => println!("{}", wsx_core::timezone::system_iana()?),
        [action, operation, id, flag, directory] if action == "candidate" && operation == "desktop-restart-check" && flag == "--reference-runtime" => {
            println!("{}",wsx_core::desktop::restart_candidate(id,std::path::Path::new(directory),false,true)?);
        }
        [action, operation, id, flag, directory, consent] if action == "candidate" && operation == "desktop-start" && flag == "--reference-runtime" && consent == "--reload-retired-owner" => {
            println!("{}",wsx_core::desktop::restart_candidate(id,std::path::Path::new(directory),true,false)?);
        }
        [action, operation, id, flag, directory] if action == "candidate" && operation == "desktop-start" && flag == "--reference-runtime" => {
            println!("{}", wsx_core::desktop::start_candidate(id, std::path::Path::new(directory))?);
        }
        [action, operation, id, flag, directory] if action == "candidate" && operation == "desktop-retry" && flag == "--reference-runtime" => {
            println!("{}", wsx_core::desktop::retry_candidate(id, std::path::Path::new(directory))?);
        }
        [action, operation, id] if action == "candidate" && (operation == "desktop-status" || operation == "desktop-stop") => {
            println!("{}", wsx_core::desktop::control(id, operation == "desktop-stop")?);
        }

        [action, operation, path, kernel] if action == "graphics" && operation == "verify-reference" => {
            println!("{}", wsx_core::graphics::verify_reference(std::path::Path::new(path),kernel)?);
        }
        [action, operation, auto, staging] if action == "graphics" && operation == "diagnose-gpu-copy" => {
            let read = |name: &str| -> Result<String, String> {
                use std::io::Read;
                let file = std::fs::File::open(name).map_err(|e| format!("Open GPU proof: {e}"))?;
                let mut bytes = Vec::new();
                file.take(65537).read_to_end(&mut bytes).map_err(|e| format!("Read GPU proof: {e}"))?;
                if bytes.len() > 65536 { return Err("GPU proof exceeds size limit".into()); }
                String::from_utf8(bytes).map_err(|e| format!("Invalid GPU proof encoding: {e}"))
            };
            println!("{}", wsx_core::graphics_diagnostics::synthetic_gpu_copy_report(&read(auto)?, &read(staging)?)?);
        }
        [action, operation, paths, devices, probe] if action == "graphics" && operation == "diagnose-capabilities" => {
            let read = |name: &str| -> Result<serde_json::Value, String> {
                use std::io::Read;
                let file = std::fs::File::open(name).map_err(|e| format!("Open graphics observation: {e}"))?;
                let mut data = Vec::new();
                file.take(1024 * 1024 + 1).read_to_end(&mut data).map_err(|e| format!("Read graphics observation: {e}"))?;
                if data.len() > 1024 * 1024 { return Err("Graphics observation exceeds size limit".into()); }
                serde_json::from_slice(&data).map_err(|e| format!("Invalid graphics observation: {e}"))
            };
            let selected = wsx_core::graphics::select_active_adapter(&read(paths)?, &read(devices)?)?;
            println!("{}", wsx_core::graphics_diagnostics::staging_prerequisite_report(&selected, &read(probe)?)?);
        }
        [action, operation, paths, devices] if action == "graphics" && (operation == "select-adapter" || operation == "diagnose-adapter") => {
            let read = |name:&str| -> Result<serde_json::Value,String> {
                let data=std::fs::read(name).map_err(|e|format!("Read adapter observation: {e}"))?;
                if data.len()>1024*1024{return Err("Adapter observation exceeds size limit".into());}
                serde_json::from_slice(&data).map_err(|e|format!("Invalid adapter observation: {e}"))
            };
            let paths = read(paths)?;
            let devices = read(devices)?;
            if operation == "diagnose-adapter" {
                println!("{}", wsx_core::graphics_diagnostics::adapter_report(&paths, &devices));
            } else {
                println!("{}",wsx_core::graphics::select_active_adapter(&paths,&devices)?);
            }
        }
        [s] if s == "list" || s == "status" => println!("{}", wsx_core::inventory()?),
        _ if is_online_list(args) => {
            let executable = std::env::current_exe().map_err(|e| e.to_string())?;
            let launcher = executable.file_name().and_then(|name| name.to_str()).ok_or("Invalid executable name")?;
            let result = wsx_core::release::online()?;
            println!("{:<28} {:<20} INSTALL COMMAND", "DISTRIBUTION", "VERSION");
            let mut rows = Vec::new();
            for row in result["releases"].as_array().ok_or("Invalid release catalog")? {
                let version = row["version"].as_str().ok_or("Invalid version")?;
                let tag = row["tag"].as_str().ok_or("Invalid tag")?;
                rows.push((tag, online_row(Some(launcher), tag, version)?));
            }
            for row in result["rejected"].as_array().ok_or("Invalid release catalog")? {
                if let Some(version) = row["pending_version"].as_str() {
                    let tag = row["tag"].as_str().ok_or("Invalid tag")?;
                    rows.push((tag, online_row(None, tag, version)?));
                    continue;
                }
                eprintln!("Unavailable {}: {}", row["tag"].as_str().unwrap_or("unknown"), row["reason"].as_str().unwrap_or("unknown error"));
            }
            rows.sort_by_key(|(tag, _)| *tag);
            for (_, line) in rows {
                println!("{line}");
            }
        }
        [s] if s == "catalog" => println!("{}", wsx_core::catalog::distributions()),
        [action, operation, tag, flag] if action == "candidate" && flag == "--token-stdin" && (operation == "show" || operation == "fetch") => {
            use std::io::Read;
            let mut bytes=Vec::new();
            std::io::stdin().lock().take(4097).read_to_end(&mut bytes).map_err(|e|format!("Read authentication token: {e}"))?;
            if bytes.len()>4096 {return Err("Authentication token exceeds limit".into());}
            let token=std::str::from_utf8(&bytes).map_err(|_|"Authentication token must be UTF-8")?.trim();
            if token.is_empty(){return Err("Authentication token is required".into());}
            let result=if operation=="show" {wsx_core::candidate::show(tag,Some(token))?} else {wsx_core::candidate::fetch(tag,Some(token))?};
            println!("{result}");
        }
        [action, operation, tag] if action == "candidate" && (operation == "show" || operation == "fetch") => {
            let result=if operation=="show" {wsx_core::candidate::show(tag,None)?} else {wsx_core::candidate::fetch(tag,None)?};
            println!("{result}");
        }
        [action, operation, tag, flag, limit] if action == "candidate" && operation == "unpack" && flag == "--max-tar-bytes" => {
            let limit=limit.parse::<u64>().map_err(|_|"Invalid tar byte limit")?;
            println!("{}",wsx_core::candidate::unpack(tag,limit)?);
        }
        [action, operation, tag, flag, limit] if action == "candidate" && operation == "import-test" && flag == "--max-tar-bytes" => {
            let limit=limit.parse::<u64>().map_err(|_|"Invalid tar byte limit")?;
            println!("{}",wsx_core::import::candidate_test(tag,limit)?);
        }
        [s, tag, directory, pin] if s == "import-local-ubuntu" => println!("{}",
            wsx_core::import::local_ubuntu_image(tag, std::path::Path::new(directory), pin)?),
        [s, directory] if s == "verify-release" => println!("{}", wsx_core::catalog::verify_directory(std::path::Path::new(directory))?),
        [s, request, index] if s == "resolve" => println!("{}", wsx_core::catalog::resolve_file(request, std::path::Path::new(index))?),
        [s, _id] if s == "start" || s == "stop" => return Err("Desktop lifecycle blocked: no admitted distributable Windows host/kernel/input closure; existing owners were not touched".into()),
        [s, n] if s == "diagnostic-task" => {
            let steps = n.parse().map_err(|_| "Invalid diagnostic steps")?;
            let tasks = wsx_core::tasks::Tasks::default();
            let id = tasks.start(steps, 0).map_err(|_| "Diagnostic steps must be between 1 and 100")?;
            while tasks.query(id).map_err(|e| format!("Diagnostic query: {e:?}"))?.state == wsx_core::tasks::State::Running { thread::sleep(Duration::from_millis(2)); }
            tasks.release(id).map_err(|e| format!("Diagnostic release: {e:?}"))?;
            println!("Diagnostic task complete; no installation performed");
        }
        _ => return Err("Invalid CLI arguments; see --help".into()),
    }
    Ok(())
}
fn is_list(arg: &str) -> bool {
    matches!(arg, "-l" | "--list")
}

fn is_verbose(arg: &str) -> bool {
    matches!(arg, "-v" | "--verbose" | "-verbose")
}

fn local_list_mode(args: &[String]) -> Option<bool> {
    match args {
        [flag] if is_list(flag) => Some(false),
        [a, b] if (is_list(a) && is_verbose(b)) || (is_verbose(a) && is_list(b)) => Some(true),
        _ => None,
    }
}

fn online_row(launcher: Option<&str>, tag: &str, version: &str) -> Result<String, String> {
    let name = tag
        .get(..tag.len().saturating_sub(version.len()))
        .and_then(|prefix| prefix.strip_suffix('-'))
        .ok_or("Invalid release tag")?;
    Ok(match launcher {
        Some(exe) => format!("{name:<28} {version:<20} {exe} --install {tag}"),
        None => format!("{name:<28} {version}"),
    })
}

fn is_online_list(args: &[String]) -> bool {
    let is_online = |arg: &str| matches!(arg, "-o" | "--online");
    matches!(args, [a, b] if (is_list(a) && is_online(b)) || (is_online(a) && is_list(b)))
}

pub fn is_list_command(args: &[String]) -> bool {
    local_list_mode(args).is_some() || is_online_list(args)
}

fn list_local(verbose: bool) -> Result<(), String> {
    let mut args = vec!["--list"];
    if verbose {
        args.push("--verbose");
    }
    let code = run_wsl(&args)?;
    if code == 0 {
        Ok(())
    } else {
        Err(format!("wsl.exe exited with code {code}"))
    }
}

fn terminate(args: &[String]) -> Result<(), String> {
    if args.len() != 2 || args[1].is_empty() {
        return Err("Usage: wsld.exe --terminate <Distro>".into());
    }
    wsx_core::desktop::distro::terminate(&args[1], None)
}

fn run_wsl(args: &[impl AsRef<std::ffi::OsStr>]) -> Result<i32, String> {
    #[cfg(windows)]
    {
        let status = std::process::Command::new("wsl.exe")
            .args(args)
            .status()
            .map_err(|e| format!("Cannot start wsl.exe: {e}"))?;
        Ok(status.code().unwrap_or(1))
    }
    #[cfg(not(windows))]
    {
        let _ = args;
        Err("wsl.exe requires Windows".into())
    }
}
fn parse_install(
    args: &[String],
) -> Result<(&str, wsx_core::release::Channel, bool, bool), String> {
    use wsx_core::release::Channel;
    let usage = || {
        "Usage: wsld.exe --install [--pre-release] ID[-VERSION] [--check | --no-launch]; --pre-release requires an exact version".to_string()
    };
    let mut request = None;
    let mut pre_release = false;
    let mut check = false;
    let mut no_launch = false;
    for arg in args {
        match arg.as_str() {
            "--pre-release" if !pre_release => pre_release = true,
            "--check" if !check => check = true,
            "--no-launch" if !no_launch => no_launch = true,
            value if !value.is_empty() && !value.starts_with('-') && request.is_none() => {
                request = Some(value);
            }
            _ => return Err(usage()),
        }
    }
    if check && no_launch {
        return Err(usage());
    }
    Ok((
        request.ok_or_else(usage)?,
        if pre_release {
            Channel::PreRelease
        } else {
            Channel::Stable
        },
        check,
        no_launch,
    ))
}

#[cfg(test)]
mod tests {
    use super::*;
    use wsx_core::release::Channel;

    #[test]
    fn online_rows_preserve_tag_spelling_and_launcher() {
        assert_eq!(
            online_row(None, "WSX-Bazzite-45.20261221", "45.20261221").unwrap(),
            "WSX-Bazzite                  45.20261221"
        );
        for launcher in ["wsx.exe", "wsld.exe"] {
            for (name, version) in [
                ("WSX-CachyOS", "261123"),
                ("WSX-Fedora-KDE", "45"),
                ("WSX-Fedora-Workstation", "45"),
                ("WSX-Omarchy", "4.0.6-r11"),
            ] {
                let tag = format!("{name}-{version}");
                assert_eq!(
                    online_row(Some(launcher), &tag, version).unwrap(),
                    format!("{name:<28} {version:<20} {launcher} --install {tag}")
                );
            }
        }
    }

    #[test]
    fn install_only_checks_transport_for_first_launch() {
        for request in [
            vec!["--install", "wsx-cachyos-261123"],
            vec!["--install", "wsx-omarchy"],
            vec!["--install", "--pre-release", "wsx-omarchy-4.0.6-r11"],
        ] {
            let args: Vec<_> = request.into_iter().map(String::from).collect();
            assert_eq!(requires_administrator_with(&args, || true), Ok(false));
            assert_eq!(requires_administrator_with(&args, || false), Ok(true));
            for flag in ["--check", "--no-launch"] {
                let mut only = args.clone();
                only.push(flag.into());
                assert_eq!(requires_administrator_with(&only, || panic!()), Ok(false));
            }
        }
        let invalid = ["--install", "wsx-omarchy", "--check", "--no-launch"].map(String::from);
        assert!(requires_administrator_with(&invalid, || panic!()).is_err());
    }

    #[test]
    fn terminate_uses_desktop_transport_policy() {
        for flag in ["-t", "--terminate"] {
            let args = [flag.to_owned(), "WSX-omarchy-4.6.1".to_owned()];
            assert_eq!(requires_administrator_with(&args, || true), Ok(false));
            assert_eq!(requires_administrator_with(&args, || false), Ok(true));
            assert_eq!(
                requires_administrator_with(&args[..1], || panic!()),
                Ok(false)
            );
        }
    }

    #[test]
    fn store_elevation_is_required_only_for_privileged_commands() {
        for (arguments, expected) in [
            (&["--help"][..], false),
            (&["--check-environment"][..], false),
            (&["-l", "-o"][..], false),
            (&["--install", "WSX-omarchy", "--check"][..], false),
            (&["--install", "WSX-omarchy", "--no-launch"][..], false),
            (
                &["-d", "WSX-omarchy-4.0.6-r4", "desktop", "status"][..],
                false,
            ),
            (&["-d", "WSX-omarchy-4.0.6-r4", "desktop", "fit"][..], true),
            (&["-d", "WSX-omarchy-4.0.6-r4"][..], true),
            (&["--terminate", "WSX-omarchy-4.0.6-r4"][..], true),
        ] {
            let args = arguments
                .iter()
                .map(|arg| (*arg).to_owned())
                .collect::<Vec<_>>();
            assert_eq!(requires_administrator(&args), Ok(expected), "{arguments:?}");
        }
    }

    #[test]
    fn internal_graphics_identity_rejects_unknown_kind() {
        let args = vec![
            "--internal-graphics-identity".to_owned(),
            "invalid".to_owned(),
        ];
        assert!(execute(&args).is_err());
    }

    #[test]
    fn terminate_requires_exactly_one_distribution() {
        for args in [vec!["--terminate"], vec!["-t", ""], vec!["-t", "a", "b"]] {
            let args: Vec<String> = args.into_iter().map(str::to_owned).collect();
            assert!(terminate(&args).is_err());
        }
    }

    #[test]
    fn install_options_preserve_channel_and_check_semantics() {
        for (values, channel, check) in [
            (vec!["WSX-omarchy-4.0.6-r11"], Channel::Stable, false),
            (
                vec!["WSX-omarchy-4.0.6-r11", "--check"],
                Channel::Stable,
                true,
            ),
            (
                vec!["--pre-release", "WSX-omarchy-4.0.6-r11"],
                Channel::PreRelease,
                false,
            ),
            (
                vec!["WSX-omarchy-4.0.6-r11", "--pre-release"],
                Channel::PreRelease,
                false,
            ),
            (
                vec!["--pre-release", "WSX-omarchy-4.0.6-r11", "--check"],
                Channel::PreRelease,
                true,
            ),
            (
                vec!["--check", "WSX-omarchy-4.0.6-r11", "--pre-release"],
                Channel::PreRelease,
                true,
            ),
        ] {
            let args: Vec<String> = values.into_iter().map(str::to_owned).collect();
            assert_eq!(
                parse_install(&args).unwrap(),
                ("WSX-omarchy-4.0.6-r11", channel, check, false)
            );
        }
    }

    #[test]
    fn no_launch_is_explicit_and_order_independent() {
        for values in [
            vec!["--no-launch", "--pre-release", "WSX-omarchy-4.0.6-r11"],
            vec!["WSX-omarchy-4.0.6-r11", "--pre-release", "--no-launch"],
        ] {
            let args: Vec<String> = values.into_iter().map(str::to_owned).collect();
            assert_eq!(
                parse_install(&args).unwrap(),
                ("WSX-omarchy-4.0.6-r11", Channel::PreRelease, false, true)
            );
        }
    }

    #[test]
    fn invalid_install_options_reject_before_core_execution() {
        for values in [
            vec![],
            vec!["--pre-release"],
            vec!["--check"],
            vec![""],
            vec!["WSX-omarchy", "extra"],
            vec!["--pre-release", "WSX-omarchy", "--pre-release"],
            vec!["--check", "WSX-omarchy", "--check"],
            vec!["--unknown", "WSX-omarchy"],
            vec!["WSX-omarchy", "--no-launch", "--no-launch"],
            vec!["WSX-omarchy", "--check", "--no-launch"],
        ] {
            let args: Vec<String> = values.into_iter().map(str::to_owned).collect();
            assert!(parse_install(&args).is_err());
        }
        for values in [
            vec!["--pre-release", "WSX-omarchy"],
            vec!["--install-pre-release", "WSX-omarchy"],
        ] {
            let args: Vec<String> = values.into_iter().map(str::to_owned).collect();
            assert!(execute(&args)
                .unwrap_err()
                .contains("Invalid CLI arguments"));
        }
    }
}

fn help() {
    println!(
        "{}",
        r#"Usage: wsld.exe [Argument] [Options]

Arguments for managing distributions:

    --list, -l [Options]
        List locally registered WSL distributions.

        Options:
            --verbose, -v
                Show the name, state and WSL version of each distribution.

            --online, -o
                List stable WSX distributions available for installation.

    --install [Options] ID[-VERSION]
        Install the newest eligible stable image for ID, or use an exact
        version if specified. First launch prompts for a Linux account.

        Options:
            --pre-release
                Install an exact published pre-release. Requires ID-VERSION.

            --check
                Check release metadata without installing.

            --no-launch
                Import the distribution without starting its desktop.

    --terminate, -t DISTRO_NAME
        Retire the WSX desktop if present, then terminate the WSL distribution.

    service status | verify | install IMAGE --sha256 SHA256 | upgrade
        Manage the dedicated WSX-Service WSL 2 distribution.

Arguments for running a desktop:

    --distribution, -d [DISTRO_NAME]
        Start the desktop or restore its window. Omit the name to use the
        default WSL distribution. Quote names that contain spaces.

    --distribution, -d DISTRO_NAME desktop COMMAND
        status          Show the current WSL, Guest and Native Host status.
        stop            Stop the desktop.
        fit             Fit the Guest display to the monitor work area.
        start           Start the desktop using the verified runtime cache.
        restart-check   Check a previous lifetime using --reference-runtime.

        With start, use --reference-runtime DIRECTORY to select a reference
        runtime. --reload-retired-owner requires a verified retired Owner.

Other arguments:

    import-local-ubuntu TAG DIRECTORY MANIFEST_SHA256
        Import a pinned Ubuntu system-graphics bundle as a separate local WSL 2 installation.

    --check-environment
        Check Windows, WSL and graphics prerequisites without downloading.

    --help, -h
        Show this help.

    --version
        Show the WSX Core version.

    list | status | catalog | timezone
        Show WSX inventory, image catalog or the system time zone."#
    );
}
