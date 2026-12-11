//! Owned WSL imports from the shared verified cache; no account or desktop startup.
use serde_json::Value;

#[cfg(windows)]
fn hold_import_tar(path: &std::path::Path) -> Result<std::fs::File, String> {
    use std::os::windows::fs::OpenOptionsExt;
    std::fs::OpenOptions::new()
        .read(true)
        .share_mode(1)
        .open(path)
        .map_err(|e| format!("Open completed import tar; ownership retained: {e}"))
}

#[cfg(all(test, windows))]
#[test]
fn import_tar_guard_allows_read_but_prevents_cleanup() {
    let path = std::env::temp_dir().join(format!(
        "wsx-tar-guard-{}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    std::fs::write(&path, b"test").unwrap();
    let guard = hold_import_tar(&path).unwrap();
    assert_eq!(std::fs::read(&path).unwrap(), b"test");
    assert!(std::fs::remove_file(&path).is_err());
    drop(guard);
    std::fs::remove_file(path).unwrap();
}

pub fn candidate_test(tag: &str, max_tar_bytes: u64) -> Result<Value, String> {
    let canonical = crate::candidate::canonical_tag(tag)?;
    import_image(&canonical, Some(max_tar_bytes), None, None, None, None)
}

#[cfg(windows)]
pub(crate) fn release_image(
    tag: &str,
    channel: crate::release::Channel,
    cache: &std::path::Path,
    expected_manifest: &Value,
) -> Result<Value, String> {
    import_image(
        tag,
        None,
        Some(channel),
        Some(cache),
        None,
        Some(expected_manifest),
    )
}

#[cfg(windows)]
pub(crate) fn check_destination(name: &str) -> Result<(), String> {
    let root = crate::store::data_root()?;
    crate::candidate::reject_reparse(&root)?;
    let store = crate::store::Store::open(&root)?;
    check_name(name, &root, &store)
}

#[cfg(windows)]
fn discard_preparation(
    root: &std::path::Path,
    item: &crate::store::Instance,
) -> Result<(), String> {
    use std::{fs, io::ErrorKind};
    if !crate::cleanup::safe_id(&item.id)
        || item.owner_receipt != format!("release-pre-release:{}", item.id)
            && item.owner_receipt != format!("release-stable:{}", item.id)
        || item.disk_directory != root.join("instances").join(&item.id)
    {
        return Err("Unrecognized pre-import ownership; preparation files retained".into());
    }
    crate::candidate::reject_reparse(&item.disk_directory)?;
    match fs::remove_dir(&item.disk_directory) {
        Ok(()) => (),
        Err(error) if error.kind() == ErrorKind::NotFound => (),
        Err(error) => {
            return Err(format!(
                "Cannot remove pre-import instance directory: {error}"
            ))
        }
    }
    let tar = crate::candidate::temporary_root(root)?
        .join("import-tar")
        .join(format!("{}.tar", item.id));
    crate::candidate::reject_reparse(&tar)?;
    match fs::remove_file(&tar) {
        Ok(()) => Ok(()),
        Err(error) if error.kind() == ErrorKind::NotFound => Ok(()),
        Err(error) => Err(format!("Cannot remove pre-import archive: {error}")),
    }
}

#[cfg(all(test, windows))]
#[test]
fn pre_import_cleanup_refuses_a_populated_disk_directory() {
    use std::{
        fs,
        time::{SystemTime, UNIX_EPOCH},
    };
    let local = std::env::temp_dir().join(format!(
        "wsx-import-recovery-{}-{}",
        std::process::id(),
        SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos(),
    ));
    let root = local.join("WSX");
    let id = "install-123-456";
    let disk = root.join("instances").join(id);
    let tar = local
        .join("Temp")
        .join("WSX")
        .join("import-tar")
        .join(format!("{id}.tar"));
    fs::create_dir_all(&disk).unwrap();
    fs::create_dir_all(tar.parent().unwrap()).unwrap();
    fs::write(&tar, b"partial").unwrap();
    fs::write(disk.join("ext4.vhdx"), b"disk").unwrap();
    let item = crate::store::Instance {
        id: id.into(),
        registration: "WSX-ubuntu-test".into(),
        distribution: "WSX-ubuntu".into(),
        image_version: "test".into(),
        disk_directory: disk.clone(),
        owner_receipt: format!("release-pre-release:{id}"),
        phase: "preparing_import".into(),
    };
    assert!(discard_preparation(&root, &item).is_err());
    assert!(tar.is_file());
    fs::remove_file(disk.join("ext4.vhdx")).unwrap();
    discard_preparation(&root, &item).unwrap();
    assert!(!disk.exists());
    assert!(!tar.exists());
    discard_preparation(&root, &item).unwrap();
    fs::remove_dir_all(local).unwrap();
}

#[cfg(windows)]
fn check_name(
    name: &str,
    root: &std::path::Path,
    store: &crate::store::Store,
) -> Result<(), String> {
    let registrations = crate::platform::registration::list()?;
    if registrations
        .iter()
        .any(|r| r.name.eq_ignore_ascii_case(name))
    {
        return Err(format!(
            "WSL distro name already exists: {name}; no overwrite or adoption performed"
        ));
    }
    // Keep completed import history after an external unregister. A fresh import
    // gets a new directory and GUID; no old disk is deleted or reused.
    let mut index = store.read()?;
    let mut changed = false;
    for item in index
        .instances
        .iter_mut()
        .filter(|i| i.phase != "unregistered" && i.registration.eq_ignore_ascii_case(name))
    {
        if !matches!(item.phase.as_str(), "imported" | "preparing_import") {
            return Err(format!("An unfinished installation record owns {name}; inspect the previous operation before retrying"));
        }
        let normalize = |p: &std::path::Path| {
            p.to_string_lossy()
                .trim_start_matches("\\\\?\\")
                .trim_end_matches(['\\', '/'])
                .replace('/', "\\")
                .to_lowercase()
        };
        if registrations
            .iter()
            .any(|r| normalize(&r.disk) == normalize(&item.disk_directory))
        {
            return Err("Previous installation disk is still registered under another name; no replacement performed".into());
        }
        if item.phase == "preparing_import" {
            discard_preparation(root, item)?;
            eprintln!("Discarded incomplete preparation for {name}; the verified release cache is available for retry.");
        } else {
            eprintln!("Previous completed installation is no longer registered: {name}. History and files retained; a new import will use a new directory.");
        }
        item.phase = "unregistered".into();
        changed = true;
    }
    if changed {
        store.commit(index)?;
    }
    Ok(())
}

/// Import an exact local Ubuntu build whose manifest the operator has pinned.
pub fn local_ubuntu_image(
    tag: &str,
    directory: &std::path::Path,
    manifest_sha256: &str,
) -> Result<Value, String> {
    let request = crate::catalog::Request::parse(tag)?;
    if request.distribution != "WSX-ubuntu"
        || request.version.is_none()
        || manifest_sha256.len() != 64
        || !manifest_sha256
            .bytes()
            .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
    {
        return Err("Expected an exact Ubuntu tag and lowercase manifest SHA-256".into());
    }
    let tag = crate::candidate::canonical_tag(tag)?;
    import_image(
        &tag,
        None,
        None,
        Some(directory),
        Some(manifest_sha256),
        None,
    )
}

fn import_image(
    tag: &str,
    explicit_tar_limit: Option<u64>,
    channel: Option<crate::release::Channel>,
    acquired_cache: Option<&std::path::Path>,
    local_pin: Option<&str>,
    expected_manifest: Option<&Value>,
) -> Result<Value, String> {
    let request = crate::catalog::Request::parse(tag)?;
    if (channel.is_none() && local_pin.is_none() && request.distribution != "WSX-omarchy")
        || request.version.is_none()
    {
        return Err("An exact Omarchy candidate version is required".into());
    }
    #[cfg(not(windows))]
    {
        let _ = (
            explicit_tar_limit,
            acquired_cache,
            local_pin,
            expected_manifest,
        );
        Err("Candidate import requires Windows WSL 2".into())
    }
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        use std::{
            fs::{self, OpenOptions},
            process::{Command, Stdio},
            time::{SystemTime, UNIX_EPOCH},
        };
        let root = crate::store::data_root()?;
        crate::candidate::reject_reparse(&root)?;
        use std::os::windows::ffi::OsStrExt;
        #[link(name = "kernel32")]
        extern "system" {
            fn GetVolumePathNameW(path: *const u16, volume: *mut u16, size: u32) -> i32;
            fn GetDriveTypeW(root: *const u16) -> u32;
        }
        let root_w: Vec<u16> = root.as_os_str().encode_wide().chain(Some(0)).collect();
        let mut volume = [0u16; 32768];
        if unsafe { GetVolumePathNameW(root_w.as_ptr(), volume.as_mut_ptr(), volume.len() as u32) }
            == 0
            || unsafe { GetDriveTypeW(volume.as_ptr()) } != 3
        {
            return Err("WSL import requires a local fixed volume".into());
        }
        let store = crate::store::Store::open(&root)?;
        let cache = if local_pin.is_some() {
            acquired_cache
                .ok_or("Missing local bundle directory")?
                .to_path_buf()
        } else if let Some(path) = acquired_cache {
            let temporary = crate::candidate::temporary_root(&root)?
                .join("releases")
                .join(tag);
            let legacy = root.join("cache").join("releases").join(tag);
            if path != temporary && path != legacy {
                return Err(
                    "Acquired cache path is outside the admitted release directories".into(),
                );
            }
            path.to_path_buf()
        } else {
            crate::candidate::release_cache(&root, tag)?
        };
        crate::candidate::reject_reparse(&cache)?;
        let manifest = crate::catalog::verify_candidate_image(&cache)?;
        if expected_manifest.is_some_and(|expected| expected != &manifest) {
            return Err("Release cache changed before import; retry installation".into());
        }
        if crate::catalog::manifest_tag(&manifest)? != tag {
            return Err("Candidate manifest does not match requested tag".into());
        }
        if manifest["guest_interface_abi"] != 1 {
            return Err("Unsupported or unknown Guest ABI".into());
        }
        if let Some(pin) = local_pin {
            let path = cache.join("manifest.json");
            use std::io::Read;
            let mut raw = Vec::new();
            fs::File::open(&path)
                .and_then(|file| file.take(1024 * 1024 + 1).read_to_end(&mut raw))
                .map_err(|e| format!("Read pinned manifest: {e}"))?;
            use sha2::{Digest, Sha256};
            if raw.len() > 1024 * 1024
                || format!("{:x}", Sha256::digest(&raw)) != pin
                || serde_json::from_slice::<Value>(&raw).map_err(|e| e.to_string())? != manifest
                || !crate::compatibility::local_ubuntu_manifest(&manifest)
            {
                return Err("Local stock Ubuntu manifest differs from the pinned build".into());
            }
            crate::install::admit_new_manifest(
                tag,
                crate::release::Channel::PreRelease,
                &manifest,
            )?;
        } else if let Some(policy) = channel {
            crate::install::admit_manifest(tag, policy, &manifest)?;
        }
        let owned = channel.is_some() || local_pin.is_some();
        let label = if local_pin.is_some() {
            "local-ubuntu"
        } else {
            channel.map(|p| p.label()).unwrap_or("legacy-candidate")
        };
        if let Some(error) = local_pin
            .is_none()
            .then(|| crate::cleanup::record_cache_use(&cache, tag).err())
            .flatten()
        {
            eprintln!("Cache maintenance tracking unavailable: {error}");
        }
        let xz = manifest["archive_format"] == "tar.xz";
        let available = crate::candidate::available(&root)?;
        let max_tar_bytes = if xz {
            let unpacked = manifest["unpacked_size"]
                .as_u64()
                .ok_or("Missing estimated unpacked size")?;
            let minimum = unpacked
                .checked_add(1024 * 1024 * 1024)
                .ok_or("Import space requirement exceeds the supported limit")?;
            if available < minimum {
                return Err(format!("Insufficient free space for streaming WSL import: {} bytes available, at least {minimum} bytes required", available));
            }
            0
        } else {
            let required = manifest["installation_space_required"]
                .as_u64()
                .ok_or("Missing installation space estimate")?;
            let budget = crate::install::tar_budget(available, required)?;
            let max_tar_bytes = explicit_tar_limit.unwrap_or(budget);
            if max_tar_bytes == 0 || max_tar_bytes > budget {
                return Err(
                    "Explicit tar limit exceeds available workspace or the 64 GiB limit".into(),
                );
            }
            max_tar_bytes
        };
        let nonce = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(|e| e.to_string())?
            .as_nanos();
        let id = format!(
            "{}-{}-{nonce}",
            if owned { "install" } else { "candidate" },
            std::process::id()
        );
        let registration = if local_pin.is_some() {
            format!("WSX-Local-{tag}")
        } else {
            match channel {
                Some(policy) => crate::install::distro_name(tag, policy)?,
                None => format!("WSX-Test-Omarchy-{nonce}-{}", std::process::id()),
            }
        };
        check_name(&registration, &root, &store)?;
        // WSL's own list is a second preflight authority before any owned disk exists.
        if crate::platform::registrations(false)?
            .iter()
            .any(|n| n.eq_ignore_ascii_case(&registration))
        {
            return Err("WSL registration already exists".into());
        }
        let disks = root.join("instances");
        crate::candidate::reject_reparse(&disks)?;
        fs::create_dir_all(&disks).map_err(|e| format!("Create instance parent: {e}"))?;
        crate::candidate::reject_reparse(&disks)?;
        let disk = disks.join(&id);
        if disk.exists() {
            return Err("Instance disk directory already exists".into());
        }
        let tar_parent = crate::candidate::temporary_root(&root)?.join("import-tar");
        if !xz {
            crate::candidate::reject_reparse(&tar_parent)?;
            fs::create_dir_all(&tar_parent)
                .map_err(|e| format!("Create import tar directory: {e}"))?;
            crate::candidate::reject_reparse(&tar_parent)?;
        }
        let tar = tar_parent.join(format!("{id}.tar"));
        let mut index = store.read()?;
        index.instances.push(crate::store::Instance {
            id: id.clone(),
            registration: registration.clone(),
            distribution: request.distribution,
            image_version: request.version.unwrap(),
            disk_directory: disk.clone(),
            owner_receipt: match channel {
                Some(policy) => format!("release-{}:{id}", policy.label()),
                None if local_pin.is_some() => format!("local-ubuntu:{id}"),
                None => format!("candidate-test:{id}"),
            },
            phase: if owned {
                "preparing_import"
            } else {
                "preparing_test_import"
            }
            .into(),
        });
        store.commit(index)?;
        fs::create_dir(&disk).map_err(|e| {
            format!("Create exclusive instance directory; ownership record retained: {e}")
        })?;
        let archives = crate::catalog::archive_paths(&cache, &manifest)?;
        let archive_size = manifest["compressed_size"]
            .as_u64()
            .ok_or("Missing compressed size")?;
        let archive_hash = manifest["sha256"].as_str().ok_or("Missing archive hash")?;
        let prepared = if xz {
            eprintln!("Verifying xz volumes for {registration}");
            crate::decode::open_verified_xz(&archives, archive_size, archive_hash).map(Some)
        } else {
            eprintln!(
                "Decoding verified rootfs to tar for {registration} (limit {max_tar_bytes} bytes)"
            );
            crate::decode::decode_parts_to_tar(
                &archives,
                &tar,
                max_tar_bytes,
                archive_size,
                archive_hash,
                manifest["unpacked_size"]
                    .as_u64()
                    .ok_or("Missing estimated unpacked size")?,
            )
            .map(|_| None)
        };
        let mut xz_volumes = match prepared {
            Ok(reader) => reader,
            Err(error) => {
                if owned {
                    check_name(&registration, &root, &store).map_err(|cleanup| {
                        format!("{error}; automatic preparation cleanup failed: {cleanup}")
                    })?;
                    if error == "Decoded tar exceeds output limit; partial file retained" {
                        return Err(format!("Decoded tar is larger than the available {max_tar_bytes}-byte workspace. Free more disk space and retry; the verified download was retained."));
                    }
                }
                return Err(error);
            }
        };
        // Keep the decoded zstd tar readable and protected for the import.
        let _tar_guard = (!xz).then(|| hold_import_tar(&tar)).transpose()?;
        let mut index = store.read()?;
        index
            .instances
            .iter_mut()
            .find(|i| i.id == id)
            .ok_or("Missing import ownership")?
            .phase = if owned { "importing" } else { "importing_test" }.into();
        store.commit(index)?;
        let diagnostics = root.join("diagnostics");
        crate::candidate::reject_reparse(&diagnostics)?;
        fs::create_dir_all(&diagnostics).map_err(|e| format!("Create diagnostics: {e}"))?;
        let log = OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(diagnostics.join(format!("{id}-import.stdout")))
            .map_err(|e| format!("Create import output: {e}"))?;
        let error = OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(diagnostics.join(format!("{id}-import.stderr")))
            .map_err(|e| format!("Create import error log: {e}"))?;
        #[link(name = "kernel32")]
        extern "system" {
            fn GetSystemDirectoryW(path: *mut u16, size: u32) -> u32;
        }
        let mut buf = [0u16; 32768];
        let n = unsafe { GetSystemDirectoryW(buf.as_mut_ptr(), buf.len() as u32) } as usize;
        if n == 0 || n >= buf.len() {
            return Err("Cannot locate Windows system directory; import record retained".into());
        }
        let system =
            String::from_utf16(&buf[..n]).map_err(|_| "Invalid Windows system directory")?;
        // Ctrl+C is deferred at the WSL import safe point; never kill an import.
        let _control = crate::platform::import_control::DeferredInterrupt::new()?;
        eprintln!(
            "Importing {registration} into WSL 2; interruption is deferred until import returns"
        );
        crate::install_progress::report("importing", &registration, 0, None);
        let mut import = Command::new(std::path::Path::new(&system).join("wsl.exe"));
        import
            .arg("--import")
            .arg(&registration)
            .arg(&disk)
            .stdin(Stdio::null())
            .stdout(Stdio::from(log))
            .stderr(Stdio::from(error))
            .creation_flags(0x08000000);
        let status = if let Some(volumes) = xz_volumes.as_mut() {
            let mut child = import
                .arg("-")
                .args(["--version", "2"])
                .stdin(Stdio::piped())
                .spawn()
                .map_err(|e| format!("Start WSL import; owned state retained: {e}"))?;
            let sent = match child.stdin.take() {
                Some(mut input) => std::io::copy(volumes, &mut input),
                None => Err(std::io::Error::other("WSL import stdin is unavailable")),
            };
            let status = child
                .wait()
                .map_err(|e| format!("Wait for WSL import: {e}"))?;
            if let Err(error) = sent {
                return Err(format!("Stream xz volumes to WSL: {error} ({status}); owned disk and diagnostics retained for {registration}"));
            }
            status
        } else {
            import
                .arg(&tar)
                .args(["--version", "2"])
                .status()
                .map_err(|e| format!("Start WSL import; owned state retained: {e}"))?
        };
        if !status.success() {
            return Err(format!("WSL import failed ({status}); owned disk and diagnostics retained for {registration}"));
        }
        crate::install_progress::report("finalizing", &registration, 0, None);
        if !crate::platform::registrations(false)?
            .iter()
            .any(|n| n.eq_ignore_ascii_case(&registration))
        {
            return Err(
                "WSL import exited successfully but registration was not observed; state retained"
                    .into(),
            );
        }
        let observed = crate::platform::registration::list()?;
        let registered: Vec<_> = observed
            .iter()
            .filter(|r| r.name.eq_ignore_ascii_case(&registration))
            .collect();
        if registered.len() != 1
            || registered[0].version != 2
            || fs::canonicalize(&registered[0].disk)
                .map_err(|e| format!("Resolve WSL disk: {e}"))?
                != fs::canonicalize(&disk).map_err(|e| e.to_string())?
        {
            return Err(
                "Imported WSL registration path/version mismatch; owned state retained".into(),
            );
        }
        let receipt = serde_json::json!({"schema_version":1,"installation_id":id,"distro_name":registration,
            "registration_guid":registered[0].guid,"disk":disk,"tag":tag,
            "channel":label,"archive_sha256":manifest["sha256"],
            "release_manifest_sha256":crate::compatibility::manifest_digest(&manifest)?,"release_manifest":manifest});
        use std::io::Write;
        let mut receipt_file = OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(disk.join("wsx-import.json"))
            .map_err(|e| format!("Create import receipt; ownership retained: {e}"))?;
        receipt_file
            .write_all(&serde_json::to_vec_pretty(&receipt).map_err(|e| e.to_string())?)
            .and_then(|_| receipt_file.sync_all())
            .map_err(|e| format!("Commit import receipt: {e}"))?;
        let mut index = store.read()?;
        let imported_phase = if owned {
            "imported"
        } else {
            "imported_test_path_unverified"
        };
        index
            .instances
            .iter_mut()
            .find(|i| i.id == id)
            .ok_or("Missing import ownership")?
            .phase = imported_phase.into();
        store.commit(index)?;
        let mut result = serde_json::json!({"installation_id":id,"distro_name":registration,"registration_guid":registered[0].guid,
            "disk":disk,"tar":tar,"phase":"imported","channel":label,
            "tag":tag,"initialized":false,"desktop":"not_started","registration_path_verified":true,
            "minimum_core_version":manifest["minimum_wsx_core_version"],
            "scope":"Verified rootfs imported into an owned WSL 2 registration; account and graphics runtime require separate admission"});
        if !owned {
            result["id"] = serde_json::json!(id);
            result["registration"] = serde_json::json!(registration);
        }
        Ok(result)
    }
}
