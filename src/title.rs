//! Wii U title directories (`code`, `content`) as they sit in a dump of the console's storage:
//! finding the program, its libraries and title ID, and building the directory that stands in
//! for `/vol`.

use crate::rpx::Rpx;
use std::collections::HashMap;
use std::ffi::CString;
use std::fs;
use std::io::{self, BufRead, BufReader};
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::{DirBuilderExt, PermissionsExt};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};

/// Only a directory created by this invocation may be cleaned up on failure.
pub(crate) struct Staging {
    pub path: PathBuf,
    published: bool,
}

impl Staging {
    pub fn new(to: &Path) -> io::Result<Self> {
        static NEXT: AtomicU64 = AtomicU64::new(0);
        let parent = to
            .parent()
            .ok_or_else(|| io::Error::other("missing directory name"))?;
        fs::create_dir_all(parent)?;
        loop {
            let n = NEXT.fetch_add(1, Ordering::Relaxed);
            let path = parent.join(format!(".rpxrecomp-{}-{n}.partial", std::process::id()));
            match fs::DirBuilder::new().mode(0o700).create(&path) {
                Ok(()) => {
                    return Ok(Self {
                        path,
                        published: false,
                    });
                }
                Err(e) if e.kind() == io::ErrorKind::AlreadyExists => continue,
                Err(e) => return Err(e),
            }
        }
    }

    pub fn publish(mut self, to: &Path) -> io::Result<()> {
        fs::rename(&self.path, to)?;
        self.published = true;
        Ok(())
    }

    /// Puts the directory in the place of `to` in one step, so that a complete one is there at any
    /// time. Dropping this removes the replaced one.
    pub fn exchange(&self, to: &Path) -> io::Result<()> {
        rename(&self.path, to, libc::RENAME_EXCHANGE)
    }
}

/// Renames a file, but never over another one.
pub(crate) fn rename_new(from: &Path, to: &Path) -> io::Result<()> {
    rename(from, to, libc::RENAME_NOREPLACE)
}

fn rename(from: &Path, to: &Path, flags: libc::c_uint) -> io::Result<()> {
    let from = CString::new(from.as_os_str().as_bytes())?;
    let to = CString::new(to.as_os_str().as_bytes())?;
    // SAFETY: both paths are strings that end in a null byte and outlive the call.
    let result = unsafe {
        libc::renameat2(
            libc::AT_FDCWD,
            from.as_ptr(),
            libc::AT_FDCWD,
            to.as_ptr(),
            flags,
        )
    };
    if result == 0 {
        Ok(())
    } else {
        Err(io::Error::last_os_error())
    }
}

impl Drop for Staging {
    fn drop(&mut self) {
        if !self.published {
            let _ = fs::remove_dir_all(&self.path);
        }
    }
}

/// Whether `Staging::new` makes this name: a process ID and a counter, written as it writes them.
fn is_staging_name(name: &str) -> bool {
    let numbers = name
        .strip_prefix(".rpxrecomp-")
        .and_then(|rest| rest.strip_suffix(".partial"))
        .and_then(|rest| rest.split_once('-'));
    numbers.is_some_and(|(process, count)| {
        process
            .parse::<u32>()
            .is_ok_and(|n| n.to_string() == process)
            && count.parse::<u64>().is_ok_and(|n| n.to_string() == count)
    })
}

/// Removes the directories that commands stopped in the middle left in `parent`. The caller makes sure
/// that no other command is using it.
pub(crate) fn remove_abandoned(parent: &Path) -> io::Result<()> {
    if !parent.is_dir() {
        return Ok(());
    }
    for entry in fs::read_dir(parent)? {
        let entry = entry?;
        if entry.file_name().to_str().is_some_and(is_staging_name) && entry.file_type()?.is_dir() {
            fs::remove_dir_all(entry.path())?;
        }
    }
    Ok(())
}

/// System libraries recompiled with every title, from the OS title's `code` directory.
const SYSTEM_LIBRARIES: [&str; 3] = ["erreula", "swkbd", "nsyskbd"];
/// Recompile a library when one of the title's modules imports it or names it as `<name>` or
/// `<name>.rpl`. Its IOSU requests still need a host device or a recompiled IOSU process.
const ON_DEMAND_LIBRARIES: [&str; 31] = [
    "proc_ui", "sysapp", "nn_sl", "nn_olv", "zlib125", "nsysuvd", "drmapp", "nn_idbe", "nn_act",
    "nn_acp", "nn_spm", "nn_pdm", "nn_nim", "nn_boss", "nn_fp", "snd_user", "nn_vctl", "nn_uds",
    "nn_aoc", "nn_ec", "nlibnss2", "nn_save", "nn_temp", "nn_nfp", "nfc", "ntag", "nlibcurl",
    "nsysnet", "nsyshid", "nn_cmpt", "snd_core",
];
const OS_TITLE: &str = "sys/title/00050010/1000400a/code";
const SYSTEM_DATA: &str = "sys/title/0005001b";
const SHARED_FONTS: &str = "sys/title/0005001b/10042400/content";

pub struct Title {
    pub name: String,
    pub id: u64,
    pub program: PathBuf,
    /// The title's own libraries, from its `code` directory.
    pub libraries: Vec<PathBuf>,
    pub content: PathBuf,
    /// The installed update's `content`, which replaces the same files of `content`.
    pub update_content: Option<PathBuf>,
}

impl Title {
    pub fn open(dir: &Path) -> Result<Title, String> {
        let code = dir.join("code");
        let mut files = list(&code).map_err(|e| format!("{}: {e}", code.display()))?;
        let update = update_of(dir);
        if let Some(update) = &update {
            let changed = list(&update.join("code"))
                .map_err(|e| format!("{}: {e}", update.join("code").display()))?;
            overlay_files(&mut files, changed);
        }
        let with_extension = |extension: &str| -> Vec<PathBuf> {
            files
                .iter()
                .filter(|path| {
                    path.extension()
                        .is_some_and(|e| e.eq_ignore_ascii_case(extension))
                })
                .cloned()
                .collect()
        };
        let programs = with_extension("rpx");
        let program = match programs.as_slice() {
            [program] => program.clone(),
            _ => {
                let cos = files
                    .iter()
                    .find(|path| file_name_is(path, "cos.xml"))
                    .and_then(|path| fs::read_to_string(path).ok())
                    .unwrap_or_default();
                let name = xml_text(&cos, "argstr")
                    .ok_or_else(|| format!("{}: expected one .rpx or a cos.xml", code.display()))?;
                files
                    .iter()
                    .find(|path| file_name_is(path, name))
                    .cloned()
                    .unwrap_or_else(|| code.join(name))
            }
        };
        let id = id_of(dir)?;
        // The OS title's libraries are the system libraries, which the runtime implements.
        let mut libraries = with_extension("rpl");
        if libraries
            .iter()
            .any(|path| stem(path).eq_ignore_ascii_case("coreinit"))
        {
            libraries.clear();
        }
        Ok(Title {
            name: stem(&program),
            id,
            program,
            libraries,
            content: dir.join("content"),
            update_content: update.map(|update| update.join("content")),
        })
    }
}

/// The title ID from `code/app.xml`, or else from the directory's path.
pub fn id_of(dir: &Path) -> Result<u64, String> {
    let app = fs::read_to_string(dir.join("code/app.xml")).unwrap_or_default();
    xml_text(&app, "title_id")
        .and_then(|text| u64::from_str_radix(text, 16).ok())
        .or_else(|| id_from_path(dir))
        .ok_or_else(|| format!("{}: no app.xml and no title ID in the path", dir.display()))
}

/// The title's version from `code/app.xml`.
pub(crate) fn version_of(dir: &Path) -> Option<u16> {
    let app = fs::read_to_string(dir.join("code/app.xml")).ok()?;
    u16::from_str_radix(xml_text(&app, "title_version")?, 16).ok()
}

/// Why `dir` is no title directory, with what to choose instead, or none when it can be one.
pub(crate) fn not_a_title(dir: &Path) -> Option<&'static str> {
    if dir.is_file() {
        return Some(
            "this is a file. Packed games do not work. Choose a decrypted game folder, with code, \
             content and meta inside",
        );
    }
    let part = |name: &str| dir.join(name).is_dir();
    if (part("code") || part("content")) && id_of(dir).is_ok() {
        return None;
    }
    let encrypted = list(dir).unwrap_or_default().iter().any(|path| {
        file_name_is(path, "title.tik")
            || path
                .extension()
                .is_some_and(|e| e.eq_ignore_ascii_case("app"))
    });
    Some(if encrypted {
        "this game is still encrypted. Choose a decrypted one, with code, content and meta inside"
    } else {
        "this is not a decrypted game folder. Choose the one with code, content and meta inside"
    })
}

/// The installed update of the game in `dir`, `0005000e/<low>` beside the game's `00050000/<low>`.
/// The folder of the games can be a link to another drive, where no updates are.
fn update_of(dir: &Path) -> Option<PathBuf> {
    let beside = |dir: PathBuf| {
        let low = dir.file_name()?;
        let titles = dir.parent()?;
        if !titles.file_name()?.eq_ignore_ascii_case("00050000") {
            return None;
        }
        let update = titles.parent()?.join("0005000e").join(low);
        update.join("code").is_dir().then_some(update)
    };
    std::path::absolute(dir)
        .ok()
        .and_then(beside)
        .or_else(|| beside(fs::canonicalize(dir).ok()?))
}

fn file_name_is(path: &Path, name: &str) -> bool {
    path.file_name()
        .is_some_and(|file| file.eq_ignore_ascii_case(name))
}

/// Replaces the files of `base` that `update` has under the same name and adds the others.
fn overlay_files(base: &mut Vec<PathBuf>, update: Vec<PathBuf>) {
    for path in update {
        let name = path.file_name().unwrap_or_default();
        base.retain(|old| {
            old.file_name()
                .is_none_or(|n| !n.eq_ignore_ascii_case(name))
        });
        base.push(path);
    }
    base.sort();
}

/// The storage root (the directory holding `sys/title`) a title directory sits in.
pub fn storage_of(title: &Path) -> Option<PathBuf> {
    let title = fs::canonicalize(title).ok()?;
    let storage = title.ancestors().nth(4)?;
    storage
        .join("sys/title")
        .is_dir()
        .then(|| storage.to_path_buf())
}

/// The OS title's `code` directory: in the storage, or beside it on the system volume, `system` in
/// the dumps and `slc` in a virtual NAND.
pub fn system_libraries_of(storage: &Path) -> Option<PathBuf> {
    let beside = |volume: &str| {
        storage
            .parent()
            .map(|parent| parent.join(volume).join(&OS_TITLE[4..]))
    };
    [
        Some(storage.join(OS_TITLE)),
        beside("system"),
        beside("slc"),
    ]
    .into_iter()
    .flatten()
    .find(|dir| dir.is_dir())
}

/// The OS libraries that run only as the console's own code: GX2, the GPU driver library it calls,
/// and the OS kernel library.
pub const CONSOLE_LIBRARIES: [&str; 3] = ["gx2", "tcl", "coreinit"];

/// Adds those of the `names` that `dir` has, leaving out those already given. The first module is
/// the program, whatever its name.
pub fn add_libraries(inputs: &mut Vec<PathBuf>, dir: &Path, names: &[&str]) {
    for name in names {
        let path = dir.join(format!("{name}.rpl"));
        if !inputs
            .iter()
            .skip(1)
            .any(|p| stem(p).eq_ignore_ascii_case(name))
            && path.is_file()
        {
            inputs.push(path);
        }
    }
}

/// Whether any of the modules uses GX2.
pub fn uses_graphics(
    inputs: &[PathBuf],
    discovered: &mut HashMap<PathBuf, Rpx>,
) -> Result<bool, String> {
    let mut found = false;
    for input in inputs {
        let mut rpx = Rpx::read(input)?;
        rpx.discover_imports()
            .map_err(|e| format!("{}: {e}", input.display()))?;
        found |= uses(&rpx, "gx2");
        discovered.insert(input.clone(), rpx);
    }
    Ok(found)
}

/// The host cannot stand in for these libraries, so a program that imports one needs the console's.
/// nn_save is one of them: its handles go to coreinit's own filesystem client.
pub fn check_console_libraries(modules: &[(String, Rpx)]) -> Result<(), String> {
    for library in CONSOLE_LIBRARIES.into_iter().chain(["nn_save"]) {
        if modules
            .iter()
            .skip(1)
            .any(|(name, _)| name.eq_ignore_ascii_case(library))
        {
            // Imports bind to a module by name.
            if modules[0].0.eq_ignore_ascii_case(library) {
                return Err(format!(
                    "the program has the name of {library}.rpl, which it needs. Rename it"
                ));
            }
            continue;
        }
        if let Some((name, _)) = modules.iter().find(|(_, rpx)| {
            rpx.imports
                .iter()
                .any(|i| library_name_matches(&i.lib, library))
        }) {
            // --system-libs brings only the console libraries to a program built alone.
            let remedy = if CONSOLE_LIBRARIES.contains(&library) {
                "Name the directory that has it with --system-libs"
            } else {
                "Name the directory that has it with --system-libs, or list it after a program built alone"
            };
            return Err(format!(
                "{name} needs {library}.rpl from the OS title. {remedy}"
            ));
        }
    }
    Ok(())
}

/// The system libraries in `dir` to recompile with the title, leaving out those it brings itself.
pub fn system_libraries(
    dir: &Path,
    title: &Title,
    discovered: &mut HashMap<PathBuf, Rpx>,
) -> Result<Vec<PathBuf>, String> {
    let path = |name: &str| dir.join(format!("{name}.rpl"));
    let wanted = |name: &str| {
        path(name).is_file()
            && !title
                .libraries
                .iter()
                .any(|own| stem(own).eq_ignore_ascii_case(name))
    };
    let mut chosen: Vec<&str> = SYSTEM_LIBRARIES.into_iter().filter(|n| wanted(n)).collect();
    let mut pending: Vec<PathBuf> = chosen.iter().map(|n| path(n)).collect();
    pending.push(title.program.clone());
    pending.extend(title.libraries.iter().cloned());
    while let Some(module) = pending.pop() {
        let mut rpx = Rpx::read(&module)?;
        rpx.discover_imports()
            .map_err(|e| format!("{}: {e}", module.display()))?;
        for name in ON_DEMAND_LIBRARIES {
            if !chosen.contains(&name) && wanted(name) && uses(&rpx, name) {
                chosen.push(name);
                pending.push(path(name));
            }
        }
        discovered.insert(module, rpx);
    }
    Ok(chosen.into_iter().map(path).collect())
}

/// Whether a module imports the library or names it for `OSDynLoad_Acquire`.
fn uses(rpx: &Rpx, library: &str) -> bool {
    if library == "snd_core" {
        return rpx
            .imports
            .iter()
            .any(|i| library_name_matches(&i.lib, library) && i.name.starts_with("DRCVS_"));
    }
    rpx.imports
        .iter()
        .any(|i| library_name_matches(&i.lib, library))
        || rpx
            .sections
            .iter()
            .filter(|section| !section.is_code() && section.kind != crate::rpx::SHT_RELA)
            .any(|section| names(&section.data, library))
}

fn library_name_matches(import: &str, library: &str) -> bool {
    import.eq_ignore_ascii_case(library)
        || import.rsplit_once('.').is_some_and(|(name, ext)| {
            ext.eq_ignore_ascii_case("rpl") && name.eq_ignore_ascii_case(library)
        })
}

/// Whether `data` holds the library's name as a string, the way `OSDynLoad_Acquire` takes it:
/// `<name>.rpl`, or the bare name as a whole string.
fn names(data: &[u8], library: &str) -> bool {
    let name = library.as_bytes();
    data.windows(name.len()).enumerate().any(|(at, window)| {
        let rest = &data[at + name.len()..];
        window.eq_ignore_ascii_case(name)
            && (rest
                .get(..5)
                .is_some_and(|ext| ext.eq_ignore_ascii_case(b".rpl\0"))
                || rest.first() == Some(&0) && (at == 0 || data[at - 1] == 0))
    })
}

/// Copies the title's content and the system data it reads into `vol`, with the empty account
/// directory where FPD creates the first account. An existing `vol` is kept as it is, since the
/// program writes its saves there.
pub fn make_vol(title: &Title, storage: Option<&Path>, vol: &Path) -> io::Result<bool> {
    if vol.exists() {
        return Ok(false);
    }
    let staging = Staging::new(vol)?;
    if title.content.is_dir() {
        refuse_link(&title.content)?;
        copy_title_tree(&title.content, &staging.path.join("content"))?;
    }
    if let Some(update) = title.update_content.as_ref().filter(|path| path.is_dir()) {
        refuse_link(update)?;
        overlay_tree(update, &staging.path.join("content"))?;
    }
    if let Some(storage) = storage {
        let copies = [
            (SYSTEM_DATA, "storage_mlc01/sys/title/0005001b"),
            ("usr", "storage_mlc01/usr"),
            (SHARED_FONTS, "shared_fonts"),
        ];
        for (from, to) in copies {
            let from = storage.join(from);
            if from.is_dir() {
                copy_tree(&from, &staging.path.join(to))?;
            }
        }
    }
    fs::create_dir_all(staging.path.join("storage_mlc01/usr/save/system/act"))?;
    match staging.publish(vol) {
        Ok(()) => Ok(true),
        Err(e)
            if matches!(
                e.kind(),
                io::ErrorKind::AlreadyExists | io::ErrorKind::DirectoryNotEmpty
            ) && vol.is_dir() =>
        {
            Ok(false)
        }
        Err(e) => Err(e),
    }
}

/// Copies a directory tree. On btrfs and XFS the file copies share their data with the originals. It
/// follows links, so it is for the user's own storage, which may keep parts on other drives.
pub(crate) fn copy_tree(from: &Path, to: &Path) -> io::Result<()> {
    fs::create_dir_all(to)?;
    for path in list(from)? {
        let target = to.join(path.file_name().unwrap_or_default());
        if path.is_dir() {
            copy_tree(&path, &target)?;
        } else {
            copy_writable(&path, &target)?;
        }
    }
    Ok(())
}

/// The bytes that `copy_tree` copies from a directory, which need not exist, or that `copy_title_tree` does
/// with `links` refused.
pub(crate) fn tree_size(from: &Path, links: bool) -> io::Result<u64> {
    let mut size = 0;
    if !from.is_dir() {
        return Ok(size);
    }
    for path in list(from)? {
        if !links {
            refuse_link(&path)?;
        }
        size += if path.is_dir() {
            tree_size(&path, links)?
        } else {
            fs::metadata(&path)?.len()
        };
    }
    Ok(size)
}

/// Refuses a copy of `needed` bytes that cannot fit in `directory`.
pub fn require_space(directory: &Path, needed: u64) -> Result<(), String> {
    match free_space(directory) {
        Some(free) if free < needed => Err(format!(
            "{}: there is not enough free space on this disk. The copy needs {:.1} GB and {:.1} GB is free",
            directory.display(),
            // Rounded apart, so that the two never read the same.
            (needed as f64 / 1e8).ceil() / 10.0,
            (free as f64 / 1e8).floor() / 10.0
        )),
        _ => Ok(()),
    }
}

/// The free space on a file system where a copy takes its full size. Others can compress it or share its
/// blocks with the source, so there only the copy itself can tell.
#[cfg(target_os = "linux")]
fn free_space(directory: &Path) -> Option<u64> {
    use std::os::unix::ffi::OsStrExt;
    const EXT4: u32 = 0xEF53;
    const TMPFS: u32 = 0x0102_1994;
    let path = std::ffi::CString::new(directory.as_os_str().as_bytes()).ok()?;
    let mut system = std::mem::MaybeUninit::<libc::statfs>::uninit();
    if unsafe { libc::statfs(path.as_ptr(), system.as_mut_ptr()) } != 0 {
        return None;
    }
    let system = unsafe { system.assume_init() };
    matches!(system.f_type as u32, EXT4 | TMPFS)
        .then(|| system.f_bavail as u64 * system.f_bsize as u64)
}

#[cfg(not(target_os = "linux"))]
fn free_space(_: &Path) -> Option<u64> {
    None
}

/// `copy_tree` for a title, which can come from anyone.
pub(crate) fn copy_title_tree(from: &Path, to: &Path) -> io::Result<()> {
    fs::create_dir_all(to)?;
    for path in list(from)? {
        if crate::interrupted() {
            return Err(io::Error::other("canceled"));
        }
        refuse_link(&path)?;
        let target = to.join(path.file_name().unwrap_or_default());
        if path.is_dir() {
            copy_title_tree(&path, &target)?;
        } else {
            copy_writable(&path, &target)?;
        }
    }
    Ok(())
}

/// A link in a title would copy a file of the user's to where the title reads it.
fn refuse_link(path: &Path) -> io::Result<()> {
    if path.is_symlink() {
        return Err(io::Error::other(format!(
            "{}: this game folder holds a link. Put the file or folder itself in its place",
            path.display()
        )));
    }
    Ok(())
}

/// A copy keeps the permissions of its original, and a dump can be read-only.
fn copy_writable(from: &Path, to: &Path) -> io::Result<()> {
    fs::copy(from, to)?;
    let mut permissions = fs::metadata(to)?.permissions();
    if permissions.mode() & 0o200 == 0 {
        permissions.set_mode(permissions.mode() | 0o200);
        fs::set_permissions(to, permissions)?;
    }
    Ok(())
}

/// Whether both directories hold the same files with the same contents.
pub(crate) fn same_tree(a: &Path, b: &Path) -> io::Result<bool> {
    let (ours, theirs) = (list(a)?, list(b)?);
    if ours.len() != theirs.len() {
        return Ok(false);
    }
    for (ours, theirs) in ours.iter().zip(&theirs) {
        let same = ours.file_name() == theirs.file_name()
            && match (ours.is_dir(), theirs.is_dir()) {
                (true, true) => same_tree(ours, theirs)?,
                (false, false) => same_file(ours, theirs)?,
                _ => false,
            };
        if !same {
            return Ok(false);
        }
    }
    Ok(true)
}

pub(crate) fn same_file(a: &Path, b: &Path) -> io::Result<bool> {
    let (a, b) = (fs::File::open(a)?, fs::File::open(b)?);
    if a.metadata()?.len() != b.metadata()?.len() {
        return Ok(false);
    }
    let mut a = BufReader::with_capacity(1 << 20, a);
    let mut b = BufReader::with_capacity(1 << 20, b);
    loop {
        let (ours, theirs) = (a.fill_buf()?, b.fill_buf()?);
        let size = ours.len().min(theirs.len());
        if size == 0 {
            return Ok(ours.len() == theirs.len());
        }
        if ours[..size] != theirs[..size] {
            return Ok(false);
        }
        a.consume(size);
        b.consume(size);
    }
}

/// Copies `from` over `to`, replacing a file or merging a directory that has the same name in any
/// letter case.
fn overlay_tree(from: &Path, to: &Path) -> io::Result<()> {
    fs::create_dir_all(to)?;
    let existing = list(to)?;
    for path in list(from)? {
        refuse_link(&path)?;
        let name = path.file_name().unwrap_or_default();
        let target = existing
            .iter()
            .find(|old| file_name_is(old, &name.to_string_lossy()))
            .cloned()
            .unwrap_or_else(|| to.join(name));
        if path.is_dir() {
            if target.is_file() {
                fs::remove_file(&target)?;
            }
            overlay_tree(&path, &target)?;
        } else {
            if target.is_dir() {
                fs::remove_dir_all(&target)?;
            } else if target.exists() {
                fs::remove_file(&target)?;
            }
            copy_writable(&path, &target)?;
        }
    }
    Ok(())
}

pub(crate) fn list(dir: &Path) -> io::Result<Vec<PathBuf>> {
    let mut paths = fs::read_dir(dir)?
        .map(|entry| entry.map(|e| e.path()))
        .collect::<io::Result<Vec<_>>>()?;
    paths.sort();
    Ok(paths)
}

pub fn stem(path: &Path) -> String {
    path.file_stem()
        .unwrap_or_default()
        .to_string_lossy()
        .into_owned()
}

/// The text of the first `<tag ...>text</tag>` element.
fn xml_text<'a>(xml: &'a str, tag: &str) -> Option<&'a str> {
    let start = xml.find(&format!("<{tag}"))?;
    let text = &xml[start..];
    let text = &text[text.find('>')? + 1..];
    Some(text[..text.find('<')?].trim())
}

/// The title ID from a path ending in `<high>/<low>`, as in `sys/title/00050010/10047100`.
fn id_from_path(dir: &Path) -> Option<u64> {
    let dir = fs::canonicalize(dir).ok()?;
    let mut parts = dir
        .iter()
        .rev()
        .map(|part| part.to_str().unwrap_or_default());
    let (low, high) = (parts.next()?, parts.next()?);
    let half = |text: &str| {
        (text.len() == 8)
            .then(|| u32::from_str_radix(text, 16).ok())
            .flatten()
    };
    Some((half(high)? as u64) << 32 | half(low)? as u64)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    #[cfg(target_os = "linux")]
    fn a_copy_that_cannot_fit_is_refused() {
        // Always a tmpfs on Linux.
        let directory = Path::new("/dev/shm");
        assert!(require_space(directory, 0).is_ok());
        let error = require_space(directory, u64::MAX).unwrap_err();
        assert!(error.contains("not enough free space"), "{error}");
        assert!(require_space(&directory.join("no such directory"), u64::MAX).is_ok());
    }

    #[test]
    fn only_directories_named_like_staging_are_abandoned() {
        let scratch = Staging::new(&std::env::temp_dir().join("abandoned")).unwrap();
        let parent = scratch.path.join("titles");
        let outside = scratch.path.join("outside");
        fs::create_dir_all(&outside).unwrap();
        fs::write(outside.join("file"), "keep").unwrap();
        let staging = Staging::new(&parent.join("title")).unwrap();
        let abandoned = staging.path.clone();
        std::mem::forget(staging);
        fs::create_dir(parent.join(".rpxrecomp-4294967295-18446744073709551615.partial")).unwrap();
        let mut kept = vec![
            ".rpxrecomp-.partial",
            ".rpxrecomp-1.partial",
            ".rpxrecomp--.partial",
            ".rpxrecomp-1-.partial",
            ".rpxrecomp--1.partial",
            ".rpxrecomp-1-2-3.partial",
            ".rpxrecomp-1-2.partial.partial",
            ".rpxrecomp-+1-2.partial",
            ".rpxrecomp-01-2.partial",
            ".rpxrecomp-1-02.partial",
            ".rpxrecomp-4294967296-0.partial",
            ".rpxrecomp-1-2.partial-old",
            ".rpxrecomp-my-notes.partial",
            ".rpxrecomp-\u{661}-2.partial",
            "x.rpxrecomp-1-2.partial",
        ];
        for name in &kept {
            fs::create_dir(parent.join(name)).unwrap();
            fs::write(parent.join(name).join("file"), "keep").unwrap();
        }
        fs::write(parent.join(".rpxrecomp-5-5.partial"), "a file").unwrap();
        std::os::unix::fs::symlink(&outside, parent.join(".rpxrecomp-6-6.partial")).unwrap();
        kept.extend([".rpxrecomp-5-5.partial", ".rpxrecomp-6-6.partial"]);
        kept.sort_unstable();

        remove_abandoned(&parent).unwrap();
        assert!(!abandoned.exists());
        let mut left: Vec<_> = fs::read_dir(&parent)
            .unwrap()
            .map(|entry| entry.unwrap().file_name().into_string().unwrap())
            .collect();
        left.sort_unstable();
        assert_eq!(left, kept);
        assert_eq!(fs::read_to_string(outside.join("file")).unwrap(), "keep");
    }

    #[test]
    fn matches_imports_with_rpl_suffix() {
        assert!(library_name_matches("nfc.rpl", "nfc"));
        assert!(library_name_matches("NTAG.RPL", "ntag"));
        assert!(!library_name_matches("nfc.extra.rpl", "nfc"));
    }

    #[test]
    fn recompile_nlibnss2_only_for_titles_that_use_it() {
        use crate::rpx::tests::{module_with_exports, module_with_import};
        let scratch = Staging::new(&std::env::temp_dir().join("system-app")).unwrap();
        let app = scratch.path.join("00050010/10062100");
        fs::create_dir_all(app.join("code")).unwrap();
        let program = app.join("code/app.rpx");
        let library = scratch.path.join("nlibnss2.rpl");
        fs::write(&library, module_with_exports(&[])).unwrap();
        for import in ["other", "nlibnss2"] {
            fs::write(&program, module_with_import(import)).unwrap();
            let title = Title::open(&app).unwrap();
            let mut modules = HashMap::new();
            let chosen = system_libraries(&scratch.path, &title, &mut modules).unwrap();
            assert_eq!(modules[&program].imports[0].lib, import);
            assert_eq!(chosen.contains(&library), import == "nlibnss2");
        }
    }

    #[test]
    fn console_libraries_are_added_once_and_required_by_their_importers() {
        use crate::rpx::tests::module_with_import;
        let scratch = Staging::new(&std::env::temp_dir().join("libraries")).unwrap();
        let dir = &scratch.path;
        let program = dir.join("title.rpx");
        let own = dir.join("local/GX2.rpl");
        for (path, import) in [
            (&program, "gx2"),
            (&own, "tcl"),
            (&dir.join("other.rpx"), "vpad"),
        ] {
            fs::create_dir_all(path.parent().unwrap()).unwrap();
            fs::write(path, module_with_import(import)).unwrap();
        }
        assert!(uses_graphics(std::slice::from_ref(&program), &mut HashMap::new()).unwrap());
        assert!(!uses_graphics(&[dir.join("other.rpx")], &mut HashMap::new()).unwrap());

        let missing = |inputs: &[PathBuf]| {
            let modules: Vec<_> = inputs
                .iter()
                .map(|path| {
                    let mut rpx = Rpx::read(path).unwrap();
                    rpx.discover_imports().unwrap();
                    (stem(path), rpx)
                })
                .collect();
            check_console_libraries(&modules).err()
        };
        let mut inputs = vec![program];
        assert!(missing(&inputs).unwrap().contains("title needs gx2.rpl"));
        inputs.push(own);
        add_libraries(&mut inputs, dir, &CONSOLE_LIBRARIES);
        assert_eq!(inputs.len(), 2);
        assert!(missing(&inputs).unwrap().contains("GX2 needs tcl.rpl"));
        fs::write(dir.join("tcl.rpl"), module_with_import("vpad")).unwrap();
        add_libraries(&mut inputs, dir, &CONSOLE_LIBRARIES);
        add_libraries(&mut inputs, dir, &CONSOLE_LIBRARIES);
        assert_eq!(inputs[2..], [dir.join("tcl.rpl")]);
        assert_eq!(missing(&inputs), None);

        // The program is not the library, whatever its name.
        let mut inputs = vec![dir.join("gx2.rpx")];
        fs::write(&inputs[0], module_with_import("gx2")).unwrap();
        assert!(missing(&inputs).unwrap().contains("gx2 needs gx2.rpl"));
        fs::write(dir.join("gx2.rpl"), module_with_import("tcl")).unwrap();
        add_libraries(&mut inputs, dir, &CONSOLE_LIBRARIES);
        assert_eq!(inputs.len(), 3);
        assert!(missing(&inputs).unwrap().contains("Rename it"));

        for (library, remedy) in [
            ("coreinit", "--system-libs"),
            ("nn_save", "after a program built alone"),
        ] {
            fs::write(dir.join("other.rpx"), module_with_import(library)).unwrap();
            let error = missing(&[dir.join("other.rpx")]).unwrap();
            assert!(
                error.starts_with(&format!("other needs {library}.rpl")),
                "{error}"
            );
            assert!(error.ends_with(remedy), "{error}");
        }
    }

    #[test]
    fn finds_library_names_with_and_without_the_extension() {
        assert!(names(b"\0NN_ACT.rpl\0", "nn_act"));
        assert!(names(b"nn_act\0", "nn_act"));
        assert!(names(b"x\0nn_act\0", "nn_act"));
        assert!(!names(b"\0nn_act2\0", "nn_act"));
        assert!(!names(b"\0my_nn_act\0", "nn_act"));
        assert!(!names(b"\0nn_act", "nn_act"));
    }

    #[test]
    fn reads_element_text() {
        let xml = r#"<app><title_id type="hexBinary" length="8">0005001010047100</title_id></app>"#;
        assert_eq!(xml_text(xml, "title_id"), Some("0005001010047100"));
        assert_eq!(xml_text(xml, "argstr"), None);
    }

    fn write(path: &Path, text: &str) {
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(path, text).unwrap();
    }

    #[test]
    fn an_installed_update_replaces_code_and_overlays_content() {
        let scratch = std::env::temp_dir().join(format!("rpxrecomp-update-{}", std::process::id()));
        let _ = fs::remove_dir_all(&scratch);
        let game = scratch.join("usr/title/00050000/10176900");
        let update = scratch.join("usr/title/0005000e/10176900");
        write(&game.join("code/game.rpx"), "old");
        write(&game.join("code/Lib.rpl"), "old");
        write(&game.join("content/a.bin"), "old");
        write(&game.join("content/Dir/b.bin"), "old");
        write(&game.join("content/keep.bin"), "old");
        write(&update.join("code/GAME.RPX"), "new");
        write(&update.join("content/A.BIN"), "new");
        write(&update.join("content/dir/b.bin"), "new");
        write(&update.join("content/dir/c.bin"), "new");

        let title = Title::open(&game).unwrap();
        assert_eq!(fs::read_to_string(&title.program).unwrap(), "new");
        assert_eq!(title.libraries.len(), 1);
        assert_eq!(title.id, 0x0005000010176900);

        // Also with the games on another drive.
        write(
            &game.join("code/app.xml"),
            "<app><title_id>0005000010176900</title_id></app>",
        );
        let games = scratch.join("usr/title/00050000");
        fs::rename(&games, scratch.join("games")).unwrap();
        std::os::unix::fs::symlink(scratch.join("games"), &games).unwrap();
        let moved = Title::open(&game).unwrap();
        assert_eq!(fs::read_to_string(&moved.program).unwrap(), "new");

        let vol = scratch.join("vol");
        make_vol(&title, None, &vol).unwrap();
        let read = |name: &str| fs::read_to_string(vol.join("content").join(name)).unwrap();
        assert_eq!(read("a.bin"), "new");
        assert_eq!(read("Dir/b.bin"), "new");
        assert_eq!(read("Dir/c.bin"), "new");
        assert_eq!(read("keep.bin"), "old");
        assert_eq!(list(&vol.join("content")).unwrap().len(), 3);
        fs::remove_dir_all(&scratch).unwrap();
    }

    #[test]
    fn a_link_in_a_title_is_not_copied() {
        use std::os::unix::fs::symlink;
        let scratch = Staging::new(&std::env::temp_dir().join("links")).unwrap();
        let private = scratch.path.join("private");
        write(&private.join("key"), "secret");
        let title = |dir: &Path| Title {
            name: "app".into(),
            id: 0x0005000010176900,
            program: dir.join("game/code/app.rpx"),
            libraries: Vec::new(),
            content: dir.join("game/content"),
            update_content: Some(dir.join("update/content")),
        };
        for (n, (link, target)) in [
            ("game/content/key", "private/key"),
            ("game/content/dir/private", "private"),
            ("game/content", "private"),
            ("update/content/key", "private/key"),
            ("update/content/private", "private"),
            ("update/content", "private"),
        ]
        .into_iter()
        .enumerate()
        {
            let dir = scratch.path.join(n.to_string());
            for part in ["game", "update"] {
                if !link.ends_with(&format!("{part}/content")) {
                    write(&dir.join(part).join("content/dir/file"), "data");
                }
            }
            fs::create_dir_all(dir.join(link).parent().unwrap()).unwrap();
            symlink(scratch.path.join(target), dir.join(link)).unwrap();
            let vol = dir.join("vol");
            let error = make_vol(&title(&dir), None, &vol).unwrap_err().to_string();
            assert!(error.contains(link), "{error}");
            assert!(!vol.exists());
        }
        // The title itself can be reached by a link.
        let dir = scratch.path.join("whole");
        write(&dir.join("game/content/file"), "data");
        symlink(&dir, scratch.path.join("by link")).unwrap();
        let vol = scratch.path.join("vol");
        make_vol(&title(&scratch.path.join("by link")), None, &vol).unwrap();
        assert_eq!(
            fs::read_to_string(vol.join("content/file")).unwrap(),
            "data"
        );
    }

    #[test]
    fn vol_has_the_account_directory() {
        let scratch = std::env::temp_dir().join(format!("rpxrecomp-title-{}", std::process::id()));
        let _ = fs::remove_dir_all(&scratch);
        let title = Title {
            name: "app".into(),
            id: 0x0005001010047100,
            program: scratch.join("code/app.rpx"),
            libraries: Vec::new(),
            content: scratch.join("content"),
            update_content: None,
        };
        let vol = scratch.join("vol");
        fs::create_dir_all(scratch.join("vol.partial")).unwrap();
        fs::write(scratch.join("vol.partial/sentinel"), "keep").unwrap();
        std::thread::scope(|scope| {
            let first = scope.spawn(|| make_vol(&title, None, &vol).unwrap());
            let second = make_vol(&title, None, &vol).unwrap();
            assert_ne!(first.join().unwrap(), second);
        });
        assert_eq!(
            fs::read_to_string(scratch.join("vol.partial/sentinel")).unwrap(),
            "keep"
        );
        let act = vol.join("storage_mlc01/usr/save/system/act");
        let entries = fs::read_dir(&act).map(|entries| entries.count());
        fs::remove_dir_all(&scratch).unwrap();
        assert_eq!(entries.unwrap(), 0);
    }
}
