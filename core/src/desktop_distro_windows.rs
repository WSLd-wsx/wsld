use super::*;
use crate::desktop::distro::{owned_registration, summary, Command as DesktopCommand};

fn same_registration_guid(left: &str, right: &str) -> bool {
    let left = left.trim_matches(['{', '}']);
    let right = right.trim_matches(['{', '}']);
    !left.is_empty() && left.eq_ignore_ascii_case(right)
}

// The executable can be shared by several Owners. Match its live OS identity
// to exactly one session receipt rather than deriving the session from its path.
fn native_session_directory(root: &Path, process: &Value) -> Result<PathBuf, String> {
    let desktop = root.join("desktop");
    crate::candidate::reject_reparse(&desktop)?;
    let exe = Path::new(field(process, "executable")?);
    if let Some(parent) = exe.parent() {
        if parent.parent() == Some(desktop.as_path()) {
            crate::candidate::reject_reparse(parent)?;
            return Ok(parent.to_path_buf());
        }
    }
    let mut matches = Vec::new();
    for entry in fs::read_dir(&desktop).map_err(|e| format!("Inspect desktop sessions: {e}"))? {
        let entry = entry.map_err(|e| e.to_string())?;
        let path = entry.path();
        if !entry.file_type().map_err(|e| e.to_string())?.is_dir() {
            continue;
        }
        crate::candidate::reject_reparse(&path)?;
        let receipt = path.join("native.json");
        if !receipt.try_exists().map_err(|e| e.to_string())? {
            continue;
        }
        let record = match read_json(&receipt) {
            Ok(value) => value,
            Err(_) => continue,
        };
        let same = record["pid"] == process["pid"]
            && record["creation_filetime"] == process["creation_filetime"]
            && ["executable", "instance", "vm"].iter().all(|key| {
                record[*key]
                    .as_str()
                    .zip(process[*key].as_str())
                    .is_some_and(|(a, b)| {
                        a.trim_matches(['{', '}'])
                            .eq_ignore_ascii_case(b.trim_matches(['{', '}']))
                    })
            });
        if same {
            matches.push(path);
        }
    }
    if matches.len() != 1 {
        return Err("Live Native Host has no unique matching session receipt".into());
    }
    Ok(matches.remove(0))
}

fn native_log_path(session: &Path, executable: &Path, instance: &str) -> PathBuf {
    let directory = if executable.parent() == Some(session) {
        std::env::temp_dir()
    } else {
        session.to_path_buf()
    };
    directory.join(format!(
        "wsx-native-{{{}}}.log",
        instance.trim_matches(['{', '}'])
    ))
}

fn query_directory(root: &Path, discovery: bool) -> Result<PathBuf, String> {
    crate::candidate::reject_reparse(root)?;
    let diagnostics = root.join("diagnostics");
    crate::candidate::reject_reparse(&diagnostics)?;
    fs::create_dir_all(&diagnostics).map_err(|e| e.to_string())?;
    let nonce = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(|e| e.to_string())?
        .as_nanos();
    let dir = diagnostics.join(format!("desktop-query-{}-{nonce}", std::process::id()));
    fs::create_dir(&dir).map_err(|e| e.to_string())?;
    if discovery {
        write_new(
            &dir.join("discovery.ps1"),
            include_bytes!("platform/desktop-discovery.ps1"),
        )?;
    }
    Ok(dir)
}

fn observe_windows(dir: &Path, request: Value) -> Result<Value, String> {
    let timeout = if request["wait_for_exit"] == true {
        120
    } else {
        30
    };
    let mut c = std::process::Command::new(system("WindowsPowerShell/v1.0/powershell.exe")?);
    c.args([
        "-NoProfile",
        "-NonInteractive",
        "-ExecutionPolicy",
        "Bypass",
        "-File",
    ])
    .arg(dir.join("discovery.ps1"));
    serde_json::from_str(&captured(
        c,
        dir,
        "distro-observation",
        Some(&serde_json::to_vec(&request).map_err(|e| e.to_string())?),
        timeout,
    )?)
    .map_err(|e| format!("Invalid distro observation: {e}"))
}

pub(super) fn verify_concurrent_peers(
    root: &Path,
    dir: &Path,
    current: &Value,
    sectionfs: bool,
) -> Result<crate::graphics::MachineGraphicsPaths, String> {
    let observed = observe_windows(
        dir,
        json!({"action":"discover","distribution":current["distribution"]["name"]}),
    )?;
    let processes = observed["native_processes"]
        .as_array()
        .ok_or("Missing peer Host inventory")?;
    if processes.is_empty() {
        return Ok(crate::graphics::MachineGraphicsPaths::Empty);
    }
    if !observed["vm_query_error"].is_null() {
        return Err("Cannot verify the current WSL VM for concurrent desktops".into());
    }
    let vms = observed["wsl_vms"]
        .as_array()
        .ok_or("Missing current VM inventory")?;
    let running = crate::platform::registrations(true)?;
    let registrations = crate::platform::registration::list()?;
    let mut machine_paths = crate::graphics::MachineGraphicsPaths::Empty;
    for process in processes {
        if process["identity_valid"] != true {
            return Err("Cannot verify peer Native identity".into());
        }
        let exe = Path::new(field(process, "executable")?);
        let peer_dir = native_session_directory(root, process)?;
        let component_dir = exe.parent().ok_or("Missing peer runtime directory")?;
        crate::candidate::reject_reparse(exe)?;
        let profile = read_json(&peer_dir.join("wsx-runtime.json"))?;
        let name = field(&profile, "distribution")?;
        if name.eq_ignore_ascii_case(field(&current["distribution"], "name")?) {
            return Err("A Native Host for this distro appeared during startup".into());
        }
        crate::graphics::verify_native_identity(exe)?;
        let identity =
            crate::graphics::verify_reference(component_dir, "6.18.54.1-microsoft-standard-WSL2")?;
        if !crate::graphics::concurrent_peer(sectionfs, &identity, &profile) {
            return Err("Peer Host lacks a compatible concurrent desktop contract".into());
        }
        if sectionfs && process["vm"] != current["vm"] {
            return Err("SectionFS peer belongs to another VM".into());
        }
        let path = match identity["rendering_mode"].as_str() {
            Some("zero-copy") | None => crate::graphics::OwnerPathChoice::ZeroCopy,
            Some("staging-copy") => crate::graphics::OwnerPathChoice::StagingCopy,
            Some(_) => return Err("Peer Host has an unknown graphics route".into()),
        };
        machine_paths = crate::graphics::merge_machine_path(machine_paths, path);
        let record = read_json(&peer_dir.join("native.json"))?;
        if record["pid"] != process["pid"]
            || record["creation_filetime"] != process["creation_filetime"]
            || record["executable"] != process["executable"]
            || process["stop_event"] != "ready"
            || !field(&record, "instance")?
                .trim_matches(['{', '}'])
                .eq_ignore_ascii_case(field(process, "instance")?)
            || !field(&record, "vm")?
                .trim_matches(['{', '}'])
                .eq_ignore_ascii_case(field(process, "vm")?)
            || !vms.contains(&process["vm"])
        {
            return Err("Peer Host identity, VM or lifecycle changed".into());
        }
        let binding = read_json(&peer_dir.join("registration.json"))?;
        if !registrations.iter().any(|r| {
            r.name.eq_ignore_ascii_case(name)
                && same_registration_guid(&r.guid, binding["id"].as_str().unwrap_or(""))
                && r.disk
                    .to_string_lossy()
                    .eq_ignore_ascii_case(binding["disk"].as_str().unwrap_or(""))
        }) || !running.iter().any(|n| n.eq_ignore_ascii_case(name))
        {
            return Err("Peer WSL registration or running state changed".into());
        }
        let log = native_log_path(&peer_dir, exe, field(process, "instance")?);
        crate::candidate::reject_reparse(&log)?;
        if super::super::observed_lifecycle(&log_tail(&log), field(process, "instance")?, true)
            != "native_running_unverified"
        {
            return Err("Peer Native is not available for concurrent startup".into());
        }
        let caps = if profile["guest_protocol_major"] == 2 {
            super::protocol_call_v2(
                name,
                dir,
                field(process, "instance")?.trim_matches(['{', '}']),
                "capabilities",
                json!({}),
            )?
        } else {
            super::protocol_call(name, dir, "capabilities", json!({}))?
        };
        if sectionfs {
            crate::guest_protocol::negotiate(&caps, &["sectionfs-multi-session-v1".into()], 0)?;
            let instance = field(process, "instance")?;
            let status = super::protocol_call_v2(
                name,
                dir,
                instance,
                "session.status",
                json!({"instance":instance}),
            )?;
            if status["instance"] != instance || status["state"] != "running" {
                return Err("SectionFS peer session identity or state changed".into());
            }
        }
        crate::guest_protocol::negotiate(
            &caps,
            &[
                "graphics.distro-device-view-v1".into(),
                "graphics.distro-input-view-v1".into(),
            ],
            0,
        )
        .map_err(|e| format!("Peer Guest lacks required concurrent isolation: {e}"))?;
    }
    // Every accepted receipt above is a pinned opaque-v1 product bundle.
    // Unrecognized or diagnostic peers fail closed rather than being guessed.
    Ok(machine_paths)
}

fn admit_native(
    root: &Path,
    process: &Value,
    registration: &Value,
) -> Result<Option<Value>, String> {
    if process["identity_valid"] != true {
        return Err("Native process identity could not be established".into());
    }
    let exe = Path::new(field(process, "executable")?);
    let dir = native_session_directory(root, process)?;
    if exe.file_name().and_then(|s| s.to_str()) != Some("wsx-native-host.exe") {
        return Err("Invalid live Native Host executable".into());
    }
    for path in exe.ancestors() {
        crate::candidate::reject_reparse(path)?;
    }

    crate::graphics::verify_native_identity(exe)?;

    let profile = read_json(&dir.join("wsx-runtime.json"))?;
    if !field(&profile, "distribution")?.eq_ignore_ascii_case(field(registration, "name")?) {
        return Ok(None);
    }
    let binding = dir.join("registration.json");
    let binding_status = if binding.try_exists().map_err(|e| e.to_string())? {
        let recorded = read_json(&binding)?;
        if recorded["id"] != registration["registration_guid"]
            || recorded["disk"] != registration["disk"]
        {
            return Err("Native lifetime belongs to a replaced WSL registration".into());
        }
        "matched"
    } else {
        "legacy_unverified"
    };
    let instance = field(process, "instance")?;
    let log = native_log_path(&dir, exe, instance);
    crate::candidate::reject_reparse(&log)?;
    let lifecycle = super::super::observed_lifecycle(&log_tail(&log), instance, true);
    let mut native = process.clone();
    native["distribution"] = registration["name"].clone();
    native["guest_protocol"] = profile["guest_protocol"].clone();
    let major =
        profile["guest_protocol_major"]
            .as_u64()
            .unwrap_or(if profile["guest_protocol"] == true {
                1
            } else {
                0
            });
    if major > 2 || (major > 0 && profile["guest_protocol"] != true) {
        return Err("Invalid Native Host Guest protocol identity".into());
    }
    native["guest_protocol_major"] = json!(major);
    native["registration_binding"] = json!(binding_status);
    native["lifecycle"] = json!(lifecycle);
    native["observation_source"] =
        json!("windows_process_and_stop_event_with_legacy_log_diagnostics");
    native["supports_live_status_protocol"] = json!(false);
    native["view"] = match process["pid"].as_u64().and_then(|p| u32::try_from(p).ok()) {
        Some(pid) => {
            match crate::platform::display::Window::open(pid, field(process, "creation_filetime")?)
                .and_then(|window| window.view_status())
            {
                Ok(state) => json!({"state":state,"protocol":"view-v1"}),
                Err(error) => json!({"state":"unknown","error":error}),
            }
        }
        None => json!({"state":"unknown"}),
    };
    native["diagnostic_log"] = json!(log);
    Ok(Some(native))
}

fn guest_observation(
    distro: &str,
    instance: Option<&str>,
    running: bool,
    dir: &Path,
    protocol: bool,
    session_only: bool,
    major: u64,
) -> Value {
    if !running {
        return json!({"state":"not_queried","reason":"WSL reports distro stopped"});
    }
    // This second read narrows the race; WSL has no existing-session-only exec
    // contract here. An external stop racing the subsequent exec may restart it.
    let result = (|| -> Result<Value, String> {
        if !crate::platform::registrations(true)?
            .iter()
            .any(|n| n.eq_ignore_ascii_case(distro))
        {
            return Ok(json!({"state":"not_queried","reason":"Distro stopped during observation"}));
        }
        if protocol {
            let call = |operation: &str, params: Value| -> Result<Value, String> {
                if major == 2 {
                    let id = instance
                        .ok_or("Session-pinned Guest protocol requires a Native instance")?;
                    super::protocol_call_v2(
                        distro,
                        dir,
                        id.trim_matches(['{', '}']),
                        operation,
                        params,
                    )
                } else {
                    super::protocol_call(distro, dir, operation, params)
                }
            };
            if session_only {
                return Ok(json!({"session": match instance {
                    Some(instance) => call("session.status", json!({"instance":instance}))?,
                    None => json!({"state":"not_queried"}),
                }}));
            }
            let mut account = call("account.status", json!({}))?;
            account["session"] = match instance {
                Some(instance) => call("session.status", json!({"instance":instance}))?,
                None => json!({"state":"not_queried"}),
            };
            return Ok(account);
        }
        let mut c = wsl(distro)?;
        c.args([
            "/usr/bin/python3",
            "-I",
            "-c",
            include_str!("../guest/desktop-observe.py"),
        ]);
        let request =
            serde_json::to_vec(&json!({"instance":instance})).map_err(|e| e.to_string())?;
        serde_json::from_str(&captured(c, dir, "guest-observation", Some(&request), 20)?)
            .map_err(|e| format!("Invalid Guest observation: {e}"))
    })();
    match result {
        Ok(value) => value,
        Err(error) => json!({"state":"query_failed","error":error}),
    }
}

// Only a status query correlates these observations. Mutation paths retain
// their own identity checks and never take authorization from this summary.
fn live_status(snapshot: &Value) -> Option<&'static str> {
    if snapshot["desktop_observation"] != "native_running_unverified"
        || snapshot["native_hosts"].as_array()?.len() != 1
        || !snapshot["unresolved_native_hosts"].as_array()?.is_empty()
        || snapshot["distribution"]["running"] != true
        || !snapshot.get("vm_query_error")?.is_null()
    {
        return None;
    }
    let host = &snapshot["native_hosts"][0];
    let instance = host["instance"].as_str()?;
    let vm = host["vm"].as_str()?;
    if host["identity_valid"] != true
        || host["registration_binding"] != "matched"
        || host["lifecycle"] != "native_running_unverified"
        || !super::super::canonical_uuid(instance)
        || !super::super::canonical_uuid(vm)
        || !snapshot["wsl_vms"].as_array()?.contains(&host["vm"])
    {
        return None;
    }
    let guest = &snapshot["guest"];
    let session = &guest["session"];
    match host["stop_event"].as_str()? {
        "requested" => Some("native_stopping"),
        "ready"
            if guest["initialized"] == true
                && guest["state"] != "query_failed"
                && session["state"] == "running"
                && session["result"] == "success"
                && session["gpu_retired"] == false
                && instance.eq_ignore_ascii_case(session["instance"].as_str()?) =>
        {
            Some("native_running")
        }
        _ => None,
    }
}

pub(super) fn candidate_live_status(distro: &str, record: &Value) -> Option<&'static str> {
    let root = crate::store::data_root().ok()?;
    let dir = query_directory(&root, true).ok()?;
    let status = snapshot(&root, &dir, distro, Observation::Full).ok()?;
    let host = &status["native_hosts"][0];
    if record["pid"] != host["pid"]
        || record["creation_filetime"] != host["creation_filetime"]
        || !same_registration_guid(record["instance"].as_str()?, host["instance"].as_str()?)
        || !same_registration_guid(record["vm"].as_str()?, host["vm"].as_str()?)
    {
        return None;
    }
    let state = live_status(&status)?;
    if state == "native_running" {
        crate::cleanup::discard_captures(&dir);
    }
    Some(state)
}

// Select the newest recorded lifetime before looking for retirement evidence.
// Never fall back to an older success when a newer Host exited without a receipt.
fn last_session(root: &Path, registration: &Value) -> Result<Option<Value>, String> {
    let desktop = root.join("desktop");
    crate::candidate::reject_reparse(&desktop)?;
    if !desktop.try_exists().map_err(|e| e.to_string())? {
        return Ok(None);
    }
    let mut latest = None;
    let mut newest = 0;
    for entry in fs::read_dir(&desktop).map_err(|e| e.to_string())? {
        let entry = entry.map_err(|e| e.to_string())?;
        if !entry.file_type().map_err(|e| e.to_string())?.is_dir() {
            continue;
        }
        let dir = entry.path();
        crate::candidate::reject_reparse(&dir)?;
        let binding = dir.join("registration.json");
        if !binding.try_exists().map_err(|e| e.to_string())? {
            continue;
        }
        let binding = read_json(&binding)?;
        if binding["id"] != registration["registration_guid"]
            || binding["disk"] != registration["disk"]
            || binding["name"] != registration["name"]
        {
            continue;
        }
        let path = dir.join("native.json");
        if !path.try_exists().map_err(|e| e.to_string())? {
            continue;
        }
        let record = read_json(&path)?;
        let time = field(&record, "creation_filetime")?
            .parse::<u64>()
            .ok()
            .filter(|v| *v > 0)
            .ok_or("Invalid native creation time")?;
        if time >= newest {
            latest = (time > newest).then_some((dir, record));
            newest = time;
        }
    }
    let Some((dir, record)) = latest else {
        return Ok(None);
    };
    let instance = field(&record, "instance")?.trim_matches(['{', '}']);
    if !super::super::canonical_uuid(instance) {
        return Err("Invalid lifetime instance".into());
    }
    let log = native_log_path(&dir, Path::new(field(&record, "executable")?), instance);
    if Path::new(field(&record, "log")?) != log {
        return Err("Native log binding mismatch".into());
    }
    crate::candidate::reject_reparse(&log)?;
    let state = super::super::observed_lifecycle(&log_tail(&log), instance, false);
    Ok(Some(
        json!({"instance":instance,"creation_filetime":record["creation_filetime"],"lifecycle":state}),
    ))
}

fn reconcile_status(root: &Path, snapshot: &mut Value) {
    if let Some(state) = live_status(snapshot) {
        snapshot["desktop_observation"] = json!(state);
        snapshot["native_hosts"][0]["lifecycle"] = json!(state);
    }
    snapshot["observed_lifecycle"] = snapshot["desktop_observation"].clone();
    if !matches!(
        snapshot["desktop_observation"].as_str(),
        Some("native_not_observed" | "distro_stopped_native_not_observed")
    ) {
        return;
    }
    match last_session(root, &snapshot["distribution"]) {
        Ok(Some(session)) => {
            snapshot["native_retirement_confirmed"] =
                json!(session["lifecycle"] == "native_retired");
            snapshot["observed_lifecycle"] = session["lifecycle"].clone();
            snapshot["last_native_session"] = session;
        }
        Ok(None) => (),
        Err(error) => snapshot["last_session_error"] = json!(error),
    }
}

#[derive(Clone, Copy, PartialEq)]
enum Observation {
    Full,
    Launch,
    Terminate,
}

fn snapshot(root: &Path, dir: &Path, distro: &str, purpose: Observation) -> Result<Value, String> {
    let session_only = purpose == Observation::Launch;
    let windows = observe_windows(
        dir,
        json!({"action":"discover","distribution":distro,"skip_vm_query":session_only,"terminate":purpose == Observation::Terminate}),
    )?;
    let registration = &windows["registration"];
    let running = registration["running"]
        .as_bool()
        .ok_or("Missing WSL running observation")?;
    let mut native = Vec::new();
    let mut unresolved = Vec::new();
    let processes = windows["native_processes"]
        .as_array()
        .ok_or("Missing native process inventory")?;
    for process in processes {
        match admit_native(root, process, registration) {
            Ok(Some(value)) => native.push(value),
            Ok(None) => (),
            Err(error) => unresolved.push(json!({"pid":process["pid"],"error":error,
                "identity_valid":process["identity_valid"] == true})),
        }
    }
    let selected = if native.len() == 1 {
        native.first()
    } else {
        None
    };
    let guest = if purpose != Observation::Terminate && unresolved.is_empty() {
        // Compatibility provenance is an import fact, not a running-state index.
        let receipt_path = Path::new(field(registration, "disk")?).join("wsx-import.json");
        let declared = if receipt_path.try_exists().map_err(|e| e.to_string())? {
            // Without a live v2 session there is no pinned adapter. Use the
            // existing read-only account observer instead of invoking v1.
            read_json(&receipt_path)?["release_manifest"]
                .get("desktop_compatibility")
                .is_some_and(|c| selected.is_some() || c["guest_bootstrap_major"] != 2)
        } else {
            false
        };
        guest_observation(
            field(registration, "name")?,
            selected.and_then(|n| n["instance"].as_str()),
            running,
            dir,
            declared || selected.is_some_and(|n| n["guest_protocol"] == true),
            session_only,
            selected
                .and_then(|n| n["guest_protocol_major"].as_u64())
                .unwrap_or(1),
        )
    } else {
        json!({"state":"not_queried"})
    };
    let state = summary(
        native.len(),
        unresolved.len(),
        selected.and_then(|n| n["lifecycle"].as_str()),
        running,
    );
    Ok(
        json!({"schema_version":1,"distro_name":registration["name"],"distribution":registration,"desktop_observation":state,
        "native_hosts":native,"unresolved_native_hosts":unresolved,"other_native_host_count":processes.len()-native.len()-unresolved.len(),
        "guest":guest,"wsl_vms":windows["wsl_vms"],"vm_query_error":windows["vm_query_error"],
        "native_retirement_confirmed":false,"uses_instance_index":false,"uses_active_pointer":false,
        "diagnostics":dir}),
    )
}

fn terminate_registration(name: &str, guid: &str, dir: &Path) -> Result<Value, String> {
    let running = crate::platform::registrations(true)?;
    let rows = crate::platform::registration::list()?;
    if !rows
        .iter()
        .any(|row| row.name.eq_ignore_ascii_case(name) && same_registration_guid(&row.guid, guid))
    {
        return Err("The WSL registration changed before termination; refresh the list".into());
    }
    if running.iter().any(|row| row.eq_ignore_ascii_case(name)) {
        let mut command = std::process::Command::new(system("wsl.exe")?);
        command.args(["--terminate", name]);
        captured(command, dir, "wsl-terminate", None, 60)?;
        if crate::platform::registrations(true)?
            .iter()
            .any(|row| row.eq_ignore_ascii_case(name))
        {
            return Err(format!(
                "The distribution is still running. Inspect {}",
                dir.display()
            ));
        }
    }
    let mut result = json!({"distro_name":name,"diagnostics":dir});
    finish_query(dir, &mut result);
    Ok(result)
}

fn finish_query(dir: &Path, result: &mut Value) {
    if crate::cleanup::discard_captures(dir) {
        result["diagnostics"] = Value::Null;
    }
}

pub(crate) fn execute(distro: &str, command: DesktopCommand) -> Result<Value, String> {
    execute_bound(distro, command, None)
}

pub(crate) fn execute_bound(
    distro: &str,
    command: DesktopCommand,
    expected_guid: Option<&str>,
) -> Result<Value, String> {
    let root = crate::store::data_root()?;
    if command == DesktopCommand::Status {
        let dir = query_directory(&root, true)?;
        let mut status = snapshot(&root, &dir, distro, Observation::Full)?;
        reconcile_status(&root, &mut status);
        if crate::cleanup::clean_observation(&status) {
            finish_query(&dir, &mut status);
        }
        return Ok(status);
    }
    // Find the lock identity without performing a full Guest/Host discovery
    // twice. The authoritative snapshot is still taken after acquiring it.
    let registrations = crate::platform::registration::list()?;
    let registration = registrations
        .iter()
        .find(|item| item.name.eq_ignore_ascii_case(distro))
        .ok_or("WSL distribution no longer registered")?;
    let registration_id = registration
        .guid
        .trim_matches(['{', '}'])
        .to_ascii_lowercase();
    if expected_guid.is_some_and(|guid| !same_registration_guid(guid, &registration_id)) {
        return Err("The WSL registration changed; refresh the list".into());
    }
    let _lock = crate::platform::desktop_lock::Lock::acquire(&registration_id)?;
    let dir = query_directory(&root, true)?;
    let terminate = command == DesktopCommand::Terminate;
    let current = snapshot(
        &root,
        &dir,
        distro,
        match command {
            DesktopCommand::Launch => Observation::Launch,
            DesktopCommand::Terminate => Observation::Terminate,
            _ => Observation::Full,
        },
    )?;
    if !field(&current["distribution"], "registration_guid")?
        .trim_matches(['{', '}'])
        .eq_ignore_ascii_case(&registration_id)
    {
        return Err("WSL registration changed during desktop command".into());
    }
    if command == DesktopCommand::Compatibility {
        let store = crate::store::Store::open(&root)?;
        let item = owned_registration(
            &store.read()?,
            field(&current["distribution"], "name")?,
            field(&current["distribution"], "disk")?,
        )?;
        drop(store);
        let plan = import_compatibility(&item, &registration_id)?;
        let runtime = crate::compatibility::inspect_runtime_path(&root, &plan)?;
        crate::compatibility::verify_runtime(&runtime, &plan)?;
        let guest = if current["distribution"]["running"] == true {
            let request = json!({"action":"compatibility","distribution":item.distribution,"compatibility":plan});
            let mut c = wsl(&item.registration)?;
            c.args([
                "/usr/bin/python3",
                "-I",
                "-c",
                include_str!("../guest/desktop-control.py"),
            ]);
            let text = captured(
                c,
                &dir,
                "guest-compatibility",
                Some(&serde_json::to_vec(&request).map_err(|e| e.to_string())?),
                60,
            )?;
            serde_json::from_str::<Value>(&text)
                .map_err(|e| format!("Invalid Guest compatibility reply: {e}"))?
        } else {
            json!({"skipped":"Distro is stopped; no Guest was started"})
        };
        let mut result = json!({"distro_name":item.registration,"compatibility":plan,"runtime":runtime,
            "runtime_verified":true,"guest":guest,"desktop_acceptance":false,"diagnostics":dir});
        finish_query(&dir, &mut result);
        return Ok(result);
    }
    let hosts = current["native_hosts"]
        .as_array()
        .ok_or("Missing native observations")?;
    let unresolved = current["unresolved_native_hosts"]
        .as_array()
        .ok_or("Missing native ownership observations")?;
    if unresolved
        .iter()
        .any(|host| host["identity_valid"] == false)
    {
        return Err(format!(
            "Cannot verify Native Host identity. Retry from the same Windows user and elevation level that started the desktop. No lifecycle action performed. Inspect {}",
            dir.display()
        ));
    }
    if !unresolved.is_empty() || hosts.len() > 1 {
        return Err(format!(
            "Native ownership is ambiguous; no lifecycle action performed. Inspect {}",
            dir.display()
        ));
    }
    if let Some(host) = hosts.first() {
        if host["lifecycle"] == "failed_retained" {
            return Err(super::super::restart_rejection("failed_retained")
                .unwrap()
                .into());
        }
    }
    if command == DesktopCommand::Fit {
        let host = hosts
            .first()
            .ok_or("No live Native Host for this distro; start its desktop first")?;
        if host["registration_binding"] != "matched"
            || current["distribution"]["running"] != true
            || (current["guest"]["session"]["properties"]["ActiveState"] != "active"
                && current["guest"]["session"]["state"] != "running")
        {
            return Err(
                "Display fitting requires the bound live Guest session and Native Host".into(),
            );
        }
        return super::display::fit(field(&current["distribution"], "name")?, host, &dir);
    }
    if matches!(command, DesktopCommand::Stop | DesktopCommand::Terminate) {
        if terminate && hosts.is_empty() {
            return terminate_registration(&registration.name, &registration_id, &dir);
        }
        let Some(host) = hosts.first() else {
            let mut result = current;
            result["stop_requested"] = json!(false);
            result["reason"] = json!(
                "No verified live Native Host observed; absence does not prove GPU retirement"
            );
            if crate::cleanup::clean_observation(&result) {
                finish_query(&dir, &mut result);
            }
            return Ok(result);
        };
        if host["registration_binding"] != "matched" {
            return Err("Legacy Native Host lacks a WSL registration GUID binding; distro-addressed stop cannot safely adopt it".into());
        }
        if current["distribution"]["running"] != true
            || !current["vm_query_error"].is_null()
            || !current["wsl_vms"]
                .as_array()
                .ok_or("Missing WSL VM observations")?
                .contains(&host["vm"])
        {
            return Err("Guest or recorded VM is unavailable; inspect the Native Host external-retirement result before recovery".into());
        }
        let request = json!({"action":"stop","distribution":distro,"registration_guid":registration_id,
            "native":host,"wait_for_exit":terminate});
        let mut result = observe_windows(&dir, request)?;
        if terminate {
            let instance = field(host, "instance")?;
            let log = log_tail(Path::new(field(host, "diagnostic_log")?));
            if result["native_exited"] != true
                || super::super::observed_lifecycle(&log, instance, false) != "native_retired"
            {
                return Err(format!(
                    "Native retirement could not be confirmed. Inspect {}",
                    dir.display()
                ));
            }
            return terminate_registration(&registration.name, &registration_id, &dir);
        }
        result["distro_name"] = current["distribution"]["name"].clone();
        result["native_retirement_confirmed"] = json!(false);
        result["diagnostics"] = json!(dir);
        finish_query(&dir, &mut result);
        return Ok(result);
    }
    if command == DesktopCommand::Launch {
        if let Some(host) = hosts.first() {
            if host["registration_binding"] != "matched"
                || current["distribution"]["running"] != true
            {
                return Err("View attach requires the same live WSL registration".into());
            }
            if host["stop_event"] == "requested"
                || current["guest"]["session"]["state"] != "running"
            {
                return Err(
                    "Cannot attach while the desktop is stopping or its session is unconfirmed"
                        .into(),
                );
            }
            let pid = host["pid"]
                .as_u64()
                .and_then(|v| u32::try_from(v).ok())
                .ok_or("Invalid Native PID")?;
            let window =
                crate::platform::display::Window::open(pid, field(host, "creation_filetime")?)?;
            window.attach_view()?;
            let mut result = json!({"distro_name":distro,"view_attached":true,"native":host,
                "new_host_created":false,"guest_session_restarted":false,"diagnostics":dir});
            finish_query(&dir, &mut result);
            return Ok(result);
        }
    }
    if !hosts.is_empty() {
        return Err(
            "This distro already has a live Native Host; inspect desktop status before starting"
                .into(),
        );
    }
    if current["distribution"]["version"] != 2 {
        return Err("Desktop startup requires WSL 2".into());
    }
    // Ownership is an installation fact, not a persisted running/stopped flag.
    let store = crate::store::Store::open(&root)?;
    let item = owned_registration(
        &store.read()?,
        field(&current["distribution"], "name")?,
        field(&current["distribution"], "disk")?,
    )?;
    drop(store);
    let plan = import_compatibility(&item, field(&current["distribution"], "registration_guid")?)?;
    let packaged_runtime = if matches!(&command, DesktopCommand::Launch) {
        let mut selected = crate::compatibility::ensure_packaged_runtime(&root, &plan)?;
        // An explicit runtime preference retains precedence. Each candidate is
        // pinned to the release contract and checked without creating a device.
        // Startup repeats all admission checks under its machine gate.
        if selected
            .join("verified-files.json")
            .try_exists()
            .map_err(|e| e.to_string())?
            && !root
                .join("config")
                .join("graphics-runtime.json")
                .try_exists()
                .map_err(|e| e.to_string())?
        {
            ensure_initialized(&item.registration, &dir, &plan)?;
            for receipt in crate::compatibility::automatic_host_updates(&plan) {
                let Some(candidate) =
                    crate::compatibility::ensure_packaged_update(&root, &plan, &receipt)?
                else {
                    continue;
                };
                match start_with_registration(
                    &item.id,
                    &candidate,
                    false,
                    true,
                    Some(&registration_id),
                ) {
                    Ok(check)
                        if check["device_created"] == false
                            && check["modules_unloaded"] == false =>
                    {
                        selected = candidate;
                        break;
                    }
                    Ok(_) => {
                        return Err(
                            "Automatic module preflight returned an unexpected result".into()
                        )
                    }
                    Err(error) if module_candidate_incompatible(&error) => continue,
                    Err(error) => {
                        return Err(format!("Automatic component preflight failed: {error}"))
                    }
                }
            }
        }
        Some(selected)
    } else {
        None
    };
    if current["other_native_host_count"].as_u64().unwrap_or(0) != 0 {
        let runtime = match &command {
            DesktopCommand::Start { runtime, .. } => runtime.clone(),
            _ => match &packaged_runtime {
                Some(runtime) => runtime.clone(),
                None => crate::compatibility::runtime_path(&root, &plan)?,
            },
        };
        crate::compatibility::verify_runtime(&runtime, &plan)?;
        let identity =
            crate::graphics::verify_reference(&runtime, "6.18.54.1-microsoft-standard-WSL2")?;
        if identity["pci_owner_configuration_abi"] != 2
            && !crate::graphics::sectionfs_concurrent(&identity)
        {
            return Err("Concurrent desktops require PCI Owner configuration ABI 2 or sectionfs-multi-session-v1".into());
        }
    }
    let command = match command {
        DesktopCommand::Launch => DesktopCommand::Start {
            runtime: packaged_runtime.ok_or("Missing prepared graphics runtime")?,
            reload: false,
            check: false,
        },
        other => other,
    };
    if let DesktopCommand::Start {
        runtime,
        reload,
        check,
    } = command
    {
        verify_import_binding(&item, &registration_id)?;
        crate::graphics::verify_start_runtime(&runtime)?;
        if !check {
            ensure_initialized(&item.registration, &dir, &plan)?;
        }
        let mut result =
            start_with_registration(&item.id, &runtime, reload, check, Some(&registration_id))?;
        result["distro_name"] = current["distribution"]["name"].clone();
        if let Some(id) = result
            .as_object_mut()
            .and_then(|object| object.remove("id"))
        {
            result["installation_id"] = id;
        }
        // The returned diagnostics belong to the separate desktop session.
        crate::cleanup::discard_captures(&dir);
        Ok(result)
    } else {
        unreachable!()
    }
}

/// Only a known module identity/CRC rejection may select another candidate.
/// Any other failure retains its diagnostics and stops admission.
fn module_candidate_incompatible(error: &str) -> bool {
    let Some((_, path)) = error.rsplit_once("diagnostics: ") else {
        return false;
    };
    let path = std::path::Path::new(path.trim());
    let Ok(meta) = std::fs::metadata(path) else {
        return false;
    };
    if !meta.is_file() || meta.len() > 1024 * 1024 {
        return false;
    }
    let Ok(text) = std::fs::read_to_string(path) else {
        return false;
    };
    text.contains("Loaded module differs from the pinned reference:")
        || text.contains("Kernel symbol CRC admission failed")
}

pub(super) fn verify_import_binding(
    item: &crate::store::Instance,
    registration_id: &str,
) -> Result<(), String> {
    import_compatibility(item, registration_id).map(|_| ())
}

pub(super) fn import_compatibility(
    item: &crate::store::Instance,
    guid: &str,
) -> Result<Value, String> {
    super::super::validate_owned(item)?;
    if item.owner_receipt.starts_with("candidate-test:") {
        return Ok(crate::compatibility::legacy_candidate_plan());
    }
    let receipt = read_json(&item.disk_directory.join("wsx-import.json"))?;
    crate::compatibility::import_plan(item, &receipt, guid)
}

pub(crate) fn initialize_owned(
    distro: &str,
    expected_registration: Option<&str>,
) -> Result<(), String> {
    let find = || -> Result<crate::platform::registration::Registration, String> {
        crate::platform::registration::list()?
            .into_iter()
            .find(|r| r.name.eq_ignore_ascii_case(distro))
            .ok_or_else(|| format!("WSL distro is not installed: {distro}"))
    };
    let registration = find()?;
    if registration.version != 2
        || expected_registration.is_some_and(|id| !id.eq_ignore_ascii_case(&registration.guid))
    {
        return Err(
            "WSL registration changed after import or is not WSL 2; first launch refused".into(),
        );
    }
    let _lock =
        crate::platform::desktop_lock::Lock::acquire(registration.guid.trim_matches(['{', '}']))?;
    let root = crate::store::data_root()?;
    crate::candidate::reject_reparse(&root)?;
    let store = crate::store::Store::open(&root)?;
    let item = crate::desktop::distro::owned_installation(
        &store.read()?,
        &registration.name,
        &registration.disk.to_string_lossy(),
    )?;
    if item.owner_receipt.starts_with("candidate-test:") {
        crate::desktop::validate_owned(&item)?;
    } else {
        crate::first_run::verify_receipt(
            &item,
            &read_json(&item.disk_directory.join("wsx-import.json"))?,
            &registration.guid,
        )?;
    }
    drop(store);
    let current = find()?;
    if current.guid != registration.guid || current.disk != registration.disk {
        return Err("WSL registration changed before first launch".into());
    }
    let plan = import_compatibility(&item, &registration.guid)?;
    let dir = query_directory(&root, false)?;
    ensure_initialized(&registration.name, &dir, &plan)?;
    let current = find()?;
    if current.guid != registration.guid || current.disk != registration.disk {
        return Err(
            "WSL registration changed during initialization; inspect retained diagnostics".into(),
        );
    }
    crate::cleanup::discard_captures(&dir);
    Ok(())
}

fn account(distro: &str, dir: &Path, protocol: bool) -> Result<Value, String> {
    if protocol {
        return super::protocol_call(distro, dir, "account.status", json!({}));
    }
    let mut c = wsl(distro)?;
    c.args([
        "/usr/bin/python3",
        "-I",
        "-c",
        include_str!("../guest/desktop-observe.py"),
    ]);
    serde_json::from_str(&captured(
        c,
        dir,
        "initialization-observation",
        Some(b"{}"),
        60,
    )?)
    .map_err(|e| format!("Invalid Guest account observation: {e}"))
}

fn ensure_initialized(distro: &str, dir: &Path, plan: &Value) -> Result<(), String> {
    let protocol = plan["source"] == "release-declaration";
    let v2 = plan["contract"]["guest_bootstrap_major"] == 2;
    // Account observation does not require an active desktop session pin.
    let state = account(distro, dir, protocol && !v2)?;
    if state["initialized"] == true {
        return validate_account(&state);
    }
    if state["initialization"] != "not_found" {
        return Err("Guest account state is unresolved".into());
    }
    use std::io::{IsTerminal, Write};
    if !std::io::stdin().is_terminal() || !std::io::stderr().is_terminal() {
        return Err("Guest initialization requires a local interactive terminal. Run wsld.exe -d DISTRO_NAME in CMD or PowerShell; never supply passwords through arguments or logs".into());
    }
    let timezone = crate::timezone::system_iana()?;
    eprintln!("First launch: initialize a Linux account. Selected timezone: {timezone}");
    eprint!("Linux username: ");
    std::io::stderr().flush().map_err(|e| e.to_string())?;
    let mut user = String::new();
    std::io::stdin()
        .read_line(&mut user)
        .map_err(|e| format!("Read username: {e}"))?;
    let user = user.trim();
    if !super::super::distro::valid_username(user) {
        return Err("Invalid non-root Linux username".into());
    }
    // Password prompts and non-echoed input belong to Guest getpass. Inherit the
    // console directly; Core never captures, stores, or logs this input stream.
    let mut command = std::process::Command::new(system("wsl.exe")?);
    command.args(["-d", distro, "-u", "root", "--cd", "/", "--exec"]);
    if v2 {
        eprintln!("Preparing the Linux account setup...");
        let implementation = guest_adapter_implementation(distro, dir, plan)?;
        let implementation = implementation.as_str();
        let exe = std::env::current_exe().map_err(|e| format!("Locate product executable: {e}"))?;
        let bundle = exe
            .parent()
            .ok_or("Product executable has no directory")?
            .join("guest-adapters")
            .join(implementation);
        let (manifest, files) =
            crate::guest_adapter::load_admitted_bundle(&bundle, implementation)?;
        let pin = super::stage_guest_adapter_v2(distro, dir, implementation, &manifest, &files)?;
        if files.contains_key("wsx-guest") {
            let entry = format!("/var/lib/wsx/guest-adapters/{pin}/wsx-guest");
            command.arg(entry);
        } else {
            let entry = format!("/var/lib/wsx/guest-adapters/{pin}/wsx-guest.py");
            command.args(["/usr/bin/python3", "-I", &entry]);
        }
    } else {
        command.arg("/usr/bin/wsx-guest");
    }
    command.args(["initialize", "--user", user, "--timezone", &timezone]);
    let status = command
        .stdin(Stdio::inherit())
        .stdout(Stdio::inherit())
        .stderr(Stdio::inherit())
        .status()
        .map_err(|e| format!("Start Guest initialization: {e}"))?;
    if !status.success() {
        return Err(format!(
            "Guest initialization failed ({status}); partial state retained for diagnosis"
        ));
    }
    let actual = account(distro, dir, protocol && !v2)?;
    validate_account(&actual)?;
    if actual["user"] != user || actual["timezone"] != timezone {
        return Err("Guest initialization result differs from requested account/timezone".into());
    }
    Ok(())
}

fn validate_account(state: &Value) -> Result<(), String> {
    if state["initialized"] != true
        || state["guest_interface_abi"] != 1
        || state["uid"].as_u64().filter(|n| *n > 0).is_none()
        || state["user"]
            .as_str()
            .is_none_or(|u| !super::super::distro::valid_username(u))
    {
        return Err("Guest initialization did not return a valid non-root ABI 1 account".into());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    #[test]
    fn terminate_discovery_only_queries_vm_for_identifiable_hosts() {
        // Exercise the actual discovery branch without starting a WSL distribution.
        let root = std::env::temp_dir().join(format!("wsx-discovery-{}", std::process::id()));
        fs::create_dir(&root).unwrap();
        let dir = query_directory(&root, true).unwrap();
        let script = include_str!("platform/desktop-discovery.ps1");
        let (_, discovery) = script
            .split_once("if($request.action -ne 'discover')")
            .unwrap();
        let fixture = r#"
$ErrorActionPreference='Stop'
$request=[Console]::In.ReadToEnd() | ConvertFrom-Json
$registration=@{name='fixture';disk='C:\fixture'}
$entry=$registration
$entry.DistributionName='fixture'
$native=@($request.inventory)
function Test-Wsl {
 $script:LASTEXITCODE=0
 if($args[0] -eq '--list'){return 'fixture'}
 if(!$request.allow_vm){throw 'Unexpected VM query'}
 return '11111111-2222-3333-4444-555555555555'
}
if($request.action -ne 'discover')"#;
        let script = discovery.replace(r#"& "$env:SystemRoot\System32\wsl.exe""#, "Test-Wsl");
        assert!(!script.contains("wsl.exe"));
        fs::write(dir.join("discovery.ps1"), format!("{fixture}{script}")).unwrap();
        for (inventory, allow_vm) in [
            (json!([]), false),
            (json!([{"identity_valid":false}]), false),
            (
                json!([{"identity_valid":true},{"identity_valid":false}]),
                false,
            ),
            (json!([{"identity_valid":true}]), true),
        ] {
            let result = observe_windows(
                &dir,
                json!({"action":"discover","terminate":true,
                "inventory":inventory,"allow_vm":allow_vm}),
            )
            .unwrap();
            assert_eq!(result["registration"]["running"], true);
            assert_eq!(result["native_processes"], inventory);
            assert_eq!(result["vm_query_error"].is_null(), allow_vm);
            assert_ne!(result["vm_query_error"], "Unexpected VM query");
            assert_eq!(
                result["wsl_vms"].as_array().unwrap().len(),
                usize::from(allow_vm)
            );
        }
        let mut reply = json!({"diagnostics":dir});
        finish_query(&dir, &mut reply);
        assert!(reply["diagnostics"].is_null());
        assert!(!dir.exists());
        fs::remove_dir(root.join("diagnostics")).unwrap();
        fs::remove_dir(root).unwrap();
    }

    #[test]
    fn status_correlates_session_and_vm_without_claiming_render_health() {
        let id = "12345678-1234-1234-1234-123456789abc";
        let vm = "11111111-2222-3333-4444-555555555555";
        let current = json!({"distribution":{"running":true},"desktop_observation":"native_running_unverified",
            "unresolved_native_hosts":[],"vm_query_error":null,"wsl_vms":[vm],
            "native_hosts":[{"instance":id,"vm":vm,"identity_valid":true,"registration_binding":"matched",
                "stop_event":"ready","lifecycle":"native_running_unverified","window_present":false}],
            "guest":{"initialized":true,"session":{"instance":id,"state":"running","result":"success","gpu_retired":false}}});
        assert_eq!(live_status(&current), Some("native_running"));
        for (pointer, value) in [
            ("/guest/session/instance", json!(vm)),
            ("/guest/session/state", json!("unknown")),
            ("/guest/session/gpu_retired", json!(true)),
            ("/guest/session/result", json!("failed")),
            (
                "/native_hosts/0/registration_binding",
                json!("legacy_unverified"),
            ),
            ("/native_hosts/0/stop_event", json!("unavailable")),
            ("/wsl_vms", json!([])),
            ("/vm_query_error", json!("failed")),
            ("/unresolved_native_hosts", json!([{}])),
            ("/desktop_observation", json!("failed_retained")),
            ("/distribution/running", json!(false)),
        ] {
            let mut invalid = current.clone();
            *invalid.pointer_mut(pointer).unwrap() = value;
            assert_eq!(live_status(&invalid), None, "{pointer}");
        }
        let mut stopping = current;
        stopping["native_hosts"][0]["stop_event"] = json!("requested");
        assert_eq!(live_status(&stopping), Some("native_stopping"));
    }

    #[test]
    fn status_never_substitutes_an_earlier_retirement() {
        let root = std::env::temp_dir().join(format!(
            "wsx-query-{}-{}",
            std::process::id(),
            SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let registration = json!({"name":"test","disk":"disk","registration_guid":"reg"});
        let id = "12345678-1234-1234-1234-123456789abc";
        let add = |name: &str, time: u64, guid: &str| {
            let dir = root.join("desktop").join(name);
            fs::create_dir_all(&dir).unwrap();
            let log = dir.join(format!("wsx-native-{{{id}}}.log"));
            fs::write(
                dir.join("registration.json"),
                json!({"name":"test","disk":"disk","id":guid}).to_string(),
            )
            .unwrap();
            fs::write(
                dir.join("native.json"),
                json!({"instance":id,"executable":root.join("host.exe"),
                "log":log,"creation_filetime":time.to_string()})
                .to_string(),
            )
            .unwrap();
            log
        };
        let first = add("first", 9, "reg");
        let receipt = format!(
            "WSX_NATIVE: SectionFS retired instance={id} guest=closed gpu=drained broker=closed"
        );
        fs::write(first, &receipt).unwrap();
        add("replaced", 11, "different");
        let mut result =
            json!({"desktop_observation":"native_not_observed","distribution":registration});
        reconcile_status(&root, &mut result);
        assert_eq!(result["observed_lifecycle"], "native_retired");
        assert_eq!(result["native_retirement_confirmed"], true);
        let second = add("second", 10, "reg");
        fs::write(second, receipt.replace(id, "wrong")).unwrap();
        reconcile_status(&root, &mut result);
        assert_eq!(result["observed_lifecycle"], "native_exit_unverified");
        assert_eq!(result["native_retirement_confirmed"], false);
        add("ambiguous", 10, "reg");
        assert!(last_session(&root, &registration).unwrap().is_none());
        fs::remove_dir_all(root).unwrap();
    }
    #[test]
    fn automatic_candidate_only_retries_proven_module_incompatibility() {
        let path = std::env::temp_dir().join(format!(
            "wsx-module-rejection-{}.stderr",
            std::process::id()
        ));
        std::fs::write(
            &path,
            "RuntimeError: Loaded module differs from the pinned reference: drm_kms_helper",
        )
        .unwrap();
        let error = format!("guest-control failed; diagnostics: {}", path.display());
        assert!(super::module_candidate_incompatible(&error));
        std::fs::write(&path, "RuntimeError: Kernel symbol CRC admission failed").unwrap();
        assert!(super::module_candidate_incompatible(&error));
        std::fs::write(&path, "RuntimeError: Guest account is not initialized").unwrap();
        assert!(!super::module_candidate_incompatible(&error));
        assert!(!super::module_candidate_incompatible("unrelated failure"));
        std::fs::remove_file(path).unwrap();
    }
    use super::*;
    #[test]
    fn peer_registration_guid_accepts_registry_braces_and_rejects_another_identity() {
        assert!(same_registration_guid(
            "{1E9994C0-84E8-41F3-88DD-417E86005330}",
            "1e9994c0-84e8-41f3-88dd-417e86005330"
        ));
        assert!(!same_registration_guid(
            "{1E9994C0-84E8-41F3-88DD-417E86005330}",
            "2e9994c0-84e8-41f3-88dd-417e86005330"
        ));
        assert!(!same_registration_guid("{}", ""));
    }
    #[test]
    fn non_root_account_and_import_guid_are_required() {
        assert!(validate_account(
            &json!({"initialized":true,"guest_interface_abi":1,"uid":1001,"user":"alice"})
        )
        .is_ok());
        for state in [
            json!({"initialized":false}),
            json!({"initialized":true,"guest_interface_abi":1,"uid":0,"user":"root"}),
            json!({"initialized":true,"guest_interface_abi":2,"uid":1001,"user":"alice"}),
        ] {
            assert!(validate_account(&state).is_err());
        }
        let disk = std::env::temp_dir().join(format!(
            "wsx-r11-binding-{}-{}",
            std::process::id(),
            SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        fs::create_dir(&disk).unwrap();
        let item = crate::store::Instance {
            id: "install-1".into(),
            registration: "WSX-omarchy-4.0.6-r11".into(),
            distribution: "WSX-omarchy".into(),
            image_version: "4.0.6-r11".into(),
            disk_directory: disk.clone(),
            owner_receipt: "release-pre-release:install-1".into(),
            phase: "imported".into(),
        };
        let receipt = json!({"schema_version":1,"installation_id":item.id,"distro_name":item.registration,"disk":disk,
            "channel":"pre-release","tag":"WSX-omarchy-4.0.6-r11","registration_guid":"{11111111-1111-1111-1111-111111111111}",
            "archive_sha256":"d27ba2a61818b8a6c3ed51ad44ca31279659c99e7d5deacc2603d1ba3d1ea841"});
        fs::write(
            disk.join("wsx-import.json"),
            serde_json::to_vec(&receipt).unwrap(),
        )
        .unwrap();
        assert!(verify_import_binding(&item, "11111111-1111-1111-1111-111111111111").is_ok());
        assert!(verify_import_binding(&item, "22222222-2222-2222-2222-222222222222").is_err());
        let mut cachyos = item.clone();
        cachyos.distribution = "WSX-cachyos-plasma".into();
        cachyos.image_version = "2026.11.4-r1".into();
        cachyos.registration = "WSX-cachyos-plasma-2026.11.4-r1".into();
        let mut cachyos_receipt = receipt.clone();
        cachyos_receipt["distro_name"] = json!(cachyos.registration);
        cachyos_receipt["tag"] = json!(cachyos.registration);
        cachyos_receipt["archive_sha256"] =
            json!("9db257a2353f6ac484808fca3ed4cc12cbf4df5b55239536f55147cb0e080d1f");
        fs::write(
            disk.join("wsx-import.json"),
            serde_json::to_vec(&cachyos_receipt).unwrap(),
        )
        .unwrap();
        assert!(verify_import_binding(&cachyos, "11111111-1111-1111-1111-111111111111").is_ok());
        assert!(verify_import_binding(&item, "11111111-1111-1111-1111-111111111111").is_err());
        cachyos.image_version = "2026.11.4-r2".into();
        assert!(verify_import_binding(&cachyos, "11111111-1111-1111-1111-111111111111").is_err());
        let mut bad = receipt;
        bad["archive_sha256"] = json!("0".repeat(64));
        fs::write(
            disk.join("wsx-import.json"),
            serde_json::to_vec(&bad).unwrap(),
        )
        .unwrap();
        assert!(verify_import_binding(&item, "11111111-1111-1111-1111-111111111111").is_err());
        fs::remove_dir_all(disk).unwrap();
    }
}
