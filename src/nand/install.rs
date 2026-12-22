//! `rpxrecomp nand install`: adds a decrypted title dump (`code`, `content`, `meta`) to the NAND
//! when the NAND already holds a ticket for that title in `slc/rights`, and records it in MCP's
//! title list. A game's add-on content (DLC) has no program, only `content`.

use super::{Manifest, files_under, lock, relative, sha256, stage_file, sync_dir};
use crate::title;
use std::fs;
use std::path::{Path, PathBuf};

/// Games, their updates and their add-on content.
const INSTALLABLE: [u32; 3] = [0x0005_0000, 0x0005_000e, 0x0005_000c];
const ADD_ON: u32 = 0x0005_000c;

/// A version 1 ticket is this long before its extension header, whose size is at `EXTENSION_SIZE`.
const TICKET_BASE: usize = 0x2A4;
const EXTENSION_SIZE: usize = 0x2A8;
const TICKET_TITLE_ID: usize = 0x1DC;

pub(super) fn install(source: &Path, root: &Path) -> Result<(), String> {
    let _lock = lock(root)?;
    let mut manifest = Manifest::load(root)?;
    let id = title::id_of(source)?;
    let (high, low) = ((id >> 32) as u32, id as u32);
    if !INSTALLABLE.contains(&high) {
        return Err(format!(
            "{}: title {id:016x} is not a game, an update or add-on content",
            source.display()
        ));
    }
    let name = if high == ADD_ON {
        format!("add-on {low:08x}")
    } else {
        title::Title::open(source)?.name
    };
    let titles = root.join(format!("mlc/usr/title/{high:08x}"));
    title::remove_abandoned(&titles).map_err(|e| format!("{}: {e}", titles.display()))?;
    let destination = titles.join(format!("{low:08x}"));
    if destination.exists() {
        println!(
            "{}: already installed {:016x} ({})",
            root.display(),
            id,
            name
        );
        return Ok(());
    }

    let rights = root.join("slc/rights");
    require_ticket(source, &rights, id)?;

    let io_error = |path: &Path| {
        let path = path.to_path_buf();
        move |e: std::io::Error| format!("{}: {e}", path.display())
    };
    let staging = title::Staging::new(&destination).map_err(io_error(&destination))?;
    title::copy_tree(source, &staging.path).map_err(io_error(&staging.path))?;
    for path in files_under(&staging.path).map_err(io_error(&staging.path))? {
        let hash = sha256::file(&path).map_err(io_error(&path))?;
        let inside = relative(&staging.path, &path)?;
        manifest
            .files
            .insert(format!("mlc/usr/title/{high:08x}/{low:08x}/{inside}"), hash);
    }

    add_to_title_list(&rights, id)?;
    staging
        .publish(&destination)
        .map_err(io_error(&destination))?;
    sync_dir(destination.parent().unwrap_or(root)).map_err(io_error(&destination))?;
    manifest.save(root)?;
    println!("{}: installed {:016x} ({})", root.display(), id, name);
    Ok(())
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

/// The records of a ticket file, which can hold several tickets one after another.
fn tickets(file: &[u8]) -> Vec<&[u8]> {
    let mut records = Vec::new();
    let mut rest = file;
    while rest.len() >= TICKET_BASE {
        let extension = if rest[0x1BC] == 0 {
            0
        } else {
            rest.get(EXTENSION_SIZE..EXTENSION_SIZE + 4)
                .map_or(0, |size| {
                    u32::from_be_bytes(size.try_into().unwrap()) as usize
                })
        };
        let length = (TICKET_BASE + extension).min(rest.len());
        records.push(&rest[..length]);
        rest = &rest[length..];
    }
    records
}

fn ticket_id(record: &[u8]) -> Option<u64> {
    let id = record.get(TICKET_TITLE_ID..TICKET_TITLE_ID + 8)?;
    Some(u64::from_be_bytes(id.try_into().unwrap()))
}

/// Checks that `slc/rights` already holds an ES ticket for `id` from the user's console dump.
fn require_ticket(source: &Path, rights: &Path, id: u64) -> Result<(), String> {
    let path = ticket_path(rights, id);
    let file = match fs::read(&path) {
        Ok(file) => file,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => {
            return Err(no_ticket(source, rights, id));
        }
        Err(e) => return Err(format!("{}: {e}", path.display())),
    };
    if tickets(&file)
        .iter()
        .any(|record| ticket_id(record) == Some(id))
    {
        return Ok(());
    }
    Err(no_ticket(source, rights, id))
}

fn no_ticket(source: &Path, rights: &Path, id: u64) -> String {
    let reason = if super::has_tickets(rights) {
        format!(
            "this NAND has no ticket for title {id:016x}. If your console has this title, make a new \
             dump that includes system/rights, then reset the NAND from it"
        )
    } else {
        "this NAND has no game tickets, because its dump had no system/rights. Choose a complete dump, \
         then reset the NAND from it"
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

fn sha1(data: &[u8]) -> [u8; 20] {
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
