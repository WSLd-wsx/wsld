//! Release protocol admission. A verified digest is not a publisher signature.
use serde::Deserialize;
use serde_json::{json, Value};
use sha2::{Digest, Sha256};
use std::{
    collections::BTreeMap,
    fs::{self, File},
    io::Read,
    path::{Component, Path},
};
pub(crate) const DISTROS: [&str; 9] = [
    "WSX-cachyos-plasma",
    "WSX-omarchy",
    "WSX-ubuntu",
    "WSX-debian",
    "WSX-fedora-workstation",
    "WSX-fedora-kde",
    "WSX-nixos",
    "WSX-popos",
    "WSX-kali",
];
const CACHYOS_ISO_PREFIX: &str = "WSX-CachyOS";
#[derive(Debug, PartialEq, Eq)]
pub struct Request {
    pub distribution: String,
    pub version: Option<String>,
}
impl Request {
    pub fn parse(input: &str) -> Result<Self, String> {
        if let Some(version) = version_suffix(input, CACHYOS_ISO_PREFIX) {
            if cachyos_iso_order(version).is_some() {
                return Ok(Self {
                    distribution: "WSX-cachyos-plasma".into(),
                    version: Some(version.into()),
                });
            }
        }
        for distro in DISTROS {
            if input.eq_ignore_ascii_case(distro) {
                return Ok(Self {
                    distribution: distro.into(),
                    version: None,
                });
            }
            if let Some(version) = version_suffix(input, distro) {
                let mut version = version.to_ascii_lowercase();
                if distro == "WSX-kali" && version.get(4..6) == Some("-w") {
                    version.replace_range(5..6, "W");
                }
                order_for(distro, &version)?;
                return Ok(Self {
                    distribution: distro.into(),
                    version: Some(version),
                });
            }
        }
        Err("Unknown distribution ID or invalid explicit version".into())
    }
}

/// Display only. An unregistered tag cannot authorize installation.
pub(crate) fn pending_version(tag: &str) -> Option<&str> {
    if DISTROS
        .iter()
        .chain([&CACHYOS_ISO_PREFIX])
        .any(|id| tag.eq_ignore_ascii_case(id) || version_suffix(tag, id).is_some())
    {
        return None;
    }
    let (offset, _) = tag
        .match_indices('-')
        .find(|(i, _)| *i > 4 && tag.as_bytes().get(i + 1).is_some_and(u8::is_ascii_digit))?;
    Some(&tag[offset + 1..])
}

fn version_suffix<'a>(input: &'a str, prefix: &str) -> Option<&'a str> {
    let (head, suffix) = (input.get(..prefix.len())?, input.get(prefix.len()..)?);
    head.eq_ignore_ascii_case(prefix).then_some(())?;
    suffix.strip_prefix('-')
}

fn cachyos_iso_order(version: &str) -> Option<[u64; 4]> {
    let (date, run) = match version.split_once('-') {
        Some((date, run)) => {
            let run = numeric(run).ok().filter(|run| *run > 0)?;
            (date, run)
        }
        None => (version, 0),
    };
    if date.len() != 6 || date.starts_with('0') || !date.bytes().all(|digit| digit.is_ascii_digit())
    {
        return None;
    }
    let year = 2000 + date[..2].parse::<u64>().ok()?;
    let month = date[2..4].parse::<u64>().ok()?;
    let day = date[4..].parse::<u64>().ok()?;
    let days = match month {
        2 if year % 4 == 0 => 29,
        2 => 28,
        4 | 6 | 9 | 11 => 30,
        1 | 3 | 5 | 7 | 8 | 10 | 12 => 31,
        _ => return None,
    };
    (day > 0 && day <= days).then_some([year, month, day, run])
}

fn numeric(value: &str) -> Result<u64, String> {
    if value.is_empty()
        || !value.bytes().all(|c| c.is_ascii_digit())
        || value.len() > 1 && value.starts_with('0')
    {
        return Err("Invalid numeric version component".into());
    }
    value
        .parse()
        .map_err(|_| "Version component overflow".into())
}
pub(crate) fn semver(value: &str) -> Result<[u64; 3], String> {
    let items: Vec<_> = value.split('.').collect();
    if items.len() != 3 {
        return Err("Expected stable semantic version".into());
    }
    Ok([numeric(items[0])?, numeric(items[1])?, numeric(items[2])?])
}
fn kali_point(value: &str) -> Result<[u64; 3], String> {
    let (year, point) = value.split_once('.').ok_or("Expected Kali YYYY.POINT")?;
    let (point, letter) = match point.as_bytes().last().copied() {
        Some(c @ b'a'..=b'z') => (&point[..point.len() - 1], u64::from(c - b'a' + 1)),
        _ => (point, 0),
    };
    let year = numeric(year)?;
    let point = numeric(point)?;
    if !(2000..=2099).contains(&year) || point == 0 {
        return Err("Invalid Kali Live ISO release".into());
    }
    Ok([year, point, letter])
}

fn kali_order(value: &str) -> Result<[u64; 4], String> {
    let (base, run) = match value.rsplit_once('-') {
        Some((_, week)) if week.starts_with('W') => (value, 0),
        Some((base, run)) => {
            let run = numeric(run)?;
            if run == 0 {
                return Err("Kali run ID must be positive".into());
            }
            (base, run)
        }
        None => (value, 0),
    };
    // Historical ISO weeks sort below point releases in the same year.
    if let Some((year, week)) = base.split_once("-W") {
        let year = numeric(year)?;
        if !(2000..=2099).contains(&year)
            || week.len() != 2
            || !week.bytes().all(|c| c.is_ascii_digit())
        {
            return Err("Expected Kali YYYY-Www".into());
        }
        let week = week.parse::<u64>().map_err(|_| "Invalid Kali week")?;
        let prev = year - 1;
        let jan1 = (prev + prev / 4 - prev / 100 + prev / 400) % 7; // Monday = 0
        let long = jan1 == 3 || (jan1 == 2 && year % 4 == 0);
        if !(1..=52 + u64::from(long)).contains(&week) {
            return Err("Invalid Kali ISO week".into());
        }
        return Ok([year, 0, week, run]);
    }
    let [year, point, letter] = kali_point(base)?;
    Ok([year, point, letter, run])
}

pub(crate) fn order_for(distro: &str, value: &str) -> Result<[u64; 4], String> {
    if distro == "WSX-kali" {
        return kali_order(value);
    }
    if distro == "WSX-cachyos-plasma" {
        if let Some(order) = cachyos_iso_order(value) {
            return Ok(order);
        }
    }
    let (base, revision) = match value.split_once('-') {
        Some((base, suffix)) => {
            let revision = numeric(suffix.strip_prefix('r').unwrap_or(suffix))?;
            if revision == 0 {
                return Err("Revision or run ID must be positive".into());
            }
            (base, revision)
        }
        None => (value, 0),
    };
    if matches!(distro, "WSX-fedora-workstation" | "WSX-fedora-kde") {
        let release = numeric(base)?;
        if release == 0 || value.contains("-r") {
            return Err("Expected Fedora RELEASE[-RUN_ID]".into());
        }
        return Ok([release, 0, 0, revision]);
    }
    let parts: Vec<_> = base.split('.').collect();
    if distro == "WSX-debian" && (parts.len() != 3 || parts[0] == "0" || value.contains("-r")) {
        return Err("Expected Debian MAJOR.MINOR.PATCH[-RUN_ID]".into());
    }
    let (major, minor, patch) = match parts.as_slice() {
        [major, minor] => (*major, *minor, 0),
        [major, minor, patch] => (*major, *minor, numeric(patch)?),
        _ => return Err("Expected a two- or three-part image version".into()),
    };
    if distro == "WSX-popos" && (parts.len() != 2 || value.contains("-r")) {
        return Err("Expected Pop!_OS YY.MM or YY.MM-RUN_ID".into());
    }
    let minor = if distro == "WSX-nixos" {
        if major.len() != 2 || parts.len() != 2 || value.contains("-r") {
            return Err("Expected NixOS YY.MM[-RUN_ID]".into());
        }
        match minor {
            "05" => 5,
            "11" => 11,
            _ => return Err("Expected NixOS release month 05 or 11".into()),
        }
    } else if matches!(distro, "WSX-ubuntu" | "WSX-popos") {
        if major.len() != 2 {
            return Err("Expected a two-digit release year".into());
        }
        match minor {
            "04" => 4,
            "10" => 10,
            _ => return Err("Expected release month 04 or 10".into()),
        }
    } else {
        numeric(minor)?
    };
    Ok([numeric(major)?, minor, patch, revision])
}
pub(crate) fn rolling_image(distribution: &str, version: &str) -> bool {
    if distribution == "WSX-kali" {
        return kali_order(version).is_ok_and(|order| order[3] == 0);
    }
    !version.contains('-')
        && (matches!(
            distribution,
            "WSX-ubuntu"
                | "WSX-popos"
                | "WSX-debian"
                | "WSX-fedora-workstation"
                | "WSX-fedora-kde"
                | "WSX-nixos"
        ) || (distribution == "WSX-cachyos-plasma" && cachyos_iso_order(version).is_some()))
}

pub(crate) fn image_tag(distribution: &str, version: &str) -> String {
    let prefix = match distribution {
        "WSX-cachyos-plasma" if cachyos_iso_order(version).is_some() => CACHYOS_ISO_PREFIX,
        "WSX-kali" => "WSX-Kali",
        "WSX-nixos" => "WSX-NixOS",
        "WSX-fedora-kde" => "WSX-Fedora-KDE",
        "WSX-fedora-workstation" => "WSX-Fedora-Workstation",
        "WSX-debian" => "WSX-Debian",
        "WSX-popos" => "WSX-PopOS",
        "WSX-ubuntu" if !version.contains("-r") => "WSX-Ubuntu",
        "WSX-omarchy" if !version.contains("-r") => "WSX-Omarchy",
        _ => distribution,
    };
    format!("{prefix}-{version}")
}

pub(crate) const ARCHIVE_FORMATS: [&str; 2] = ["tar.zst", "tar.xz"];
pub(crate) const PAYLOAD_METADATA: [&str; 4] = [
    "manifest.json",
    "SHA256SUMS",
    "sources.json",
    "validation.json",
];
pub(crate) const SOURCE_ARCHIVES_V1: [&str; 3] = [
    "component-sources.tar",
    "component-materials.json",
    "component-source.json",
];
pub(crate) const SOURCE_ARCHIVES_V2: [&str; 3] = [
    "image-recipe.tar.gz",
    "graphics-sources.json",
    "component-source.json",
];

pub(crate) fn manifest_tag(manifest: &Value) -> Result<String, String> {
    Ok(image_tag(
        field(manifest, "distribution_id")?,
        field(manifest, "image_version")?,
    ))
}

fn field<'a>(v: &'a Value, key: &str) -> Result<&'a str, String> {
    v.get(key)
        .and_then(Value::as_str)
        .ok_or_else(|| format!("Missing string field: {key}"))
}
fn size(v: &Value, key: &str) -> Result<u64, String> {
    v.get(key)
        .and_then(Value::as_u64)
        .filter(|n| *n > 0)
        .ok_or_else(|| format!("Invalid positive size: {key}"))
}
fn hex(v: &str, n: usize) -> bool {
    v.len() == n
        && v.bytes()
            .all(|c| c.is_ascii_digit() || (b'a'..=b'f').contains(&c))
}
fn read_json(path: &Path, limit: u64) -> Result<Value, String> {
    let file = File::open(path).map_err(|e| format!("Read {}: {e}", path.display()))?;
    let mut bytes = Vec::new();
    file.take(limit + 1)
        .read_to_end(&mut bytes)
        .map_err(|e| e.to_string())?;
    if bytes.len() as u64 > limit {
        return Err("Metadata exceeds size limit".into());
    }
    serde_json::from_slice(&bytes).map_err(|e| format!("Invalid JSON {}: {e}", path.display()))
}
pub(crate) fn validate_manifest(m: &Value) -> Result<(), String> {
    for key in [
        "schema_version",
        "distribution_id",
        "image_version",
        "guest_interface_abi",
        "minimum_wsx_core_version",
        "kernel_requirements",
        "validation",
    ] {
        if m.get(key).is_none() {
            return Err(format!("Missing manifest field: {key}"));
        }
    }
    if m["schema_version"] != 1 {
        return Err("Unsupported manifest schema".into());
    }
    let distro = field(m, "distribution_id")?;
    if !DISTROS.contains(&distro) {
        return Err("Unknown manifest distribution".into());
    }
    let version = field(m, "image_version")?;
    let v = order_for(distro, version)?;
    let upstream = version.split_once('-').map_or(version, |(base, _)| base);
    let revision = size(m, "wsx_revision")?;
    let format = field(m, "archive_format")?;
    if distro == "WSX-kali" {
        let iso = field(m, "upstream_release")?;
        kali_point(iso)?;
        if (v[1] != 0 && iso != upstream)
            || (v[3] != 0 && revision != v[3])
            || format != "tar.xz"
            || m["graphics_stack"] != "kali-system"
        {
            return Err("Invalid Kali Live image contract".into());
        }
    } else if (version.contains("-r") && revision != v[3])
        || field(m, "upstream_release")?.trim_start_matches('v') != upstream
    {
        return Err("Manifest version components disagree".into());
    }
    if distro == "WSX-popos"
        && ((v[3] != 0 && revision != v[3])
            || format != "tar.xz"
            || m["graphics_stack"] != "popos-system")
    {
        return Err("Invalid Pop!_OS COSMIC image contract".into());
    }
    if distro == "WSX-nixos"
        && ((v[3] != 0 && revision != v[3])
            || format != "tar.xz"
            || m["graphics_stack"] != "nixos-system")
    {
        return Err("Invalid NixOS GNOME image contract".into());
    }
    if matches!(distro, "WSX-fedora-workstation" | "WSX-fedora-kde")
        && ((v[3] != 0 && revision != v[3])
            || format != "tar.xz"
            || m["graphics_stack"] != "fedora-system")
    {
        return Err("Invalid Fedora image contract".into());
    }
    if distro == "WSX-debian"
        && ((v[3] != 0 && revision != v[3])
            || format != "tar.xz"
            || m["graphics_stack"] != "debian-system")
    {
        return Err("Invalid Debian Live image contract".into());
    }
    if m["architecture"] != "x86_64" || !ARCHIVE_FORMATS.contains(&format) {
        return Err("Unsupported architecture/archive format".into());
    }
    if field(m, "asset_name")? != format!("{}-x86_64.rootfs.{format}", image_tag(distro, version)) {
        return Err("Archive name mismatch".into());
    }
    for key in ["sha256", "build_identity"] {
        if !hex(field(m, key)?, 64) {
            return Err(format!("Invalid digest: {key}"));
        }
    }
    if !hex(field(m, "build_commit")?, 40) {
        return Err("Invalid commit: build_commit".into());
    }
    let (requires_image_digest, requires_upstream_commit) = match distro {
        "WSX-ubuntu"
        | "WSX-debian"
        | "WSX-fedora-workstation"
        | "WSX-fedora-kde"
        | "WSX-popos"
        | "WSX-nixos"
        | "WSX-kali" => (true, false),
        "WSX-cachyos-plasma" if cachyos_iso_order(version).is_some() => (true, false),
        "WSX-omarchy" => (!version.contains("-r"), true),
        _ => (false, true),
    };
    if requires_upstream_commit && !hex(field(m, "upstream_commit")?, 40) {
        return Err("Invalid commit: upstream_commit".into());
    }
    if requires_image_digest && !hex(field(m, "upstream_image_sha256")?, 64) {
        return Err("Invalid upstream image digest".into());
    }
    archive_assets(m)?;
    if size(m, "installation_space_required")? < size(m, "unpacked_size")? {
        return Err("Installation space estimate is inconsistent".into());
    }
    let graphics = m["graphics_components"]
        .as_array()
        .filter(|v| !v.is_empty())
        .ok_or("Missing graphics component closure")?;
    for component in graphics {
        if field(component, "name")?.is_empty()
            || field(component, "version")?.is_empty()
            || !hex(field(component, "inputs_sha256")?, 64)
        {
            return Err("Invalid graphics component".into());
        }
    }
    if m["kernel_requirements"]
        .as_object()
        .is_none_or(|v| v.is_empty())
    {
        return Err("Missing kernel requirements".into());
    }
    let cpu = &m["cpu_requirements"];
    if !cpu.is_null() && *cpu != json!({"architecture_level":"x86-64-v3"})
        || distro == "WSX-cachyos-plasma" && cpu.is_null()
    {
        return Err("Unknown or missing CPU requirement".into());
    }
    if !m["guest_interface_abi"].is_null()
        && m["guest_interface_abi"].as_u64().is_none_or(|v| v == 0)
    {
        return Err("Invalid Guest ABI".into());
    }
    if !m["minimum_wsx_core_version"].is_null() {
        semver(field(m, "minimum_wsx_core_version")?)?;
    }
    for stage in ["build", "offline"] {
        if !["passed", "failed", "not_run"].contains(&field(&m["validation"], stage)?) {
            return Err("Unknown validation status".into());
        }
    }
    // Accept historical build reports without treating them as acceptance evidence.
    for stage in ["wsl_boot", "gpu_first_frame", "desktop", "stability"] {
        if m["validation"].get(stage).is_some()
            && !["passed", "failed", "not_run"].contains(&field(&m["validation"], stage)?)
        {
            return Err("Unknown validation status".into());
        }
    }
    if m["validation"]["build"] != "passed" || m["validation"]["offline"] != "passed" {
        return Err("Basic image validation has not passed".into());
    }
    Ok(())
}
#[derive(Deserialize, PartialEq, Eq)]
#[serde(deny_unknown_fields)]
struct Asset {
    sha256: String,
    size: u64,
}
pub(crate) const MAX_ARCHIVE_PARTS: usize = 16;

pub(crate) fn archive_part_name(archive: &str, index: usize) -> String {
    format!("{archive}.part{index:02}")
}

fn archive_assets(manifest: &Value) -> Result<BTreeMap<String, Asset>, String> {
    let name = field(manifest, "asset_name")?;
    let compressed = size(manifest, "compressed_size")?;
    let Some(parts) = manifest.get("archive_parts") else {
        return Ok(BTreeMap::from([(
            name.to_owned(),
            Asset {
                size: compressed,
                sha256: field(manifest, "sha256")?.to_owned(),
            },
        )]));
    };
    let parts: Vec<Asset> =
        serde_json::from_value(parts.clone()).map_err(|_| "Invalid archive parts")?;
    if !(2..=MAX_ARCHIVE_PARTS).contains(&parts.len())
        || parts
            .iter()
            .any(|part| part.size == 0 || part.size >= 1 << 31 || !hex(&part.sha256, 64))
        || parts.iter().map(|part| part.size).sum::<u64>() != compressed
    {
        return Err("Invalid split archive".into());
    }
    Ok(parts
        .into_iter()
        .enumerate()
        .map(|(index, part)| (archive_part_name(name, index + 1), part))
        .collect())
}

pub(crate) fn archive_paths(
    directory: &Path,
    manifest: &Value,
) -> Result<Vec<std::path::PathBuf>, String> {
    archive_assets(manifest).map(|assets| {
        assets
            .into_keys()
            .map(|name| directory.join(name))
            .collect()
    })
}

fn safe_name(name: &str) -> bool {
    !name.is_empty()
        && !name.contains(['\\', '/', ':'])
        && Path::new(name)
            .components()
            .all(|c| matches!(c, Component::Normal(_)))
}
pub fn hash_file(path: &Path, expected: u64) -> Result<String, String> {
    let mut file = File::open(path).map_err(|e| format!("Open payload {}: {e}", path.display()))?;
    if !file.metadata().map_err(|e| e.to_string())?.is_file() {
        return Err("Payload is not a regular file".into());
    }
    let mut hash = Sha256::new();
    let mut total = 0u64;
    let mut buffer = [0u8; 128 * 1024];
    loop {
        let n = file
            .read(&mut buffer)
            .map_err(|e| format!("Read payload: {e}"))?;
        if n == 0 {
            break;
        }
        total = total.checked_add(n as u64).ok_or("Payload size overflow")?;
        if total > expected {
            return Err("Payload exceeds declared size".into());
        }
        hash.update(&buffer[..n]);
    }
    if total != expected {
        return Err("Truncated payload".into());
    }
    Ok(format!("{:x}", hash.finalize()))
}
pub fn verify_directory(directory: &Path) -> Result<Value, String> {
    verify_directory_inner(directory, false)
}
pub fn verify_candidate_image(directory: &Path) -> Result<Value, String> {
    verify_directory_inner(directory, true)
}
fn verify_directory_inner(directory: &Path, skip_source_archives: bool) -> Result<Value, String> {
    let completion = read_json(&directory.join("completion.json"), 1024 * 1024)?;
    if completion["schema_version"] != 1 {
        return Err("Unsupported completion schema".into());
    }
    let assets: BTreeMap<String, Asset> = serde_json::from_value(completion["assets"].clone())
        .map_err(|e| format!("Invalid completion assets: {e}"))?;
    if !(5..=PAYLOAD_METADATA.len() + MAX_ARCHIVE_PARTS + SOURCE_ARCHIVES_V1.len())
        .contains(&assets.len())
    {
        return Err("Unsupported completion payload count".into());
    }
    let mut verified_metadata = BTreeMap::new();
    for (name, asset) in &assets {
        if !safe_name(name) || !hex(&asset.sha256, 64) || asset.size == 0 {
            return Err("Unsafe or invalid completion entry".into());
        }
        if skip_source_archives
            && ["component-sources.tar", "image-recipe.tar.gz"].contains(&name.as_str())
        {
            continue;
        }
        let path = directory.join(name);
        if fs::symlink_metadata(&path)
            .map_err(|e| e.to_string())?
            .file_type()
            .is_symlink()
        {
            return Err("Payload symlinks are rejected".into());
        }
        let digest = if [
            "manifest.json",
            "sources.json",
            "validation.json",
            "SHA256SUMS",
            "component-materials.json",
            "component-source.json",
            "graphics-sources.json",
        ]
        .contains(&name.as_str())
        {
            let limit = if [
                "sources.json",
                "component-materials.json",
                "graphics-sources.json",
            ]
            .contains(&name.as_str())
            {
                32 * 1024 * 1024
            } else if name == "SHA256SUMS" {
                65536
            } else {
                1024 * 1024
            };
            if asset.size > limit {
                return Err("Metadata exceeds size limit".into());
            }
            let mut bytes = Vec::new();
            File::open(&path)
                .map_err(|e| e.to_string())?
                .take(limit + 1)
                .read_to_end(&mut bytes)
                .map_err(|e| e.to_string())?;
            if bytes.len() as u64 != asset.size {
                return Err("Metadata size mismatch".into());
            }
            let digest = format!("{:x}", Sha256::digest(&bytes));
            verified_metadata.insert(name.clone(), bytes);
            digest
        } else {
            hash_file(&path, asset.size)?
        };
        if digest != asset.sha256 {
            return Err(format!("Payload SHA-256 mismatch: {name}"));
        }
    }
    for name in [
        "manifest.json",
        "SHA256SUMS",
        "sources.json",
        "validation.json",
    ] {
        if !assets.contains_key(name) {
            return Err(format!("Missing completion payload: {name}"));
        }
    }
    let metadata = |name: &str| -> Result<Value, String> {
        serde_json::from_slice(
            verified_metadata
                .get(name)
                .ok_or("Missing verified metadata")?,
        )
        .map_err(|e| format!("Invalid {name}: {e}"))
    };
    let m = metadata("manifest.json")?;
    validate_manifest(&m)?;
    let mut required: std::collections::BTreeSet<String> = [
        "manifest.json",
        "SHA256SUMS",
        "sources.json",
        "validation.json",
    ]
    .into_iter()
    .map(String::from)
    .collect();
    let archives = archive_assets(&m)?;
    required.extend(archives.keys().cloned());
    let source_names: &[&str] = match m.get("source_delivery_schema") {
        None => &[],
        Some(Value::Number(n)) if n.as_u64() == Some(1) => &SOURCE_ARCHIVES_V1,
        Some(Value::Number(n)) if n.as_u64() == Some(2) => &SOURCE_ARCHIVES_V2,
        _ => return Err("Unsupported source delivery schema".into()),
    };
    required.extend(source_names.iter().map(|s| s.to_string()));
    if assets
        .keys()
        .cloned()
        .collect::<std::collections::BTreeSet<_>>()
        != required
    {
        return Err("Completion payload set does not match manifest schema".into());
    }
    if m["build_identity"] != completion["build_identity"] {
        return Err("Completion build identity mismatch".into());
    }
    if archives
        .iter()
        .any(|(name, record)| assets.get(name) != Some(record))
    {
        return Err("Archive manifest mismatch".into());
    }
    let validation = metadata("validation.json")?;
    if validation != m["validation"] {
        return Err("Validation report and manifest disagree".into());
    }
    let sources = metadata("sources.json")?;
    if sources["build_inputs"]["build_identity"] != m["build_identity"]
        || sources["build_inputs"]["build_commit"] != m["build_commit"]
    {
        return Err("Sources identity/commit mismatch".into());
    }
    if !source_names.is_empty() {
        let delivery = &sources["component_source_delivery"];
        if delivery["schema_version"] != m["source_delivery_schema"] {
            return Err("Source delivery schema mismatch".into());
        }
        let files = delivery["files"]
            .as_array()
            .ok_or("Missing source delivery files")?;
        if files.len() != source_names.len() {
            return Err("Incorrect source delivery file count".into());
        }
        for (entry, expected_name) in files.iter().zip(source_names) {
            let asset = assets
                .get(*expected_name)
                .ok_or("Missing source delivery asset")?;
            if entry["name"] != *expected_name
                || entry["sha256"] != asset.sha256
                || entry["size"].as_u64() != Some(asset.size)
            {
                return Err("Source delivery metadata differs from completion".into());
            }
        }
        let receipt = metadata("component-source.json")?;
        if receipt != sources["component_source"] && receipt != sources["component_package"] {
            return Err("Source component receipt mismatch".into());
        }
        if m["source_delivery_schema"] == 1 {
            let materials = metadata("component-materials.json")?;
            if materials["collection_complete"] != true
                || materials["source_receipt_sha256"] != assets["component-source.json"].sha256
                || materials["sources"]["sha256"] != assets["component-sources.tar"].sha256
                || materials["sources"]["size"].as_u64()
                    != Some(assets["component-sources.tar"].size)
            {
                return Err("Source materials do not match verified receipt and archive".into());
            }
        }
    }
    let sums = std::str::from_utf8(
        verified_metadata
            .get("SHA256SUMS")
            .ok_or("Missing checksums")?,
    )
    .map_err(|_| "Checksum list is not UTF-8")?;
    if sums.len() > 65536 {
        return Err("Checksum list exceeds size limit".into());
    }
    let mut seen = std::collections::BTreeSet::new();
    for line in sums.lines() {
        let (digest, name) = line.split_once("  ").ok_or("Invalid SHA256SUMS entry")?;
        if !seen.insert(name) || !safe_name(name) {
            return Err("Duplicate or unsafe checksum entry".into());
        }
        if assets.get(name).is_none_or(|a| a.sha256 != digest) {
            return Err("Checksum list disagrees with completion".into());
        }
    }
    if seen.len() != assets.len() - 1
        || !assets
            .keys()
            .filter(|s| s.as_str() != "SHA256SUMS")
            .all(|s| seen.contains(s.as_str()))
    {
        return Err("Incomplete checksum closure".into());
    }
    Ok(m)
}
pub fn distributions() -> Value {
    json!([
        {"id":"WSX-omarchy","ordering":"numeric MAJOR.MINOR[.PATCH][-rREVISION|-RUN_ID]","installation":"requires verified public compatibility"},
        {"id":"WSX-cachyos-plasma","ordering":"snapshot YYYY.M.D[-rREVISION] or ISO YYMMDD[-RUN_ID]","installation":"latest blocked: rolling version policy unresolved"},
        {"id":"WSX-popos","ordering":"Pop!_OS YY.MM[-RUN_ID]","installation":"requires verified public compatibility"},
        {"id":"WSX-kali","ordering":"Kali YYYY.POINT[letter] or legacy YYYY-Www, optional -RUN_ID","installation":"requires verified public compatibility"},
        {"id":"WSX-nixos","ordering":"NixOS YY.MM[-RUN_ID]","installation":"requires verified public compatibility"},
        {"id":"WSX-fedora-kde","ordering":"Fedora KDE RELEASE[-RUN_ID]","installation":"requires verified public compatibility"},
        {"id":"WSX-fedora-workstation","ordering":"Fedora Workstation RELEASE[-RUN_ID]","installation":"requires verified public compatibility"},
        {"id":"WSX-debian","ordering":"Debian MAJOR.MINOR.PATCH[-RUN_ID]","installation":"requires verified public compatibility"},
        {"id":"WSX-ubuntu","ordering":"Ubuntu YY.MM[.POINT][-rREVISION|-RUN_ID]","installation":"requires verified public compatibility"}
    ])
}
#[derive(Deserialize)]
struct Release {
    tag_name: String,
    draft: bool,
    prerelease: bool,
    directory: String,
}
pub fn resolve_file(input: &str, index: &Path) -> Result<Value, String> {
    let request = Request::parse(input)?;
    if request.distribution == "WSX-cachyos-plasma" && request.version.is_none() {
        return Err("CachyOS latest ordering is unresolved; specify an exact version".into());
    }
    let releases: Vec<Release> = serde_json::from_value(read_json(index, 4 * 1024 * 1024)?)
        .map_err(|e| format!("Invalid release index: {e}"))?;
    let mut choices = Vec::new();
    let mut reasons = Vec::new();
    for release in releases {
        let Ok(parsed) = Request::parse(&release.tag_name) else {
            continue;
        };
        if parsed.distribution != request.distribution
            || parsed.version.is_none()
            || request.version.is_some() && parsed.version != request.version
        {
            continue;
        }
        let admission = (|| {
            if release.draft || release.prerelease {
                return Err("Draft/prerelease is excluded".to_string());
            }
            let m = verify_directory(
                &index
                    .parent()
                    .unwrap_or(Path::new("."))
                    .join(&release.directory),
            )?;
            if release.tag_name != manifest_tag(&m)? {
                return Err("Tag does not match manifest".into());
            }
            if m["guest_interface_abi"] != 1 || m["minimum_wsx_core_version"].is_null() {
                return Err("Guest/Core compatibility is unresolved".into());
            }
            if semver(field(&m, "minimum_wsx_core_version")?)? > crate::core_version() {
                return Err("Image requires a newer Core".into());
            }
            Ok::<Value, String>(m)
        })();
        match admission {
            Ok(m) => choices.push(m),
            Err(e) => reasons.push(format!("{}: {e}", release.tag_name)),
        }
    }
    choices.sort_by_key(|m| {
        order_for(&request.distribution, m["image_version"].as_str().unwrap()).unwrap()
    });
    choices.pop().map(|m| json!({"resolved_manifest":m,"installation_admitted":false,"blocker":"Paired Windows host/kernel component admission is not established"})).ok_or_else(||format!("No admissible release; explicit versions never fall back. {}",reasons.join("; ")))
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn debian_live_tags_accept_stable_and_run_versions() {
        let tag = "WSX-Debian-13.8.0-52095557213";
        let request = Request::parse(tag).unwrap();
        assert_eq!(request.distribution, "WSX-debian");
        let version = request.version.as_deref().unwrap();
        assert_eq!(image_tag(&request.distribution, version), tag);
        assert_eq!(
            order_for(&request.distribution, version).unwrap(),
            [13, 8, 0, 52095557213]
        );
        let stable = Request::parse("WSX-Debian-13.8.0").unwrap();
        assert_eq!(stable.version.as_deref(), Some("13.8.0"));
        assert!(rolling_image(&stable.distribution, "13.8.0"));
        assert!(!rolling_image(&request.distribution, version));
        for invalid in ["13.8", "13.8-1", "13.8.0-r1", "13.8.0-0"] {
            assert!(Request::parse(&format!("WSX-Debian-{invalid}")).is_err());
        }
    }
    #[test]
    fn cachyos_iso_tags_use_the_compact_date_and_run_id() {
        let tag = "WSX-CachyOS-261123-48334642557";
        let request = Request::parse(tag).unwrap();
        assert_eq!(request.distribution, "WSX-cachyos-plasma");
        assert_eq!(request.version.as_deref(), Some("261123-48334642557"));
        assert_eq!(
            image_tag(&request.distribution, request.version.as_deref().unwrap()),
            tag
        );
        assert_eq!(
            order_for(&request.distribution, request.version.as_deref().unwrap()).unwrap(),
            [2026, 11, 23, 48334642557]
        );
        assert!(Request::parse("WSX-CachyOS-261131-48334642557").is_err());
        assert!(Request::parse("WSX-CachyOS-261123-0").is_err());
        assert!(Request::parse("WSX-CachyOS-261131").is_err());
        let stable = Request::parse("WSX-CachyOS-261123").unwrap();
        assert_eq!(stable.version.as_deref(), Some("261123"));
        assert_eq!(
            image_tag(&stable.distribution, "261123"),
            "WSX-CachyOS-261123"
        );
        assert_eq!(
            order_for(&stable.distribution, "261123").unwrap(),
            [2026, 11, 23, 0]
        );
    }

    #[test]
    fn run_ids_use_the_same_parser_for_each_distribution() {
        for (distro, version) in [
            ("WSX-ubuntu", "26.10"),
            ("WSX-ubuntu", "26.04.1"),
            ("WSX-omarchy", "4.6"),
            ("WSX-omarchy", "4.6.0"),
            ("WSX-cachyos-plasma", "2026.11"),
            ("WSX-cachyos-plasma", "2026.11.5"),
        ] {
            let run = format!("{version}-47494029732");
            assert_eq!(order_for(distro, &run).unwrap()[3], 47494029732);
            assert_eq!(
                Request::parse(&image_tag(distro, &run))
                    .unwrap()
                    .version
                    .as_deref(),
                Some(run.as_str())
            );
            assert_eq!(
                Request::parse(&image_tag(distro, version))
                    .unwrap()
                    .version
                    .as_deref(),
                Some(version)
            );
            assert!(order_for(distro, &format!("{version}-0")).is_err());
        }
        assert!(!rolling_image("WSX-ubuntu", "26.04.1-47494029732"));
        assert_eq!(
            order_for("WSX-ubuntu", "26.10").unwrap(),
            order_for("WSX-ubuntu", "26.10.0").unwrap()
        );
        assert!(
            order_for("WSX-ubuntu", "26.10.1").unwrap() > order_for("WSX-ubuntu", "26.10").unwrap()
        );
    }

    #[test]
    fn ubuntu_tags_preserve_the_zero_padded_release_month() {
        let request = Request::parse("WSX-ubuntu-26.04.1-r3").unwrap();
        assert_eq!(request.version.as_deref(), Some("26.04.1-r3"));
        let rolling = Request::parse("WSX-Ubuntu-26.04.1").unwrap();
        assert_eq!(rolling.distribution, request.distribution);
        assert_eq!(rolling.version.as_deref(), Some("26.04.1"));
        assert!(Request::parse("WSX-Ubuntu-26.04.1-archive-123").is_err());
        assert!(Request::parse("WSX-Ubuntu-26.04.1-r0").is_err());
        assert!(Request::parse("WSX-ubuntu-26.4.1-r3").is_err());
        assert!(Request::parse("WSX-ubuntu-26.05.1-r3").is_err());
        assert!(Request::parse("WSX-omarchy-26.04.1-r3").is_err());
        assert!(
            order_for("WSX-ubuntu", "26.10.0-r1").unwrap()
                > order_for("WSX-ubuntu", "26.04.1-r3").unwrap()
        );
    }

    #[test]
    fn full_distribution_and_explicit_version() {
        assert_eq!(
            Request::parse("WSX-cachyos-plasma-2026.11.1-r2")
                .unwrap()
                .version
                .as_deref(),
            Some("2026.11.1-r2")
        );
        for bad in [
            "wsx-unknown-1.0.0-r1",
            "WSX-omarchy-1",
            "WSX-omarchy-01.0.0-r1",
            "WSX-omarchy-1.0.0-r0",
            "WSX-omarchy-1.0.0-r1-beta",
        ] {
            assert!(Request::parse(bad).is_err(), "{bad}");
        }
        assert!(
            order_for("WSX-omarchy", "4.10.0-r1").unwrap()
                > order_for("WSX-omarchy", "4.9.99-r10").unwrap()
        );
    }
    #[test]
    fn payload_size_hash_and_path_rejection() {
        let p = std::env::temp_dir().join(format!("wsx-hash-{}", std::process::id()));
        fs::write(&p, b"abc").unwrap();
        assert_eq!(
            hash_file(&p, 3).unwrap(),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        );
        assert!(hash_file(&p, 2).is_err());
        assert!(hash_file(&p, 4).is_err());
        fs::remove_file(p).unwrap();
        for bad in ["../file", "C:stream", "file:ads", "a\\b", ".", "..", ""] {
            assert!(!safe_name(bad));
        }
    }
}
