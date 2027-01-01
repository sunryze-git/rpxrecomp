//! `rpxrecomp nus`: downloads the newest system titles, and updates of games, from Nintendo's update server
//! (NUS) and decrypts them with the keys of the user's console.
//!
//! The server sends everything without TLS. The metadata's signature and the hashes in it cover all that is
//! written, so neither the server nor the network has to be trusted.

mod aes;
mod http;
mod package;

use crate::nand::{self, Installation};
use crate::{sha1, sys, title};
use http::{Failure, Server};
use package::{Content, Damage, Entry, Listing, Metadata};
use std::cell::Cell;
use std::collections::BTreeMap;
use std::fs::{self, File};
use std::io::{self, BufWriter, Read, Seek, SeekFrom, Write};
use std::path::{Component, Path, PathBuf};

const USAGE: &str = "usage: rpxrecomp nus system --otp <otp.bin> --to <dump> [--region jpn|usa|eur] [--settings <dump>] [--fw <fw-body.bin>] [--server <url>]
       rpxrecomp nus title <title-id> --otp <otp.bin> --to <dir> [--server <url>]
       rpxrecomp nus newest <title-id> [--server <url>]
       rpxrecomp nus update <game-id> --otp <otp.bin> [--nand <nand>] [--json] [--server <url>]
system downloads the newest system titles into a console dump and decrypts the firmware body.
title downloads one title, such as a game's update, to <dir>/<high>/<low>.
newest prints the newest version of a title and its size in bytes, or none.
update installs the newest update of a game that is in the console storage.
otp.bin is the dump of your own console's OTP memory. It is only read.
--settings copies the console's settings, tickets and preferences from another dump first.
--region defaults to that of the Wii U Menu in the dump. --fw defaults to fw-body.bin in the dump.";

const SERVER: &str = "http://ccs.cdn.c.shop.nintendowifi.net/ccs/download";
/// The SHA-256 of the public key (modulus and exponent) that signs title metadata, `CP0000000b`.
const SIGNER: [u8; 32] = [
    0x7a, 0x13, 0x59, 0x05, 0xdc, 0x36, 0xf7, 0x3a, 0x7c, 0xea, 0x2f, 0x6c, 0x87, 0x52, 0x11, 0x00,
    0xf7, 0x9c, 0x05, 0xa5, 0xe1, 0xdc, 0x1f, 0x59, 0xb5, 0xff, 0x58, 0x92, 0x78, 0xee, 0x99, 0xd0,
];
const ATTEMPTS: u32 = 3;
/// The most that metadata, a ticket or a list of hashes can take.
const SMALL: u64 = 16 << 20;

const OS_TITLE: u64 = 0x0005_0010_1000_400A;
/// The system titles of system version 5.5.6. ? stands for the region, as in `scripts/system-titles.txt`.
const SYSTEM_TITLES: [&str; 53] = [
    "000500101000400a",
    "0005001010040?00",
    "0005001010041?00",
    "0005001010043?00",
    "0005001010044?00",
    "0005001010045?00",
    "0005001010047?00",
    "0005001010048?00",
    "0005001010049?00",
    "000500101004a?00",
    "000500101004b?00",
    "000500101004c?00",
    "000500101004d?00",
    "000500101004e?00",
    "000500101005a?00",
    "0005001010062?00",
    "0005001010066000",
    "0005001b10042300",
    "0005001b10042400",
    "0005001b1004f000",
    "0005001b10050000",
    "0005001b10051000",
    "0005001b10052000",
    "0005001b10053000",
    "0005001b10054000",
    "0005001b10056000",
    "0005001b10057000",
    "0005001b10058000",
    "0005001b10059?00",
    "0005001b1005c000",
    "0005001b1005f000",
    "0005001b10063000",
    "0005001b10065000",
    "0005001b10067?00",
    "0005001b10068000",
    "0005001b10069?00",
    "0005001b1006c000",
    "0005003010010?09",
    "0005003010010?0a",
    "0005003010011?09",
    "0005003010011?0a",
    "0005003010011?ff",
    "0005003010012?0a",
    "0005003010013?0a",
    "0005003010014?0a",
    "0005003010015?0a",
    "0005003010016?0a",
    "0005003010017?09",
    "0005003010017?0a",
    "0005003010018?0a",
    "0005003010019?0a",
    AMERICA_ONLY,
    "000500301006d?0a",
];
const AMERICA_ONLY: &str = "000500301001a10a";

/// The digit that stands for a region in title IDs.
fn region_digit(name: &str) -> Option<char> {
    match name.to_ascii_lowercase().as_str() {
        "jpn" => Some('0'),
        "usa" => Some('1'),
        "eur" => Some('2'),
        _ => None,
    }
}

/// The region of the only Wii U Menu in the dump.
fn region_of(dump: &Path) -> Option<char> {
    let menu = |digit: &char| {
        dump.join(format!(
            "storage_mlc01/sys/title/00050010/10040{digit}00/code"
        ))
        .is_dir()
    };
    let mut found = ['0', '1', '2'].into_iter().filter(menu);
    found.next().filter(|_| found.next().is_none())
}

/// Refuses to add the titles of one region to a dump of another.
fn check_region(dump: &Path, region: char) -> Result<(), String> {
    match region_of(dump) {
        Some(found) if found != region => Err(format!(
            "{}: this dump has the Wii U Menu of another region. Use another folder",
            dump.display()
        )),
        _ => Ok(()),
    }
}

fn system_titles(region: char) -> Vec<u64> {
    SYSTEM_TITLES
        .iter()
        .filter(|&&id| id != AMERICA_ONLY || region == '1')
        .map(|id| u64::from_str_radix(&id.replace('?', &region.to_string()), 16).unwrap())
        .collect()
}

/// What is used of the console's OTP memory. Never print these.
struct Keys {
    common: [u8; 16],
    /// Decrypts the firmware.
    firmware: [u8; 16],
}

impl Keys {
    const SIZE: u64 = 0x400;

    fn read(path: &Path) -> Result<Keys, String> {
        let name = path.display();
        let mut file = File::open(path).map_err(|e| format!("{name}: {e}"))?;
        let mut otp = Vec::new();
        (&mut file)
            .take(Self::SIZE + 1)
            .read_to_end(&mut otp)
            .map_err(|e| format!("{name}: {e}"))?;
        let key = |at: usize| <[u8; 16]>::try_from(&otp[at..at + 16]).unwrap();
        if otp.len() as u64 != Self::SIZE {
            return Err(format!(
                "{name}: this is no dump of a console's OTP memory, which has 1024 bytes"
            ));
        }
        let keys = Keys {
            firmware: key(0x90),
            common: key(0xE0),
        };
        if [keys.common, keys.firmware]
            .iter()
            .any(|key| key.iter().all(|b| b == &key[0]))
        {
            return Err(format!("{name}: the Wii U keys in this OTP dump are empty"));
        }
        Ok(keys)
    }
}

/// Tells Cafe how far the command is.
fn progress(step: std::fmt::Arguments<'_>) {
    if std::env::var_os("RPX_PROGRESS").is_some() {
        println!("rpx-progress: nus {step}");
    }
}

/// Counts the bytes of a download, in MB for Cafe.
#[derive(Default)]
struct Meter {
    total: Cell<u64>,
    /// In the contents that are complete.
    before: Cell<u64>,
}

impl Meter {
    /// On the error output, since the other one has the result.
    fn show(&self, bytes: u64) {
        const MB: u64 = 1_000_000;
        if std::env::var_os("RPX_PROGRESS").is_some() {
            let total = self.total.get().div_ceil(MB);
            eprintln!("rpx-progress: download {} {total}", bytes.div_ceil(MB));
        }
    }
}

struct Metered<'a, R> {
    body: R,
    meter: Option<&'a Meter>,
    read: u64,
    shown: u64,
}

impl<R: Read> Read for Metered<'_, R> {
    fn read(&mut self, buffer: &mut [u8]) -> io::Result<usize> {
        let size = self.body.read(buffer)?;
        self.read += size as u64;
        if let Some(meter) = self.meter
            && self.read - self.shown >= 1_000_000
        {
            self.shown = self.read;
            meter.show(meter.before.get() + self.read);
        }
        Ok(size)
    }
}

/// Why a download failed for good.
struct Problem {
    text: String,
    /// It arrived at every attempt, and never matched its hash.
    damaged: bool,
}

impl From<String> for Problem {
    fn from(text: String) -> Self {
        let damaged = false;
        Problem { text, damaged }
    }
}

/// Ends a long download when the user stops the command.
struct Stoppable<R>(R);

impl<R: Read> Read for Stoppable<R> {
    fn read(&mut self, buffer: &mut [u8]) -> io::Result<usize> {
        if sys::interrupted() {
            return Err(io::Error::other("canceled"));
        }
        self.0.read(buffer)
    }
}

struct Source {
    server: Server,
    signer: [u8; 32],
    common: [u8; 16],
    meter: Option<Meter>,
}

#[derive(Debug, PartialEq)]
enum Outcome {
    Downloaded(u16),
    Current(u16),
}

impl Source {
    /// Tries a download again when it broke, until `ATTEMPTS`.
    fn attempt<T>(
        &self,
        file: &str,
        mut run: impl FnMut(u64, &mut dyn Read) -> Result<T, Damage>,
    ) -> Result<Option<T>, Problem> {
        let mut problem = Problem {
            text: String::new(),
            damaged: true,
        };
        for _ in 0..ATTEMPTS {
            if sys::interrupted() {
                return Err(String::from("canceled").into());
            }
            let mut hash = false;
            let text = match self.server.get(file) {
                Ok((size, body)) => match run(size, &mut Stoppable(body)) {
                    Ok(value) => return Ok(Some(value)),
                    Err(Damage::Format(why)) => return Err(why.into()),
                    Err(Damage::Hash) => {
                        hash = true;
                        format!("{file}: the download is damaged")
                    }
                    Err(Damage::Io(e)) => format!("{file}: {e}"),
                },
                Err(Failure::Missing) => return Ok(None),
                Err(Failure::Broken(why)) => why,
            };
            let damaged = problem.damaged && hash;
            problem = Problem { text, damaged };
        }
        Err(problem)
    }

    fn small(&self, file: &str) -> Result<Option<Vec<u8>>, String> {
        self.attempt(file, |size, body| {
            if size > SMALL {
                return Err(Damage::Format(format!("{file}: too large")));
            }
            let mut data = vec![0; size as usize];
            body.read_exact(&mut data)?;
            Ok(data)
        })
        .map_err(|problem| problem.text)
    }

    fn needed(&self, file: &str) -> Result<Vec<u8>, String> {
        self.small(file)?
            .ok_or_else(|| format!("{file}: not on the server"))
    }

    /// Downloads a content and writes it decrypted to `to`, from its start.
    fn content(
        &self,
        id: u64,
        key: &aes::Key,
        content: &Content,
        to: &mut (impl Write + Seek),
    ) -> Result<(), Problem> {
        let file = format!("{id:016x}/{:08x}", content.id);
        let tree = if content.is_hashed() {
            self.needed(&format!("{file}.h3"))?
        } else {
            Vec::new()
        };
        self.attempt(&file, |size, body| {
            let mut body = Metered {
                body,
                meter: self.meter.as_ref(),
                read: 0,
                shown: 0,
            };
            if size != content.encrypted_size() {
                return Err(Damage::Format(format!(
                    "{file}: the server has another size"
                )));
            }
            to.seek(SeekFrom::Start(0))?;
            content.decrypt(key, &tree, &mut body, to)
        })?
        .ok_or_else(|| format!("{file}: not on the server"))?;
        if let Some(meter) = &self.meter {
            meter
                .before
                .update(|bytes| bytes + content.encrypted_size());
            meter.show(meter.before.get());
        }
        Ok(())
    }

    /// The metadata of a title's newest version, or nothing when the server has no such title.
    fn newest(&self, id: u64) -> Result<Option<(Vec<u8>, Metadata)>, String> {
        let Some(tmd) = self.small(&format!("{id:016x}/tmd"))? else {
            return Ok(None);
        };
        let metadata = Metadata::parse(&tmd, id, &self.signer)?;
        Ok(Some((tmd, metadata)))
    }

    /// Brings the title in `directory` to the newest version. Its files are complete at any time. The new
    /// ones are collected in `work`, which has to be on the same file system.
    fn title(&self, id: u64, directory: &Path, work: &Path) -> Result<Outcome, String> {
        let newest = self.newest(id)?.ok_or("not on Nintendo's server")?;
        let metadata = &newest.1;
        // An old version has a valid signature too.
        if let Some(present) = title::version_of(directory)
            && present > metadata.version
        {
            return Err(format!(
                "the server has version {}, older than version {present} in {}, which stays",
                metadata.version,
                directory.display()
            ));
        }
        let ticket = self.ticket(id)?;
        self.download(id, &newest, &ticket, directory, work)
    }

    fn ticket(&self, id: u64) -> Result<Vec<u8>, String> {
        self.small(&format!("{id:016x}/cetk"))?.ok_or_else(|| {
            "Nintendo's server gives out no ticket for it, as for games and DLC that were sold. Dump your own copy".into()
        })
    }

    /// The rest of `title`, for this version.
    fn download(
        &self,
        id: u64,
        (tmd, metadata): &(Vec<u8>, Metadata),
        ticket: &[u8],
        directory: &Path,
        work: &Path,
    ) -> Result<Outcome, String> {
        if let Some(meter) = &self.meter {
            meter.total.set(metadata.size());
        }
        let key = package::title_key(ticket, id, &self.common)?;
        let list = metadata.content(0)?;
        if list.size > SMALL {
            return Err("the title's list of files is too large".into());
        }
        let mut fst = io::Cursor::new(Vec::new());
        self.content(id, &key, list, &mut fst).map_err(|problem| {
            if problem.damaged {
                progress(format_args!("keys-rejected"));
            }
            format!(
                "{}. If this happens for every title, the keys are not those of a retail Wii U",
                problem.text
            )
        })?;
        let fst = fst.into_inner();
        let listing = package::listing(&fst)?;
        let files = &listing.files;
        if is_current(directory, metadata, &listing) {
            return Ok(Outcome::Current(metadata.version));
        }

        let mut contents: BTreeMap<u16, Vec<&Entry>> = BTreeMap::new();
        for file in files {
            contents.entry(file.content).or_default().push(file);
        }
        let mut largest = 0;
        let mut needed = list.encrypted_size();
        for &index in contents.keys() {
            let content = metadata.content(index)?;
            largest = largest.max(content.size);
            needed += content.encrypted_size();
        }
        if let Some(meter) = &self.meter {
            // Without the contents that no file is in.
            meter.total.set(needed);
        }
        let size = files.iter().map(|file| file.size).sum::<u64>();
        title::require_space(work, size + largest)?;

        let staging = title::Staging::new(&work.join("title")).map_err(error(work))?;
        for part in ["code", "content", "meta"] {
            let part = staging.path.join(part);
            fs::create_dir(&part).map_err(error(&part))?;
        }
        for path in &listing.directories {
            let path = staging.path.join(path);
            fs::create_dir_all(&path).map_err(error(&path))?;
        }
        for (index, files) in contents {
            let plain = staging.path.join("content.partial");
            let mut data = File::create_new(&plain).map_err(error(&plain))?;
            let content = metadata.content(index)?;
            self.content(id, &key, content, &mut data)
                .map_err(|problem| problem.text)?;
            let length = data.metadata().map_err(error(&plain))?.len();
            for file in files {
                let path = staging.path.join(&file.path);
                if file
                    .offset
                    .checked_add(file.size)
                    .is_none_or(|end| end > length)
                {
                    return Err(format!("{}: is outside its content", file.path.display()));
                }
                copy_part(&mut data, file, &path).map_err(error(&path))?;
            }
            fs::remove_file(&plain).map_err(error(&plain))?;
        }
        // The console keeps these two with the title.
        for (name, data) in [("title.tmd", tmd), ("title.fst", &fst)] {
            let path = staging.path.join("code").join(name);
            fs::write(&path, data).map_err(error(&path))?;
        }

        if directory.exists() {
            staging.exchange(directory).map_err(error(directory))?;
        } else {
            let parent = directory.parent().unwrap_or(directory);
            fs::create_dir_all(parent).map_err(error(parent))?;
            staging.publish(directory).map_err(error(directory))?;
        }
        Ok(Outcome::Downloaded(metadata.version))
    }
}

fn error(path: &Path) -> impl Fn(io::Error) -> String + use<> {
    let path = path.to_path_buf();
    move |e| format!("{}: {e}", path.display())
}

fn copy_part(content: &mut File, file: &Entry, to: &Path) -> io::Result<()> {
    if let Some(parent) = to.parent() {
        fs::create_dir_all(parent)?;
    }
    content.seek(SeekFrom::Start(file.offset))?;
    let mut out = BufWriter::new(File::create_new(to)?);
    io::copy(&mut content.take(file.size), &mut out)?;
    out.flush()
}

/// Whether the directory has this version with all folders, and all files in their full size.
fn is_current(directory: &Path, metadata: &Metadata, listing: &Listing) -> bool {
    title::version_of(directory) == Some(metadata.version)
        && listing
            .directories
            .iter()
            .all(|path| directory.join(path).is_dir())
        && listing.files.iter().all(|file| {
            fs::metadata(directory.join(&file.path))
                .is_ok_and(|found| found.is_file() && found.len() == file.size)
        })
}

/// Downloads the newest update of a game in the console storage, adds the ticket that belongs to it, and installs it
/// in place of an older one.
fn update(source: &Source, game: u64, root: &Path) -> Result<Installation, String> {
    const GAME: u64 = 0x0005_0000;
    const UPDATE: u64 = 0x0005_000E;
    let directory = |kind: u64| root.join(format!("mlc/usr/title/{kind:08x}/{:08x}", game as u32));
    // Not Title::open, which also takes a program from the installed update.
    let has_program = title::list(&directory(GAME).join("code")).is_ok_and(|files| {
        files.iter().any(|path| {
            path.extension()
                .is_some_and(|e| e.eq_ignore_ascii_case("rpx"))
        })
    });
    if game >> 32 != GAME || !has_program {
        return Err("this game is not in the console storage".into());
    }
    // Held to the end, so that nothing starts the game or installs something else meanwhile.
    let lock = nand::lock(root)?;
    title::remove_abandoned(root).map_err(error(root))?;
    let id = UPDATE << 32 | u64::from(game as u32);
    let newest = source
        .newest(id)?
        .ok_or("Nintendo's server has no update for this game")?;
    let installed = directory(UPDATE);
    if title::version_of(&installed).is_some_and(|version| version >= newest.1.version) {
        return nand::install_locked(&installed, root, &lock);
    }
    let file = source.ticket(id)?;
    let ticket = nand::tickets::public_ticket(&file, id, root)?;
    let work = title::Staging::new(&root.join("update")).map_err(error(root))?;
    let title = work.path.join("title");
    source.download(id, &newest, &file, &title, &work.path)?;
    if sys::interrupted() {
        return Err("canceled".into());
    }
    nand::tickets::add_public(ticket, id, root, &lock)?;
    nand::install_locked(&title, root, &lock)
}

/// Where a system title is in a dump: the OS title on the system volume, the others on the MLC.
fn place(id: u64) -> String {
    let volume = if id == OS_TITLE {
        "system"
    } else {
        "storage_mlc01/sys"
    };
    format!("{volume}/title/{:08x}/{:08x}", id >> 32, id as u32)
}

/// The real path of a folder that need not exist yet.
fn real_path(path: &Path) -> Result<PathBuf, String> {
    let path = std::path::absolute(path).map_err(error(path))?;
    let there = path.ancestors().find(|path| path.exists());
    let there = there.unwrap_or(&path);
    let rest = path.strip_prefix(there).unwrap_or(Path::new(""));
    // Where that leads is only known once the folders are there.
    if rest.components().any(|part| part == Component::ParentDir) {
        return Err(format!("{}: write this path without ..", path.display()));
    }
    Ok(fs::canonicalize(there).map_err(error(there))?.join(rest))
}

/// Copies what only the console has from one dump to another, in place of what is there. The keys in `otp` are
/// never copied. Everything is checked before the first change, also for the download of `region` that follows.
fn copy_settings(from: &Path, to: &Path, otp: &Path, region: char) -> Result<(), String> {
    const PARTS: [(&str, bool); 3] = [("config", true), ("rights", true), ("proc/prefs", false)];
    let (root, dump) = (real_path(from)?, real_path(to)?);
    let without_keys = |folder: &Path| {
        if !folder.is_dir() {
            return Ok(());
        }
        for file in crate::nand::files_under(folder).map_err(error(folder))? {
            if title::same_file(&file, otp).map_err(error(&file))? {
                return Err(format!(
                    "{}: this file has the console's keys. Move it out of the folder",
                    file.display()
                ));
            }
        }
        Ok(())
    };
    // What is replaced is deleted, and the console storage gets a copy of the rest. So neither the keys nor any of
    // the source may be there.
    for volume in ["system", "storage_mlc01"] {
        without_keys(&dump.join(volume))?;
    }
    let apart = |a: &Path| {
        if a.starts_with(&dump) || dump.starts_with(a) {
            return Err(format!(
                "{} and {}: one is inside the other. Use another folder",
                a.display(),
                dump.display()
            ));
        }
        Ok(())
    };
    if root != dump {
        apart(&root)?;
    }
    for (part, needed) in PARTS {
        let source = from.join("system").join(part);
        if !source.is_dir() {
            if needed {
                return Err(format!("{}: missing from this dump", source.display()));
            }
            continue;
        }
        if root != dump {
            apart(&real_path(&source)?)?;
        }
        without_keys(&source)?;
    }
    // A link would lead the changes elsewhere, such as into the source.
    let parts = PARTS.map(|(part, _)| format!("system/{part}"));
    for place in parts
        .into_iter()
        .chain(system_titles(region).into_iter().map(place))
    {
        let place = to.join(place);
        let link = place
            .ancestors()
            .take_while(|path| *path != to)
            .find(|path| path.is_symlink());
        if let Some(link) = link {
            return Err(format!("{}: this is a link", link.display()));
        }
    }
    if root == dump {
        return Ok(());
    }
    for (part, _) in PARTS {
        let source = from.join("system").join(part);
        let target = to.join("system").join(part);
        if !source.is_dir() {
            if target.exists() {
                fs::remove_dir_all(&target).map_err(error(&target))?;
            }
            continue;
        }
        let parent = target.parent().unwrap_or(to);
        fs::create_dir_all(parent).map_err(error(parent))?;
        title::require_space(
            parent,
            title::tree_size(&source, true).map_err(error(&source))?,
        )?;
        let staging = title::Staging::new(&target).map_err(error(&target))?;
        title::copy_tree(&source, &staging.path).map_err(error(&source))?;
        if target.exists() {
            staging.exchange(&target).map_err(error(&target))?;
        } else {
            staging.publish(&target).map_err(error(&target))?;
        }
    }
    Ok(())
}

/// The body of the console's `fw.img`, decrypted, as `rpxrecomp iosu` reads it.
fn firmware_body(image: &[u8], key: &[u8; 16]) -> Result<Vec<u8>, &'static str> {
    const HEADER: usize = 0x200;
    const PLAIN: u8 = 1;
    /// The sizes of the body's own header and of the loader after it. The ELF file follows.
    const START: [u32; 2] = [0x100, 0x504];

    let word = |data: &[u8], at: usize| {
        let bytes = data.get(at..at + 4)?;
        Some(u32::from_be_bytes(bytes.try_into().ok()?))
    };
    if !image.starts_with(b"\xEF\xA2\x82\xD9") {
        return Err("this is no fw.img");
    }
    let size = word(image, 0x1AC).ok_or("the fw.img is cut off")? as usize;
    let body = image
        .get(HEADER..)
        .and_then(|rest| rest.get(..size))
        .ok_or("the fw.img is cut off")?;
    if !size.is_multiple_of(16) || image[0x1B0..0x1C4] != sha1::digest(body) {
        return Err("the fw.img is damaged");
    }
    let mut body = body.to_vec();
    if image[0x1A1] & PLAIN == 0 {
        aes::Key::new(key).decrypt(&mut body, &mut [0; 16]);
    }
    let wrong = "the firmware key in the OTP dump does not decrypt this fw.img";
    let start = (START[0] + START[1]) as usize;
    let elf = body
        .get(start..)
        .filter(|elf| elf.starts_with(b"\x7fELF\x01\x02"))
        .ok_or(wrong)?;
    if image[0x1A1] & PLAIN == 0 {
        // Only the first block needs the initialization vector, which the OTP does not have. The block has the
        // two sizes, the ELF file's size and a zero.
        let size = elf_size(elf).ok_or(wrong)?;
        for (at, value) in [START[0], START[1], size, 0].into_iter().enumerate() {
            body[4 * at..4 * at + 4].copy_from_slice(&value.to_be_bytes());
        }
    }
    Ok(body)
}

/// The size of a big-endian ELF file, from the parts it names.
fn elf_size(elf: &[u8]) -> Option<u32> {
    let word = |at: usize| Some(u32::from_be_bytes(elf.get(at..at + 4)?.try_into().ok()?));
    let half = |at: usize| {
        Some(u32::from(u16::from_be_bytes(
            elf.get(at..at + 2)?.try_into().ok()?,
        )))
    };
    let (programs, sections) = (word(0x1C)?, word(0x20)?);
    let (program_size, count) = (half(0x2A)?, half(0x2C)?);
    let mut end = sections.checked_add(half(0x2E)? * half(0x30)?)?;
    end = end.max(programs.checked_add(program_size * count)?);
    for n in 0..count {
        let at = programs.checked_add(n * program_size)? as usize;
        end = end.max(word(at + 4)?.checked_add(word(at + 16)?)?);
    }
    (end as usize <= elf.len()).then_some(end)
}

/// Writes the firmware body to `to`, but never over another one.
fn write_firmware(dump: &Path, keys: &Keys, to: &Path) -> Result<(), String> {
    let path = dump.join(place(OS_TITLE)).join("code/fw.img");
    let image = fs::read(&path).map_err(error(&path))?;
    let body = firmware_body(&image, &keys.firmware)
        .map_err(|reason| format!("{}: {reason}", path.display()))?;
    match fs::read(to) {
        Ok(old) if old == body => {
            println!("firmware: {} is up to date", to.display());
            return Ok(());
        }
        Ok(_) => {
            return Err(format!(
                "{}: this is another file. Move it away or name another with --fw",
                to.display()
            ));
        }
        Err(e) if e.kind() == io::ErrorKind::NotFound => {}
        Err(e) => return Err(error(to)(e)),
    }
    let staging = title::Staging::new(to).map_err(error(to))?;
    let staged = staging.path.join("fw");
    fs::write(&staged, body).map_err(error(&staged))?;
    sys::rename_new(&staged, to).map_err(error(to))?;
    println!("firmware: decrypted to {}", to.display());
    Ok(())
}

fn system(
    source: &Source,
    keys: &Keys,
    dump: &Path,
    region: char,
    fw: &Path,
) -> Result<(), String> {
    fs::create_dir_all(dump).map_err(error(dump))?;
    let titles = system_titles(region);
    let mut failed = Vec::new();
    progress(format_args!("titles {}", titles.len()));
    for (n, &id) in titles.iter().enumerate() {
        let step = format!("[{}/{}] {id:016x}", n + 1, titles.len());
        progress(format_args!("title {id:016x}"));
        match source.title(id, &dump.join(place(id)), dump) {
            Ok(outcome) => {
                let (version, what) = match outcome {
                    Outcome::Downloaded(version) => (version, "downloaded"),
                    Outcome::Current(version) => (version, "is up to date"),
                };
                println!("{step}: version {version} {what}");
                progress(format_args!("saved {id:016x}"));
            }
            Err(why) if n == 0 || sys::interrupted() => {
                return Err(format!("{id:016x}: {why}"));
            }
            Err(why) => {
                eprintln!("{step}: {why}");
                progress(format_args!("failed {id:016x}"));
                failed.push(format!("{id:016x}"));
            }
        }
    }
    for (part, what) in [
        ("config", "the console's settings"),
        ("rights", "the tickets of your games"),
    ] {
        if !dump.join("system").join(part).is_dir() {
            println!(
                "note: {}/system/{part} is missing. It holds {what}, which only your console has",
                dump.display()
            );
        }
    }
    let mut problems = Vec::new();
    progress(format_args!("firmware"));
    if let Err(why) = write_firmware(dump, keys, fw) {
        problems.push(why);
    }
    if !failed.is_empty() {
        problems.push(format!(
            "{} of {} titles failed: {}. Run this again to get them",
            failed.len(),
            titles.len(),
            failed.join(", ")
        ));
    }
    if problems.is_empty() {
        Ok(())
    } else {
        Err(problems.join("\n"))
    }
}

fn parse_title_id(text: &str) -> Option<u64> {
    let whole = text.len() == 16 && text.bytes().all(|b| b.is_ascii_hexdigit());
    whole.then(|| u64::from_str_radix(text, 16).ok())?
}

pub fn run(args: impl Iterator<Item = String>) -> Result<(), String> {
    let mut args = args.peekable();
    if args
        .peek()
        .is_some_and(|arg| arg == "-h" || arg == "--help")
    {
        println!("{USAGE}");
        return Ok(());
    }
    let command = args.next().ok_or(USAGE)?;
    let mut options = BTreeMap::new();
    let mut ids = Vec::new();
    let mut json = false;
    while let Some(arg) = args.next() {
        match (arg.as_str(), command.as_str()) {
            ("--json", "update") => json = true,
            ("--server", _)
            | ("--otp", "system" | "title" | "update")
            | ("--to", "system" | "title")
            | ("--nand", "update")
            | ("--region" | "--settings" | "--fw", "system") => {
                let value = args.next().filter(|v| !v.is_empty()).ok_or(USAGE)?;
                if options.insert(arg, value).is_some() {
                    return Err(USAGE.into());
                }
            }
            (id, "title" | "newest" | "update") if ids.is_empty() => {
                ids.push(parse_title_id(id).ok_or(USAGE)?);
            }
            _ => return Err(USAGE.into()),
        }
    }
    let server = Server::new(options.get("--server").map_or(SERVER, String::as_str))?;
    if let ("newest", &[id]) = (command.as_str(), &ids[..]) {
        let source = Source {
            server,
            signer: SIGNER,
            common: [0; 16],
            meter: None,
        };
        match source
            .newest(id)
            .map_err(|why| format!("{id:016x}: {why}"))?
        {
            Some((_, metadata)) => println!("{} {}", metadata.version, metadata.size()),
            None => println!("none"),
        }
        return Ok(());
    }
    let otp = Path::new(options.get("--otp").ok_or(USAGE)?);
    let keys = Keys::read(otp).inspect_err(|_| {
        progress(format_args!("keys-rejected"));
    })?;
    let source = Source {
        server,
        signer: SIGNER,
        common: keys.common,
        meter: (command == "update").then(Meter::default),
    };
    if let ("update", &[id]) = (command.as_str(), &ids[..]) {
        let root = match options.get("--nand") {
            Some(path) => PathBuf::from(path),
            None => nand::default_root()?,
        };
        let installed = update(&source, id, &root).map_err(|why| format!("{id:016x}: {why}"))?;
        installed.report(&root, json);
        return Ok(());
    }
    let to = PathBuf::from(options.get("--to").ok_or(USAGE)?);
    match (command.as_str(), &ids[..]) {
        ("system", []) => {
            let region = match options.get("--region") {
                Some(name) => region_digit(name).ok_or(USAGE)?,
                None => region_of(&to).ok_or(
                    "the dump has no Wii U Menu that tells the console's region. Name it with --region jpn, usa or eur",
                )?,
            };
            check_region(&to, region)?;
            let fw = options
                .get("--fw")
                .map_or_else(|| to.join("fw-body.bin"), PathBuf::from);
            if let Some(settings) = options.get("--settings") {
                copy_settings(Path::new(settings), &to, otp, region)?;
            }
            system(&source, &keys, &to, region, &fw)
        }
        ("title", &[id]) => {
            let directory = to.join(format!("{:08x}/{:08x}", id >> 32, id as u32));
            fs::create_dir_all(&to).map_err(error(&to))?;
            let outcome = source
                .title(id, &directory, &to)
                .map_err(|why| format!("{id:016x}: {why}"))?;
            match outcome {
                Outcome::Downloaded(version) => {
                    println!("{}: version {version} downloaded", directory.display());
                }
                Outcome::Current(version) => {
                    println!("{}: version {version} is up to date", directory.display());
                }
            }
            Ok(())
        }
        _ => Err(USAGE.into()),
    }
}

#[cfg(test)]
mod tests;
