//! Reclaim superseded temporary downloads while the caller holds the store lock.
use super::{regular_file, small_read, CacheUse, USE_FILE};
use crate::candidate::{available, payload_names_match, reject_reparse};
use serde_json::Value;
use sha2::{Digest, Sha256};
use std::{collections::BTreeSet, fs, path::Path};

/// Match only names emitted by candidate::quarantine. A tag can itself end
/// with a numeric build ID, so an arbitrary prefix match is insufficient.
fn transaction(name: &str, tag: &str) -> Option<bool> {
    let suffix = name.strip_prefix(".wsx-incomplete-")?.strip_prefix(tag)?;
    let partial = suffix.starts_with(".partial-");
    let suffix = suffix.strip_prefix(if partial { ".partial-" } else { "-" })?;
    let (pid, nonce) = suffix.split_once('-')?;
    if [pid, nonce]
        .iter()
        .any(|s| s.is_empty() || !s.bytes().all(|b| b.is_ascii_digit()))
    {
        return None;
    }
    Some(partial)
}

fn remove_old(dir: &Path, tag: &str, partial: bool, current: &[u8]) -> Result<bool, String> {
    reject_reparse(dir)?;
    let marker = dir.join("completion.json");
    let saved = small_read(&marker, 1024 * 1024)?;
    if saved == current {
        return Ok(false);
    }
    let old: Value = serde_json::from_slice(&saved).map_err(|e| e.to_string())?;
    let assets = old["assets"].as_object().ok_or("Missing old asset list")?;
    let mut names: BTreeSet<_> = assets.keys().cloned().collect();
    if old["schema_version"] != 1
        || !payload_names_match(tag, &names)
        || !assets.values().all(|row| {
            crate::candidate::valid_asset_digest(row)
                && row["size"]
                    .as_u64()
                    .is_some_and(|n| n > 0 && n <= 16 * 1024 * 1024 * 1024)
        })
    {
        return Ok(false);
    }
    names.remove("component-sources.tar");
    names.remove("image-recipe.tar.gz");
    let verified_at = if !partial {
        // Only a previously verified completed cache is eligible.
        let record: CacheUse = serde_json::from_slice(&small_read(&dir.join(USE_FILE), 4096)?)
            .map_err(|e| e.to_string())?;
        if record.schema_version != 1
            || record.tag != tag
            || record.completion_sha256 != format!("{:x}", Sha256::digest(&saved))
        {
            return Ok(false);
        }
        Some(record.verified_unix_seconds)
    } else {
        None
    };

    // Validate the entire flat directory before removing even one file.
    let mut files = Vec::new();
    for child in fs::read_dir(dir).map_err(|e| e.to_string())? {
        let child = child.map_err(|e| e.to_string())?;
        let name = child.file_name();
        let name = name.to_str().ok_or("Unexpected cache filename")?;
        let meta = regular_file(&child.path())?;
        if !partial && name == USE_FILE {
            continue;
        }
        if let Some(verified_at) = verified_at {
            let modified = meta
                .modified()
                .map_err(|e| e.to_string())?
                .duration_since(std::time::UNIX_EPOCH)
                .map_err(|e| e.to_string())?;
            if modified.as_secs() > verified_at {
                return Ok(false);
            }
        }
        if name == "completion.json" {
            continue;
        }
        let asset = if partial {
            name.strip_suffix(".download").unwrap_or(name)
        } else {
            name
        };
        if !names.remove(asset) {
            return Ok(false);
        }
        let size = assets[asset]["size"]
            .as_u64()
            .filter(|n| *n > 0)
            .ok_or("Invalid asset size")?;
        if meta.len() > size || (name == asset && meta.len() != size) {
            return Ok(false);
        }
        files.push(child.path());
    }
    if !partial && !names.is_empty() {
        return Ok(false);
    }
    if !partial {
        files.push(dir.join(USE_FILE));
    }
    files.push(marker);
    for file in files {
        regular_file(&file)?;
        fs::remove_file(&file).map_err(|e| format!("Remove {}: {e}", file.display()))?;
    }
    fs::remove_dir(dir).map_err(|e| format!("Remove {}: {e}", dir.display()))?;
    Ok(true)
}

fn sweep(
    parent: &Path,
    tag: &str,
    marker: &[u8],
    mut enough: impl FnMut() -> Result<bool, String>,
) -> Result<(), String> {
    reject_reparse(parent)?;
    let mut retired = Vec::new();
    for entry in fs::read_dir(parent).map_err(|e| e.to_string())? {
        let entry = entry.map_err(|e| e.to_string())?;
        if let Some(partial) = entry.file_name().to_str().and_then(|n| transaction(n, tag)) {
            if entry.file_type().map_err(|e| e.to_string())?.is_dir() {
                retired.push((partial, entry.path()));
            }
        }
    }
    // Reclaim obsolete partials first when space is limited.
    retired.sort_by_key(|(partial, _)| !partial);
    for (partial, dir) in retired {
        match remove_old(&dir, tag, partial, marker) {
            Ok(true) => {
                eprintln!("Removed superseded download cache: {}", dir.display());
                if enough()? {
                    break;
                }
            }
            Ok(false) => (),
            Err(error) => eprintln!("Cache cleanup skipped {}: {error}", dir.display()),
        }
    }
    Ok(())
}

pub(crate) fn reserve(
    parent: &Path,
    tag: &str,
    marker: &[u8],
    required: u64,
) -> Result<(), String> {
    reserve_with(parent, tag, marker, required, || available(parent))
}

fn reserve_with(
    parent: &Path,
    tag: &str,
    marker: &[u8],
    required: u64,
    mut free: impl FnMut() -> Result<u64, String>,
) -> Result<(), String> {
    if free()? < required {
        sweep(parent, tag, marker, || Ok(free()? >= required))?;
        if free()? < required {
            return Err("Insufficient free space for remaining release download".into());
        }
    }
    Ok(())
}

pub(crate) fn verified(parent: &Path, tag: &str, marker: &[u8]) {
    if let Err(error) = sweep(parent, tag, marker, || Ok(false)) {
        eprintln!("Cache cleanup deferred for {tag}: {error}");
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::path::PathBuf;

    const TAG: &str = "WSX-CachyOS-261123";
    const ARCHIVE: &str = "WSX-CachyOS-261123-x86_64.rootfs.tar.xz";

    fn sandbox() -> PathBuf {
        let path = std::env::temp_dir().join(format!(
            "wsx-retired-{}-{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        fs::create_dir(&path).unwrap();
        path
    }

    fn fixture(parent: &Path, id: u32, partial: bool) -> PathBuf {
        let suffix = if partial { ".partial" } else { "" };
        let dir = parent.join(format!(".wsx-incomplete-{TAG}{suffix}-123-{id}"));
        fs::create_dir(&dir).unwrap();
        let mut assets = serde_json::Map::new();
        for name in crate::catalog::PAYLOAD_METADATA
            .into_iter()
            .chain([ARCHIVE])
        {
            assets.insert(
                name.to_owned(),
                serde_json::json!({"size":4, "sha256":"a".repeat(64)}),
            );
            if !partial {
                fs::write(dir.join(name), b"data").unwrap();
            }
        }
        let marker =
            serde_json::to_vec(&serde_json::json!({"schema_version":1, "assets":assets})).unwrap();
        fs::write(dir.join("completion.json"), &marker).unwrap();
        if partial {
            fs::write(dir.join(format!("{ARCHIVE}.download")), b"da").unwrap();
        } else {
            let record = CacheUse {
                schema_version: 1,
                tag: TAG.into(),
                verified_unix_seconds: super::super::now().unwrap(),
                completion_sha256: format!("{:x}", Sha256::digest(&marker)),
            };
            fs::write(dir.join(USE_FILE), serde_json::to_vec(&record).unwrap()).unwrap();
        }
        dir
    }

    #[test]
    fn preserves_downloads_until_verified_then_sweeps_previous_attempts() {
        let root = sandbox();
        let old = fixture(&root, 1, false);
        let part = fixture(&root, 2, true);
        let same = fs::read(old.join("completion.json")).unwrap();
        verified(&root, TAG, &same);
        reserve_with(&root, TAG, b"new", 500, || Ok(500)).unwrap();
        assert!(old.exists() && part.exists());
        let live = root.join(format!("{TAG}.partial"));
        fs::rename(fixture(&root, 3, true), &live).unwrap();
        let current = root.join(TAG);
        fs::rename(fixture(&root, 4, false), &current).unwrap();
        verified(&root, TAG, b"new");
        assert!(!old.exists() && !part.exists());
        assert!(live.join(format!("{ARCHIVE}.download")).exists());
        assert!(current.join(ARCHIVE).exists());
        fs::remove_dir_all(root).unwrap();
    }

    #[test]
    fn low_space_stops_after_enough_is_reclaimed_and_rechecks_actual_free_space() {
        let root = sandbox();
        let old = fixture(&root, 1, false);
        let part = fixture(&root, 2, true);
        reserve_with(&root, TAG, b"new", 500, || {
            Ok(if part.exists() { 0 } else { 500 })
        })
        .unwrap();
        assert!(!part.exists() && old.exists());
        assert!(reserve_with(&root, TAG, b"new", 500, || Ok(0)).is_err());
        assert!(!old.exists());
        fs::remove_dir_all(root).unwrap();
    }

    #[test]
    fn rejects_ambiguous_or_unmanaged_files_before_deleting_anything() {
        let root = sandbox();
        let extra = fixture(&root, 1, false);
        fs::write(extra.join("ext4.vhdx"), b"keep").unwrap();
        let nested = fixture(&root, 2, true);
        fs::create_dir(nested.join("private")).unwrap();
        let invalid = fixture(&root, 3, false);
        fs::write(invalid.join(USE_FILE), b"{}").unwrap();
        let other = root.join(format!(".wsx-incomplete-{TAG}-98765-123-4"));
        fs::rename(fixture(&root, 4, false), &other).unwrap();
        let bad = fixture(&root, 5, true);
        fs::write(bad.join("completion.json"), b"not JSON").unwrap();
        let edited = fixture(&root, 6, false);
        fs::OpenOptions::new()
            .write(true)
            .open(edited.join(ARCHIVE))
            .unwrap()
            .set_times(
                fs::FileTimes::new().set_modified(
                    std::time::SystemTime::now() + std::time::Duration::from_secs(60),
                ),
            )
            .unwrap();
        verified(&root, TAG, b"new");
        for dir in [extra, invalid, other, edited] {
            assert!(dir.join(ARCHIVE).exists());
        }
        for dir in [nested, bad] {
            assert!(dir.join(format!("{ARCHIVE}.download")).exists());
        }
        fs::remove_dir_all(root).unwrap();
    }
}
