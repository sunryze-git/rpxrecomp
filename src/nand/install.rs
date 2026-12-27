//! `rpxrecomp nand install`: adds a decrypted title dump (`code`, `content`, `meta`) to the NAND
//! when the NAND already holds a ticket for that title in `slc/rights`, and records it in MCP's
//! title list. Another version of an installed title replaces it. A game's add-on content (DLC) has
//! no program, only `content`.

use super::signature;
use super::{
    Manifest, StagedManifest, error, files_under, lock, relative, sha256, stage_file, sync_dir,
    sync_file_system,
};
use crate::title;
use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};

/// Games, their updates and their add-on content.
const INSTALLABLE: [u32; 3] = [GAME, UPDATE, ADD_ON];
const UPDATE: u32 = 0x0005_000e;
const GAME: u32 = 0x0005_0000;
const ADD_ON: u32 = 0x0005_000c;

/// A version 1 ticket is this long before its extension header, whose size is at `EXTENSION_SIZE`.
const TICKET_BASE: usize = 0x2A4;
const EXTENSION_SIZE: usize = 0x2A8;
const TICKET_TITLE_ID: usize = 0x1DC;

#[derive(Debug, PartialEq, Eq)]
pub enum InstallAction {
    Installed,
    Replaced,
    Unchanged,
}

/// A successful installation. Only a game or an update with a base game needs a build.
#[derive(Debug)]
pub struct Installation {
    pub id: u64,
    pub name: String,
    pub action: InstallAction,
    pub game: Option<u64>,
}

impl InstallAction {
    fn word(&self) -> &'static str {
        match self {
            Self::Installed => "installed",
            Self::Replaced => "replaced",
            Self::Unchanged => "unchanged",
        }
    }
}

impl std::fmt::Display for Installation {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let action = match self.action {
            InstallAction::Unchanged => "already installed",
            _ => self.action.word(),
        };
        write!(f, "{action} {:016x} ({})", self.id, self.name)
    }
}

impl Installation {
    pub(super) fn report(&self, root: &Path, json: bool) {
        if !json {
            println!("{}: {self}", root.display());
            return;
        }
        use super::json::Value;
        let mut fields = BTreeMap::from([
            ("version".into(), Value::Number(1)),
            ("action".into(), Value::String(self.action.word().into())),
            ("id".into(), Value::String(format!("{:016x}", self.id))),
            ("name".into(), Value::String(self.name.clone())),
        ]);
        if let Some(game) = self.game {
            fields.insert("game".into(), Value::String(format!("{game:016x}")));
        }
        let mut text = String::new();
        Value::Object(fields).write(&mut text, 0);
        println!("{text}");
    }
}

pub fn install_title(source: &Path, root: &Path) -> Result<Installation, String> {
    if let Some(reason) = title::not_a_title(source) {
        return Err(format!("{}: {reason}", source.display()));
    }
    let _lock = lock(root)?;
    let mut manifest = Manifest::load(root)?;
    let id = title::id_of(source)?;
    let (high, low) = ((id >> 32) as u32, id as u32);
    if !INSTALLABLE.contains(&high) {
        return Err(format!(
            "{}: this is not a game, an update or DLC ({id:016x})",
            source.display()
        ));
    }
    let name = if high == ADD_ON {
        format!("add-on {low:08x}")
    } else {
        let title = title::Title::open(source)?;
        if high == GAME && !title.program.is_file() {
            return Err(format!(
                "{}: its program {}.rpx is missing",
                source.display(),
                title.name
            ));
        }
        title.name
    };
    let destination = title_directory(root, high, low)?;
    let titles = destination.parent().unwrap_or(root);
    let from = fs::canonicalize(source).map_err(error(source))?;
    if from != destination && (from.starts_with(titles) || destination.starts_with(&from)) {
        return Err(format!(
            "{}: this folder overlaps the installed games. Choose a copy outside the console storage",
            source.display()
        ));
    }
    title::remove_abandoned(titles).map_err(error(titles))?;
    let prefix = format!("mlc/usr/title/{high:08x}/{low:08x}/");
    let replaces = destination.exists();
    let rights = root.join("slc/rights");
    require_ticket(source, &rights, id)?;
    let installed = |action| Installation {
        id,
        name,
        action,
        game: match high {
            GAME => Some(id),
            UPDATE
                if root
                    .join(format!("mlc/usr/title/{GAME:08x}/{low:08x}"))
                    .is_dir() =>
            {
                Some((u64::from(GAME) << 32) | u64::from(low))
            }
            _ => None,
        },
    };
    // An installed copy that cannot be read is replaced too.
    if replaces && title::same_tree(source, &destination).unwrap_or(false) {
        record_missing(&mut manifest, root, &destination, &prefix)?;
        return Ok(installed(InstallAction::Unchanged));
    }

    let staging = title::Staging::new(&destination).map_err(error(&destination))?;
    // The installed titles can be a link to another drive.
    let needed = title::tree_size(source, false).map_err(error(source))?;
    title::require_space(titles, needed)?;
    title::copy_title_tree(source, &staging.path).map_err(error(&staging.path))?;
    let mut files = BTreeMap::new();
    let paths = files_under(&staging.path).map_err(error(&staging.path))?;
    for (path, hash) in paths.iter().zip(sha256::files(&paths, |_| true)) {
        let hash = hash.map_err(error(path))?;
        let inside = relative(&staging.path, path)?;
        files.insert(format!("{prefix}{inside}"), hash);
    }
    let before = manifest.stage(root)?;
    manifest.files.retain(|path, _| !path.starts_with(&prefix));
    let without = manifest.stage(root)?;
    manifest.files.extend(files);
    let complete = manifest.stage(root)?;

    add_to_title_list(&rights, id)?;
    if replaces {
        if !title::same_tree(source, &staging.path).map_err(error(source))? {
            return Err(format!("{}: changed while it was copied", source.display()));
        }
        sync_file_system(&staging.path).map_err(error(&staging.path))?;
        replace(&staging, &destination, [&before, &without, &complete])?;
    } else {
        staging.publish(&destination).map_err(error(&destination))?;
        sync_dir(titles).map_err(error(titles))?;
        complete.publish()?;
    }
    Ok(installed(if replaces {
        InstallAction::Replaced
    } else {
        InstallAction::Installed
    }))
}

/// Where a title belongs. One folder on the way can be a link to another drive. A link to elsewhere in the
/// storage, such as the saves, would let the installation change what is there, and so could a second one.
fn title_directory(root: &Path, high: u32, low: u32) -> Result<PathBuf, String> {
    let resolve =
        |path: &Path| fs::canonicalize(path).map_err(|e| format!("{}: {e}", path.display()));
    let root = resolve(root)?;
    let mut path = root.clone();
    let (high, low) = (format!("{high:08x}"), format!("{low:08x}"));
    for part in ["mlc", "usr", "title", &high, &low] {
        path.push(part);
        if path.is_symlink() {
            let target = resolve(&path)?;
            let moved = !path.starts_with(&root);
            if part != low && !moved && !target.starts_with(&root) && !root.starts_with(&target) {
                path = target;
                continue;
            }
            return Err(format!(
                "{}: this is a link. Put a real folder in its place before adding games",
                path.display()
            ));
        }
    }
    Ok(path)
}

/// Records the files of an installed title that a stopped installation left without a record.
fn record_missing(
    manifest: &mut Manifest,
    root: &Path,
    title: &Path,
    prefix: &str,
) -> Result<(), String> {
    let recorded = manifest.files.len();
    for path in files_under(title).map_err(|e| format!("{}: {e}", title.display()))? {
        let name = format!("{prefix}{}", relative(title, &path)?);
        if !manifest.files.contains_key(&name) {
            let hash = sha256::file(&path).map_err(|e| format!("{}: {e}", path.display()))?;
            manifest.files.insert(name, hash);
        }
    }
    if manifest.files.len() == recorded {
        return Ok(());
    }
    manifest.save(root)
}

/// Exchanges the installed title with the staged one, and the record with it. A failure puts both
/// back. Stopping between the steps leaves files without a record, but never with a wrong one.
fn replace(
    staging: &title::Staging,
    destination: &Path,
    [before, without, complete]: [&StagedManifest; 3],
) -> Result<(), String> {
    let failed = |e: std::io::Error| format!("{}: {e}", destination.display());
    let parent = destination.parent().unwrap_or(destination);
    let mut error = match without.publish() {
        Ok(()) => match staging.exchange(destination) {
            Ok(()) => {
                let recorded = sync_dir(parent)
                    .map_err(failed)
                    .and_then(|()| complete.rename());
                // With its record in place the new title stays, even if that is not on the disk yet.
                let Err(error) = recorded else {
                    return complete.sync();
                };
                // The old record is wrong for the new files, which stay if this fails.
                if let Err(e) = staging.exchange(destination) {
                    return Err(format!("{error}. {}", failed(e)));
                }
                error
            }
            Err(e) => failed(e),
        },
        Err(e) => e,
    };
    if let Err(e) = before.publish() {
        error = format!("{error}. {e}");
    }
    Err(error)
}

/// Where ES keeps the tickets of a title: a shard and file chosen from the title ID's SHA-1.
fn ticket_path(rights: &Path, id: u64) -> PathBuf {
    let digest = sha1(&id.to_be_bytes());
    rights.join(format!(
        "ticket/apps/{:04x}/{:08x}.tik",
        digest[2] & 0xF,
        digest[3] & 0x1F
    ))
}

/// The size that a ticket gives for itself, which is more than there is when it is cut off.
fn record_size(record: &[u8]) -> usize {
    if record[0x1BC] == 0 {
        return TICKET_BASE;
    }
    record
        .get(EXTENSION_SIZE..EXTENSION_SIZE + 4)
        .map_or(usize::MAX, |size| {
            TICKET_BASE + u32::from_be_bytes(size.try_into().unwrap()) as usize
        })
}

/// The records of a ticket file, which can hold several tickets one after another.
fn tickets(file: &[u8]) -> Vec<&[u8]> {
    let mut records = Vec::new();
    let mut rest = file;
    while rest.len() >= TICKET_BASE {
        let length = record_size(rest).min(rest.len());
        records.push(&rest[..length]);
        rest = &rest[length..];
    }
    records
}

fn ticket_id(record: &[u8]) -> Option<u64> {
    let id = record.get(TICKET_TITLE_ID..TICKET_TITLE_ID + 8)?;
    Some(u64::from_be_bytes(id.try_into().unwrap()))
}

/// Checks that `slc/rights` already holds an ES ticket for `id` from the user's console dump. MCP does not start
/// a title when the signature on its ticket is wrong, so such a title is refused here. An update or DLC does not
/// start by itself, so only the ticket's presence is checked for those.
fn require_ticket(source: &Path, rights: &Path, id: u64) -> Result<(), String> {
    let path = ticket_path(rights, id);
    let file = match fs::read(&path) {
        Ok(file) => file,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => {
            return Err(no_ticket(source, rights, id));
        }
        Err(e) => return Err(format!("{}: {e}", path.display())),
    };
    let mut records = tickets(&file);
    records.retain(|record| ticket_id(record) == Some(id));
    if records.is_empty() {
        return Err(no_ticket(source, rights, id));
    }
    if matches!(id >> 32, 0x0005_000C | 0x0005_000E) {
        return Ok(());
    }
    // Without the console's certificates or the whole ticket, MCP is the first to tell.
    let certificates = fs::read(rights.join("sys/cert.sys")).unwrap_or_default();
    if records.iter().all(|record| {
        record.len() == record_size(record)
            && signature::verify(record, &certificates) == Some(false)
    }) {
        return Err(format!(
            "{}: the signature is wrong on your console storage's ticket for it ({id:016x}), so the console's \
             software would refuse to start it. If your console has a valid ticket for it, make a new dump of \
             system/rights, choose it on the Storage page, then use Reset there",
            source.display()
        ));
    }
    Ok(())
}

fn no_ticket(source: &Path, rights: &Path, id: u64) -> String {
    let reason = if super::has_tickets(rights) {
        format!(
            "your console storage has no ticket for it ({id:016x}). If your console has it, make a new dump \
             that includes system/rights, choose it on the Storage page, then use Reset there"
        )
    } else {
        "your console storage has no game tickets. They come from system/rights in the dump. Choose a dump that \
         has it on the Storage page, then use Reset there"
            .into()
    };
    format!("{}: {reason}", source.display())
}

/// The title list names the titles ES holds tickets for, as consecutive big-endian IDs.
fn add_to_title_list(rights: &Path, id: u64) -> Result<(), String> {
    let path = rights.join("sys/title.list");
    let mut list = match fs::read(&path) {
        Ok(list) => list,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Vec::new(),
        Err(e) => return Err(format!("{}: {e}", path.display())),
    };
    if list.chunks_exact(8).any(|entry| entry == id.to_be_bytes()) {
        return Ok(());
    }
    list.extend(id.to_be_bytes());
    stage_file(&path, |out| std::io::Write::write_all(out, &list))
        .map_err(|e| format!("{}: {e}", path.display()))
}

pub(super) fn sha1(data: &[u8]) -> [u8; 20] {
    let mut hash: [u32; 5] = [
        0x6745_2301,
        0xEFCD_AB89,
        0x98BA_DCFE,
        0x1032_5476,
        0xC3D2_E1F0,
    ];
    let mut padded = data.to_vec();
    padded.push(0x80);
    while padded.len() % 64 != 56 {
        padded.push(0);
    }
    padded.extend(((data.len() as u64) * 8).to_be_bytes());
    for block in padded.chunks_exact(64) {
        let mut w = [0u32; 80];
        for (i, word) in block.chunks_exact(4).enumerate() {
            w[i] = u32::from_be_bytes(word.try_into().unwrap());
        }
        for i in 16..80 {
            w[i] = (w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]).rotate_left(1);
        }
        let [mut a, mut b, mut c, mut d, mut e] = hash;
        for (i, word) in w.iter().enumerate() {
            let (mix, constant) = match i {
                0..20 => ((b & c) | (!b & d), 0x5A82_7999),
                20..40 => (b ^ c ^ d, 0x6ED9_EBA1),
                40..60 => ((b & c) | (b & d) | (c & d), 0x8F1B_BCDC),
                _ => (b ^ c ^ d, 0xCA62_C1D6),
            };
            let next = a
                .rotate_left(5)
                .wrapping_add(mix)
                .wrapping_add(e)
                .wrapping_add(constant)
                .wrapping_add(*word);
            (e, d, c, b, a) = (d, c, b.rotate_left(30), a, next);
        }
        for (state, value) in hash.iter_mut().zip([a, b, c, d, e]) {
            *state = state.wrapping_add(value);
        }
    }
    let mut digest = [0; 20];
    for (out, word) in digest.chunks_exact_mut(4).zip(hash) {
        out.copy_from_slice(&word.to_be_bytes());
    }
    digest
}

#[cfg(test)]
mod tests {
    use super::*;

    fn hex(bytes: &[u8]) -> String {
        bytes.iter().map(|byte| format!("{byte:02x}")).collect()
    }

    #[test]
    fn sha1_matches_known_values() {
        assert_eq!(hex(&sha1(b"")), "da39a3ee5e6b4b0d3255bfef95601890afd80709");
        assert_eq!(
            hex(&sha1(b"abc")),
            "a9993e364706816aba3e25717850c26c9cd0d89d"
        );
        let long = b"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
        assert_eq!(hex(&sha1(long)), "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    }

    #[test]
    fn a_record_that_cannot_be_published_puts_the_old_title_back() {
        let scratch = title::Staging::new(&std::env::temp_dir().join("replace")).unwrap();
        let root = &scratch.path;
        let title = root.join("titles/title");
        fs::create_dir_all(&title).unwrap();
        fs::write(title.join("file"), "old").unwrap();
        let staging = title::Staging::new(&title).unwrap();
        fs::write(staging.path.join("file"), "new").unwrap();
        let record = |name: &str| {
            let files = BTreeMap::from([(name.to_string(), String::new())]);
            let manifest = Manifest {
                files,
                ..Default::default()
            };
            manifest.stage(root).unwrap()
        };
        let (before, without, complete) = (record("before"), record("without"), record("complete"));
        fs::remove_dir_all(&complete.staging.path).unwrap();
        replace(&staging, &title, [&before, &without, &complete]).unwrap_err();
        assert_eq!(fs::read_to_string(title.join("file")).unwrap(), "old");
        let files = Manifest::load(root).unwrap().files;
        assert!(files.contains_key("before"));
    }

    #[test]
    fn tickets_go_where_es_looks_for_them() {
        let path = |id| ticket_path(Path::new("r"), id);
        assert_eq!(
            path(0x0005_0000_1017_6900),
            Path::new("r/ticket/apps/0008/00000002.tik")
        );
        assert_eq!(
            path(0x0005_0000_1010_EC00),
            Path::new("r/ticket/apps/000a/00000014.tik")
        );
    }

    #[test]
    fn a_ticket_file_holds_several_records() {
        let record = |id: u64, ext_size: u32| {
            let mut bytes = vec![0; TICKET_BASE + ext_size as usize];
            bytes[TICKET_TITLE_ID..TICKET_TITLE_ID + 8].copy_from_slice(&id.to_be_bytes());
            if ext_size > 0 {
                bytes[0x1BC] = 1;
                bytes[EXTENSION_SIZE..EXTENSION_SIZE + 4].copy_from_slice(&ext_size.to_be_bytes());
            }
            bytes
        };
        let mut file = record(1, 0);
        file.extend(record(2, 0x14));
        let records = tickets(&file);
        assert_eq!(records.len(), 2);
        assert_eq!(
            records.iter().map(|r| ticket_id(r)).collect::<Vec<_>>(),
            [Some(1), Some(2)]
        );
        assert_eq!(records[0].len(), TICKET_BASE);
        assert_eq!(records[1].len(), TICKET_BASE + 0x14);
    }
}
