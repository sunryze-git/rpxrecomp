//! Code mods selected at recompile time. Keep in sync with runtime/mods.cpp.
use std::collections::BTreeMap;
use std::fs;
use std::io::{self, ErrorKind};
use std::path::{Path, PathBuf};

#[derive(Debug, Default)]
pub struct Mod {
    pub id: String,
    pub package: String,
    pub version: String,
    pub programs: Vec<String>,
    pub name: String,
    pub enabled: bool,
    pub priority: i32,
    pub title_ids: Vec<u64>,
    pub refresh_hz: u32,
    pub plugin_path: Option<PathBuf>,
    pub patches: Vec<PathBuf>,
    pub code_hooks: Vec<u32>,
    pub data_patches: Vec<u32>,
    /// The values that a Cemu pack's choices give its patches, by name, such as `$fps`.
    pub presets: BTreeMap<String, String>,
}

/// What C calls whitespace, as in the runtime's reader.
const WHITESPACE: [char; 6] = [' ', '\t', '\n', '\r', '\x0b', '\x0c'];

fn trim(s: &str) -> &str {
    s.trim_matches(WHITESPACE)
}

fn uncomment(line: &str) -> &str {
    let mut quote = None;
    for (i, c) in line.char_indices() {
        if quote == Some(c) {
            quote = None;
        } else if quote.is_none() {
            match c {
                '"' | '\'' => quote = Some(c),
                '#' => return &line[..i],
                _ => {}
            }
        }
    }
    line
}

fn unquote(s: &str) -> &str {
    let s = trim(s);
    for q in ['"', '\''] {
        if let Some(inner) = s.strip_prefix(q).and_then(|v| v.strip_suffix(q)) {
            return inner;
        }
    }
    s
}

fn hex_digits(s: &str) -> &str {
    s.strip_prefix("0x")
        .or_else(|| s.strip_prefix("0X"))
        .unwrap_or(s)
}

pub fn address(s: &str) -> Result<u32, String> {
    let digits = hex_digits(s);
    if digits.bytes().all(|c| c.is_ascii_hexdigit())
        && let Ok(addr) = u32::from_str_radix(digits, 16)
    {
        return Ok(addr);
    }
    Err(format!("invalid address {s:?}"))
}

fn unsigned(s: &str) -> Option<u32> {
    let s = trim(s);
    let digits = hex_digits(s);
    u32::from_str_radix(digits, if digits == s { 10 } else { 16 }).ok()
}

fn valid_patch(value: &str) -> bool {
    for (prefix, max) in [("u8:", 255), ("u16:", 65535), ("u32:", u32::MAX)] {
        if let Some(s) = value.strip_prefix(prefix) {
            return unsigned(s).is_some_and(|n| n <= max);
        }
    }
    if let Some(s) = value.strip_prefix("f32:") {
        let s = trim(s);
        // Like the runtime, refuse a number that is too large, or too small to be anything but zero.
        let digits = s.split(['e', 'E']).next().unwrap_or_default();
        return s.parse::<f32>().is_ok_and(|v| {
            (v.is_finite() && (v != 0.0 || !digits.contains(|c| matches!(c, '1'..='9'))))
                || v.is_nan()
                || matches!(
                    s.trim_start_matches(['+', '-'])
                        .to_ascii_lowercase()
                        .as_str(),
                    "inf" | "infinity"
                )
        });
    }
    let mut count = 0;
    for c in unquote(value).chars().filter(|c| !WHITESPACE.contains(c)) {
        if !c.is_ascii_hexdigit() {
            return false;
        }
        count += 1;
    }
    count > 0 && count % 2 == 0
}

fn valid_package(s: &str) -> bool {
    (1..=64).contains(&s.len())
        && !s.starts_with('-')
        && s.bytes()
            .all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == b'-')
}

fn valid_version(s: &str) -> bool {
    let number = |part: &str| {
        (1..=9).contains(&part.len())
            && part.bytes().all(|c| c.is_ascii_digit())
            && (part == "0" || !part.starts_with('0'))
    };
    s.split('.').count() == 3 && s.split('.').all(number)
}

/// A decimal number, written as C++ reads it too.
fn valid_preset(name: &str, value: &str) -> bool {
    let digits = value.split(['e', 'E']).next().unwrap_or_default();
    name.strip_prefix('$').is_some_and(|name| {
        !name.is_empty() && name.bytes().all(|c| c.is_ascii_alphanumeric() || c == b'_')
    }) && value.starts_with(|c: char| c == '-' || c.is_ascii_digit())
        && value
            .bytes()
            .all(|c| c.is_ascii_digit() || matches!(c, b'+' | b'-' | b'.' | b'e' | b'E'))
        && value.parse::<f64>().is_ok_and(|v| {
            // As the runtime does, refuse one too small to be anything but zero.
            v.is_finite() && (v != 0.0 || !digits.contains(|c| matches!(c, '1'..='9')))
        })
}

fn mod_path(dir: &Path, s: &str) -> Result<PathBuf, String> {
    let s = s.replace('\\', "/");
    if s.is_empty()
        || s.starts_with('/')
        || s.contains([':', '\0'])
        || s.split('/').any(|part| part == "..")
    {
        return Err(format!("invalid mod path {s:?}"));
    }
    Ok(dir.join(Path::new(&s).components().collect::<PathBuf>()))
}

fn parse_manifest(dir: &Path, source: &str) -> Result<Mod, String> {
    let id = dir
        .file_name()
        .unwrap_or_default()
        .to_string_lossy()
        .into_owned();
    let mut m = Mod {
        name: id.clone(),
        id,
        enabled: true,
        ..Mod::default()
    };
    let mut section = "";
    for (i, raw) in source.lines().enumerate() {
        let line = trim(uncomment(raw));
        if line.is_empty() {
            continue;
        }
        if let Some(name) = line.strip_prefix('[').and_then(|s| s.strip_suffix(']')) {
            section = trim(name);
            continue;
        }
        let (key, value) = line
            .split_once('=')
            .ok_or_else(|| format!("invalid line {}", i + 1))?;
        let (key, value) = (trim(key), trim(value));
        let invalid = || format!("invalid {key} at line {}", i + 1);
        match section {
            "code_hooks" => {
                if trim(unquote(value)).is_empty() {
                    return Err(invalid());
                }
                m.code_hooks.push(address(key)?);
            }
            "data_patches" => {
                if !valid_patch(value) {
                    return Err(invalid());
                }
                m.data_patches.push(address(key)?);
            }
            "presets" => {
                if !valid_preset(key, value) || m.presets.insert(key.into(), value.into()).is_some()
                {
                    return Err(invalid());
                }
            }
            "mod" => match key {
                "name" => m.name = unquote(value).into(),
                "id" => {
                    m.package = unquote(value).into();
                    if !valid_package(&m.package) {
                        return Err(invalid());
                    }
                }
                "version" => {
                    m.version = unquote(value).into();
                    if !valid_version(&m.version) {
                        return Err(invalid());
                    }
                }
                "priority" => m.priority = value.parse().map_err(|_not_an_i32| invalid())?,
                "enabled" => m.enabled = value.parse().map_err(|_not_a_bool| invalid())?,
                "refresh_hz" => m.refresh_hz = unsigned(value).ok_or_else(invalid)?,
                "plugin" => m.plugin_path = Some(mod_path(dir, unquote(value))?),
                "title_ids" | "programs" | "patches" | "code_hooks" => {
                    let list = if value.starts_with('[') || value.ends_with(']') {
                        value
                            .strip_prefix('[')
                            .and_then(|s| s.strip_suffix(']'))
                            .ok_or_else(invalid)?
                    } else {
                        value
                    };
                    if key == "title_ids" {
                        for item in list.split_terminator(',') {
                            let digits = hex_digits(unquote(item));
                            if digits.len() != 16 || digits.starts_with('+') {
                                return Err(invalid());
                            }
                            m.title_ids.push(
                                u64::from_str_radix(digits, 16).map_err(|_not_hex| invalid())?,
                            );
                        }
                    } else {
                        for item in list.split(',').map(unquote) {
                            if key == "programs" {
                                if item.len() != 64 || !item.bytes().all(|c| c.is_ascii_hexdigit())
                                {
                                    return Err(invalid());
                                }
                                m.programs.push(item.to_ascii_lowercase());
                            } else if key == "patches" {
                                m.patches.push(mod_path(dir, item)?);
                            } else {
                                m.code_hooks.push(address(item)?);
                            }
                        }
                    }
                }
                _ => {}
            },
            _ => {}
        }
    }
    m.code_hooks.sort_unstable();
    m.code_hooks.dedup();
    Ok(m)
}

/// Reads the mod in a folder, whether it is enabled or not.
pub fn read(dir: &Path) -> Result<Mod, String> {
    let path = dir.join("mod.toml");
    fs::read_to_string(&path)
        .map_err(|e| e.to_string())
        .and_then(|s| parse_manifest(dir, &s))
        .map_err(|e| format!("{}: {e}", path.display()))
}

/// A zero title ID selects all enabled mods, as in the runtime. A missing folder holds no mods. A mod that
/// cannot be read is named and skipped.
pub fn discover_for_title(root: &Path, title_id: u64) -> Result<Vec<Mod>, String> {
    // Cafe shows only what follows the last colon and space, so the folder is named without one.
    let unreadable = |e: io::Error| {
        let cause = match e.kind() {
            ErrorKind::PermissionDenied => "its permissions are wrong".to_owned(),
            _ => format!("of the error \"{e}\""),
        };
        let root = root.display();
        format!("the mods folder {root} cannot be read because {cause}")
    };
    let entries = match fs::read_dir(root) {
        Err(e) if e.kind() == ErrorKind::NotFound => return Ok(Vec::new()),
        entries => entries.map_err(unreadable)?,
    };
    // A folder can be listed without the permission to open what is in it.
    fs::metadata(root.join(".")).map_err(unreadable)?;
    let mut mods = Vec::new();
    for entry in entries {
        let dir = entry.map_err(unreadable)?.path();
        let manifest = dir.join("mod.toml");
        match fs::metadata(&manifest) {
            Ok(info) if info.is_file() => {}
            Ok(_) => continue,
            Err(e) if matches!(e.kind(), ErrorKind::NotFound | ErrorKind::NotADirectory) => {
                continue;
            }
            Err(e) => {
                eprintln!("mods: skipping {}: {e}", manifest.display());
                continue;
            }
        }
        match read(&dir) {
            Ok(m) if m.enabled && (title_id == 0 || m.title_ids.contains(&title_id)) => {
                mods.push(m);
            }
            Ok(_) => {}
            Err(e) => eprintln!("mods: skipping {e}"),
        }
    }
    mods.sort_by(|a, b| a.priority.cmp(&b.priority).then_with(|| a.id.cmp(&b.id)));
    Ok(mods)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::title::Staging;
    use std::fs::Permissions;
    use std::os::unix::fs::PermissionsExt;

    #[test]
    fn parses_code_mod_and_validates_runtime_fields() {
        let dir = Path::new("mods/alpha");
        let m = parse_manifest(
            dir,
            r#"[mod]
name="Alpha #1" # comment
id="alpha-1"
version="1.20.0"
programs=["ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef0123456789"]
priority=-2
refresh_hz=0x3c
title_ids=["0x0005000012345678","0005000012345679"]
plugin='bin/plugin.so'
patches=["patches.txt","extra/more.txt"]
code_hooks="0x02002000", "02001000"
[code_hooks]
02001000=same
0x02003000=third
[data_patches]
1000=u8:255
1001=u16:0x1234
1003=u32:305419896
1007=f32:1.0
100b="3f 80 00 00""#,
        )
        .unwrap();
        assert_eq!(m.name, "Alpha #1");
        assert_eq!(
            (m.package.as_str(), m.version.as_str()),
            ("alpha-1", "1.20.0")
        );
        assert_eq!(m.programs, ["abcdef0123456789".repeat(4)]);
        assert_eq!(m.refresh_hz, 60);
        assert_eq!(m.priority, -2);
        assert_eq!(m.title_ids, [0x0005000012345678, 0x0005000012345679]);
        assert_eq!(m.plugin_path, Some(dir.join("bin/plugin.so")));
        assert_eq!(
            m.patches,
            [dir.join("patches.txt"), dir.join("extra/more.txt")]
        );
        assert_eq!(m.code_hooks, [0x02001000, 0x02002000, 0x02003000]);
        assert_eq!(m.data_patches, [0x1000, 0x1001, 0x1003, 0x1007, 0x100b]);
    }

    #[test]
    fn agrees_with_the_runtime_on_manifests() {
        for line in include_str!("../tests/manifests.txt").lines() {
            let (valid, text) = match line.split_once(' ') {
                Some(("ok", text)) => (true, text),
                Some(("bad", text)) => (false, text),
                _ => continue,
            };
            let source = format!("[mod]\n{}", text.replace("\\n", "\n"));
            let parsed = parse_manifest(Path::new("mod"), &source);
            assert_eq!(parsed.is_ok(), valid, "{line}");
        }
    }

    #[test]
    fn discovery_filters_and_orders_by_priority_then_directory() {
        let root = std::env::temp_dir().join(format!("rpx-mod-discovery-{}", std::process::id()));
        for (id, field) in [
            ("b", ""),
            ("a", ""),
            ("z", "priority=-1"),
            ("off", "enabled=false"),
            ("bad", "patches=../x"),
            ("other", ""),
        ] {
            let dir = root.join(id);
            fs::create_dir_all(&dir).unwrap();
            let title = if id == "other" { 2 } else { 1 };
            fs::write(
                dir.join("mod.toml"),
                format!("[mod]\ntitle_ids={title:016x}\n{field}"),
            )
            .unwrap();
        }
        let found = discover_for_title(&root, 1).unwrap();
        fs::remove_dir_all(root).unwrap();
        assert_eq!(
            found.iter().map(|m| m.id.as_str()).collect::<Vec<_>>(),
            ["z", "a", "b"]
        );
    }

    #[test]
    fn only_a_missing_folder_means_no_mods() {
        let scratch = Staging::new(&std::env::temp_dir().join("mods")).unwrap();
        let root = scratch.path.join("mods");
        assert!(discover_for_title(&root, 1).unwrap().is_empty());
        fs::write(&root, "").unwrap();
        let cause = fs::read_dir(&root).unwrap_err();
        assert_eq!(
            discover_for_title(&root, 1).unwrap_err(),
            format!(
                "the mods folder {} cannot be read because of the error \"{cause}\"",
                root.display()
            )
        );
        fs::remove_file(&root).unwrap();
        fs::create_dir(&root).unwrap();
        // Without the first, the folder cannot be listed. Without the second, nothing in it can be opened.
        for mode in [0o300, 0o400] {
            fs::set_permissions(&root, Permissions::from_mode(mode)).unwrap();
            if fs::metadata(root.join(".")).is_ok() && fs::read_dir(&root).is_ok() {
                continue; // root may do both
            }
            assert_eq!(
                discover_for_title(&root, 1).unwrap_err(),
                format!(
                    "the mods folder {} cannot be read because its permissions are wrong",
                    root.display()
                )
            );
        }
        fs::set_permissions(&root, Permissions::from_mode(0o700)).unwrap();
    }
}
