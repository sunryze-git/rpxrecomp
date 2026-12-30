//! ES keeps tickets, which say what a console may start, in `slc/rights/ticket/apps`. `rpxrecomp nand
//! tickets` adds those of games, updates and DLC from another copy of the console's rights, such as one
//! made after the player bought something. It only adds: whatever the NAND may start before, it may after.

use super::{Lock, error, files_under, lock, signature, stage_file};
use crate::sha1;
use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::path::{Path, PathBuf};

pub(super) const UPDATE: u32 = 0x0005_000e;
pub(super) const GAME: u32 = 0x0005_0000;
pub(super) const ADD_ON: u32 = 0x0005_000c;

/// A version 1 ticket is this long before its extension header, whose size is at `EXTENSION_SIZE`.
const TICKET_BASE: usize = 0x2A4;
const EXTENSION_SIZE: usize = 0x2A8;
const TICKET_ID: std::ops::Range<usize> = 0x1D0..0x1D8;
const DEVICE_ID: std::ops::Range<usize> = 0x1D8..0x1DC;
const TICKET_TITLE_ID: usize = 0x1DC;

/// Where ES keeps the tickets of a title: a shard and file chosen from the title ID's SHA-1.
pub(super) fn ticket_path(rights: &Path, id: u64) -> PathBuf {
    let digest = sha1::digest(&id.to_be_bytes());
    rights.join(format!(
        "ticket/apps/{:04x}/{:08x}.tik",
        digest[2] & 0xF,
        digest[3] & 0x1F
    ))
}

/// The size that a ticket gives for itself, which is more than there is when it is cut off.
pub(super) fn record_size(record: &[u8]) -> usize {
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
pub(super) fn tickets(file: &[u8]) -> Vec<&[u8]> {
    let mut records = Vec::new();
    let mut rest = file;
    while rest.len() >= TICKET_BASE {
        let length = record_size(rest).min(rest.len());
        records.push(&rest[..length]);
        rest = &rest[length..];
    }
    records
}

pub(super) fn ticket_id(record: &[u8]) -> Option<u64> {
    let id = record.get(TICKET_TITLE_ID..TICKET_TITLE_ID + 8)?;
    Some(u64::from_be_bytes(id.try_into().unwrap()))
}

/// The console that a ticket is for, or `None` if it is for every one. MCP takes the console's ID from
/// these tickets, so a NAND with those of two consoles has none, and its own no longer work. Like the
/// runtime's `ticket_device_id`, this counts only version 1 tickets with an RSA-2048 signature.
fn console_of(record: &[u8]) -> Option<u32> {
    if record[..4] != [0, 1, 0, 4] || record[0x1BC] != 1 {
        return None;
    }
    let id = u32::from_be_bytes(record[DEVICE_ID].try_into().unwrap());
    (id & 0xE000_0000 == 0x4000_0000).then_some(id)
}

/// The ticket of a title from Nintendo's server, without the certificates after it. A console that installs an
/// update gets this ticket too. It arrives without TLS, so the storage's certificates have to confirm it.
pub(crate) fn public_ticket<'a>(file: &'a [u8], id: u64, root: &Path) -> Result<&'a [u8], String> {
    let path = root.join("slc/rights/sys/cert.sys");
    let certificates = fs::read(&path).map_err(error(&path))?;
    tickets(file)
        .into_iter()
        .next()
        .filter(|ticket| ticket_id(ticket) == Some(id) && console_of(ticket).is_none())
        .filter(|ticket| trust(ticket, &certificates) == 2)
        .ok_or_else(|| "the ticket from the server does not have Nintendo's signature".into())
}

/// How far a ticket can be trusted: 0 if it is cut off or the console's software refuses it, 1 if nobody can
/// tell without its certificate, and 2 if its signature is right.
fn trust(record: &[u8], certificates: &[u8]) -> u8 {
    if record.len() != record_size(record) {
        return 0;
    }
    signature::verify(record, certificates).map_or(1, |right| if right { 2 } else { 0 })
}

/// Whether two tickets are the same one and `new` allows everything that `old` does. Buying more DLC sets
/// more bits in the extension, which lists the contents.
fn replaces(new: &[u8], old: &[u8]) -> bool {
    new.get(TICKET_ID) == old.get(TICKET_ID)
        && new.len() == old.len()
        && new[TICKET_BASE..]
            .iter()
            .zip(&old[TICKET_BASE..])
            .all(|(new, old)| old & !new == 0)
}

/// Adds a ticket to those that the NAND has in the same file. Returns whether it changed them.
fn add(records: &mut Vec<Vec<u8>>, new: &[u8], certificates: &[u8]) -> bool {
    let id = ticket_id(new);
    let game = id.is_some_and(|id| (id >> 32) as u32 == GAME);
    let trusted = trust(new, certificates);
    // One that is refused helps only where there is none, and a game needs no second good one.
    let enough = |old: &[u8]| {
        let old_trusted = trust(old, certificates);
        trusted == 0
            || old_trusted > trusted
            || old_trusted == trusted && (game || replaces(old, new))
    };
    let same = |old: &[u8]| ticket_id(old) == id;
    if records.iter().any(|old| same(old) && enough(old)) {
        return false;
    }
    records.retain(|old| !(same(old) && (game || replaces(new, old))));
    // A ticket that is cut off runs to the end of the file, so whole ones go before it.
    let end = records.iter().position(|old| old.len() != record_size(old));
    records.insert(end.unwrap_or(records.len()), new.to_vec());
    true
}

/// The records of a ticket file in the NAND, which need not exist.
fn stored(path: &Path) -> Result<Vec<Vec<u8>>, String> {
    match fs::read(path) {
        Ok(file) => Ok(tickets(&file).into_iter().map(<[u8]>::to_vec).collect()),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(Vec::new()),
        Err(e) => Err(error(path)(e)),
    }
}

fn store(path: &Path, records: &[Vec<u8>]) -> Result<(), String> {
    let file = records.concat();
    stage_file(path, |out| std::io::Write::write_all(out, &file)).map_err(error(path))
}

/// Adds a ticket from `public_ticket`.
pub(crate) fn add_public(ticket: &[u8], id: u64, root: &Path, _: &Lock) -> Result<(), String> {
    let rights = root.join("slc/rights");
    let certificates = fs::read(rights.join("sys/cert.sys")).unwrap_or_default();
    let path = ticket_path(&rights, id);
    let mut records = stored(&path)?;
    if add(&mut records, ticket, &certificates) {
        store(&path, &records)?;
    }
    Ok(())
}

/// The rights in what the player chose: a console dump, its `system` or `system/rights` folder, or a NAND.
fn rights_in(source: &Path) -> Option<PathBuf> {
    ["system/rights", "rights", "slc/rights", ""]
        .iter()
        .map(|part| source.join(part))
        .find(|rights| rights.join("ticket/apps").is_dir())
}

/// Adds the tickets in `source`. Returns for how many games there were new ones.
pub(super) fn add_tickets(source: &Path, root: &Path) -> Result<usize, String> {
    let nothing = || {
        format!(
            "{}: this folder has no game tickets. Choose the one that contains system/rights",
            source.display()
        )
    };
    let from = rights_in(source).ok_or_else(nothing)?;
    if !root.join(super::MANIFEST).is_file() {
        return Err(format!("{}: this is not a console storage", root.display()));
    }
    let _lock = lock(root)?;
    let rights = root.join("slc/rights");
    let certificates = [&rights, &from]
        .iter()
        .filter_map(|rights| fs::read(rights.join("sys/cert.sys")).ok())
        .find(|certificates| !certificates.is_empty())
        .unwrap_or_default();

    let mut console = None;
    let held = rights.join("ticket/apps");
    if held.is_dir() {
        for path in files_under(&held).map_err(error(&held))? {
            if !path
                .extension()
                .is_some_and(|kind| kind.eq_ignore_ascii_case("tik"))
            {
                continue;
            }
            let file = fs::read(&path).map_err(error(&path))?;
            console = console.or(tickets(&file).into_iter().find_map(console_of));
        }
    }

    let mut files: BTreeMap<PathBuf, Vec<Vec<u8>>> = BTreeMap::new();
    let mut changed = BTreeSet::new();
    let mut games = BTreeSet::new();
    let mut found = false;
    let apps = from.join("ticket/apps");
    for path in files_under(&apps).map_err(error(&apps))? {
        let file = fs::read(&path).map_err(error(&path))?;
        for record in tickets(&file) {
            let Some(id) = ticket_id(record) else {
                continue;
            };
            if ![GAME, UPDATE, ADD_ON].contains(&((id >> 32) as u32))
                || record.len() != record_size(record)
            {
                continue;
            }
            found = true;
            let target = ticket_path(&rights, id);
            if !files.contains_key(&target) {
                files.insert(target.clone(), stored(&target)?);
            }
            let records = files.get_mut(&target).unwrap();
            if add(records, record, &certificates) {
                let bound = console_of(record);
                console = console.or(bound);
                if bound.is_some() && bound != console {
                    return Err(format!(
                        "{}: these tickets are from another Wii U than your console storage",
                        source.display()
                    ));
                }
                changed.insert(target);
                games.insert(id as u32);
            }
        }
    }
    if !found {
        return Err(nothing());
    }
    for target in &changed {
        store(target, &files[target])?;
    }
    Ok(games.len())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::title;

    const KART: u64 = 0x0005_0000_1010_EC00;

    /// A ticket with its own ID, and an extension with these content bits.
    fn ticket(id: u64, number: u64, contents: &[u8]) -> Vec<u8> {
        let mut bytes = vec![0; TICKET_BASE];
        bytes[TICKET_ID].copy_from_slice(&number.to_be_bytes());
        bytes[TICKET_TITLE_ID..TICKET_TITLE_ID + 8].copy_from_slice(&id.to_be_bytes());
        if !contents.is_empty() {
            bytes[0x1BC] = 1;
            let size = 8 + contents.len() as u32;
            bytes.extend([0; 4]);
            bytes.extend(size.to_be_bytes());
            bytes.extend(contents);
        }
        bytes
    }

    struct Folders(title::Staging);

    impl Folders {
        fn new() -> Self {
            let folders = title::Staging::new(&std::env::temp_dir().join("tickets")).unwrap();
            fs::create_dir_all(folders.path.join("nand/slc/rights")).unwrap();
            fs::write(folders.path.join("nand/nand.json"), "{}").unwrap();
            Self(folders)
        }
        fn path(&self, name: &str) -> PathBuf {
            self.0.path.join(name)
        }
        fn give(&self, name: &str, data: &[u8]) {
            let path = self.path("dump/system/rights/ticket/apps").join(name);
            fs::create_dir_all(path.parent().unwrap()).unwrap();
            fs::write(path, data).unwrap();
        }
        fn hold(&self, id: u64, data: &[u8]) {
            let path = self.stored(id);
            fs::create_dir_all(path.parent().unwrap()).unwrap();
            fs::write(path, data).unwrap();
        }
        fn stored(&self, id: u64) -> PathBuf {
            ticket_path(&self.path("nand/slc/rights"), id)
        }
        fn read(&self, id: u64) -> Vec<u8> {
            fs::read(self.stored(id)).unwrap()
        }
        fn add(&self) -> Result<usize, String> {
            add_tickets(&self.path("dump"), &self.path("nand"))
        }
    }

    #[test]
    fn tickets_go_where_es_looks_for_them() {
        let path = |id| ticket_path(Path::new("r"), id);
        assert_eq!(
            path(0x0005_0000_1017_6900),
            Path::new("r/ticket/apps/0008/00000002.tik")
        );
        assert_eq!(path(KART), Path::new("r/ticket/apps/000a/00000014.tik"));
    }

    #[test]
    fn a_ticket_file_holds_several_records() {
        let (one, other) = (ticket(1, 0, &[]), ticket(2, 0, &[0; 12]));
        let file = [&one[..], &other].concat();
        assert_eq!(tickets(&file), [&one[..], &other]);
        assert_eq!(ticket_id(&other), Some(2));
    }

    #[test]
    fn new_tickets_join_the_old_ones() {
        let folders = Folders::new();
        let (game, update) = (ticket(KART, 1, &[]), ticket(KART | 0xE << 32, 2, &[]));
        // Another title in the same file, and one that is cut off after it.
        let other = ticket(7, 3, &[]);
        let cut = &ticket(8, 4, &[1; 8])[..TICKET_BASE + 9];
        folders.hold(KART, &[&other[..], cut].concat());
        // System titles are not for the player to add, and a cut-off ticket is none.
        let system = ticket(0x0005_0010_1004_0100, 5, &[]);
        let whole = ticket(0x0005_0000_1017_6900, 6, &[1; 8]);
        folders.give("0000/x.tik", &[&game[..], &update, &system].concat());
        folders.give("0001/y.tik", &whole[..whole.len() - 1]);
        folders.add().unwrap();
        assert_eq!(folders.read(KART), [&other[..], &game, cut].concat());
        assert_eq!(folders.read(KART | 0xE << 32), update);
        assert!(!folders.stored(0x0005_0010_1004_0100).exists());
        assert!(!folders.stored(0x0005_0000_1017_6900).exists());
        // The same again changes nothing.
        let before = folders.read(KART);
        folders.add().unwrap();
        assert_eq!(folders.read(KART), before);
    }

    #[test]
    fn dlc_rights_only_grow() {
        let id = KART | 0xC << 32;
        let folders = Folders::new();
        let (less, more) = (ticket(id, 1, &[1; 8]), ticket(id, 1, &[3; 8]));
        folders.hold(id, &less);
        folders.give("a", &more);
        folders.add().unwrap();
        assert_eq!(folders.read(id), more);
        // An older copy takes nothing away.
        folders.give("a", &less);
        folders.add().unwrap();
        assert_eq!(folders.read(id), more);
        // Neither has all of the other, or it is another ticket: both stay.
        let (beside, second) = (ticket(id, 1, &[4; 8]), ticket(id, 2, &[8; 8]));
        folders.give("a", &[&beside[..], &second].concat());
        folders.add().unwrap();
        assert_eq!(folders.read(id), [&more[..], &beside, &second].concat());
    }

    #[test]
    fn a_game_keeps_the_ticket_that_works() {
        let folders = Folders::new();
        let (first, second) = (ticket(KART, 1, &[]), ticket(KART, 2, &[]));
        folders.hold(KART, &first);
        folders.give("a", &second);
        folders.add().unwrap();
        assert_eq!(folders.read(KART), first);
    }

    #[test]
    fn a_good_ticket_takes_the_place_of_a_refused_one() {
        let certificates = signature::tests::certificate("XS");
        let mut good = ticket(KART, 1, &[]);
        signature::tests::sign(&mut good, "XS");
        let mut wrong = good.clone();
        wrong[0x1E6] ^= 1;
        assert_eq!(
            [trust(&wrong, &certificates), trust(&good, &certificates)],
            [0, 2]
        );
        let mut records = vec![wrong.clone()];
        assert!(add(&mut records, &good, &certificates));
        assert_eq!(records, [good.clone()]);
        assert!(!add(&mut records, &wrong, &certificates));
        // One that nobody can check is not better than a good one, even with more contents.
        let mut less = ticket(KART | 0xC << 32, 1, &[1; 8]);
        signature::tests::sign(&mut less, "XS");
        let mut unknown = ticket(KART | 0xC << 32, 1, &[3; 8]);
        signature::tests::sign(&mut unknown, "XX");
        let mut records = vec![less.clone()];
        assert!(!add(&mut records, &unknown, &certificates));
        assert_eq!(records, [less]);
        // Where there is none, it says more than nothing: adding the game tells what is wrong.
        let mut records = Vec::new();
        assert!(add(&mut records, &wrong, &certificates));
        assert!(!add(&mut records, &wrong, &certificates));
    }

    #[test]
    fn tickets_of_another_console_are_refused() {
        let folders = Folders::new();
        let bound = |id, number, device: u32| {
            let mut ticket = ticket(id, number, &[0; 12]);
            ticket[..4].copy_from_slice(&[0, 1, 0, 4]);
            ticket[DEVICE_ID].copy_from_slice(&device.to_be_bytes());
            ticket
        };
        let (game, update) = (0x0005_0000_1017_6900, KART | 0xE << 32);
        // The storage knows its console from any ticket, also a system title's.
        let system = 0x0005_0010_1004_0100;
        folders.hold(system, &bound(system, 1, 0x4123_4567));
        // The runtime reads no other files, so they do not count.
        let stray = folders.path("nand/slc/rights/ticket/apps/0000/00000000.bak");
        fs::create_dir_all(stray.parent().unwrap()).unwrap();
        fs::write(stray, bound(system, 1, 0x4321_0000)).unwrap();
        // Nothing is added, not even what would fit.
        folders.give("a", &bound(KART, 2, 0x4123_4567));
        folders.give("b", &bound(game, 3, 0x4321_0000));
        assert!(folders.add().unwrap_err().contains("another Wii U"));
        assert!(!folders.stored(KART).exists() && !folders.stored(game).exists());
        // A ticket for every console, such as a disc's, fits.
        folders.give("b", &bound(game, 3, 0));
        folders.give("c", &bound(update, 4, 0x4123_4567));
        folders.add().unwrap();
        assert!(folders.stored(KART).exists() && folders.stored(game).exists());
        // Without any bound ticket the first one decides.
        for id in [system, KART, game, update] {
            fs::remove_file(folders.stored(id)).unwrap();
        }
        folders.give("b", &bound(game, 3, 0x4321_0000));
        assert!(folders.add().is_err());
    }

    #[test]
    fn a_folder_without_tickets_is_refused() {
        let folders = Folders::new();
        fs::create_dir_all(folders.path("dump")).unwrap();
        assert!(folders.add().unwrap_err().contains("no game tickets"));
        folders.give("a", &ticket(0x0005_0010_1004_0100, 5, &[]));
        assert!(folders.add().unwrap_err().contains("no game tickets"));
        // Any of these folders will do.
        folders.give("a", &ticket(KART, 1, &[]));
        for part in ["dump", "dump/system", "dump/system/rights"] {
            add_tickets(&folders.path(part), &folders.path("nand")).unwrap();
            fs::remove_file(folders.stored(KART)).unwrap();
        }
        assert!(add_tickets(&folders.path("dump"), &folders.path("dump")).is_err());
    }
}
