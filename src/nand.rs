//! The virtual NAND on disk (the tree `runtime/nand.cpp` serves): creating it from console dumps,
//! carrying saves over from the per-bundle `vol` directories, and checking it.
//!
//! ```text
//! <nand>/
//!   nand.json   layout version, the dump it came from, a sha256 of every seeded file, migrations
//!   mlc/        /vol/storage_mlc01
//!   slc/        /vol/storage_slc01: config (system.xml, rtc.xml, ...), proc/prefs (the UC files)
//!               and title (the OS title)
//!   slccmpt/    /vol/compat_slc: the vWii's SLC, empty until MCP prepares it
//! ```

use crate::title;
use std::collections::BTreeMap;
use std::fmt::Write as _;
use std::fs::{self, File, TryLockError};
use std::io;
use std::os::unix::fs::DirBuilderExt;
use std::path::{Path, PathBuf};

mod install;
pub(crate) use install::install_locked;
pub use install::{InstallAction, Installation, install_title};
mod saves;
pub(crate) mod signature;
pub(crate) mod tickets;

pub const USAGE: &str = "usage: rpxrecomp nand init --from <dumps> [<nand>]
       rpxrecomp nand install <title-dir> [<nand>] [--json]
       rpxrecomp nand tickets <dump> [<nand>]
       rpxrecomp nand migrate <bundles-dir> [<nand>]
       rpxrecomp nand verify [<nand>]
       rpxrecomp nand upgrade [--from <dumps>] [<nand>]
       rpxrecomp nand backups <backups-dir> <title-id>
       rpxrecomp nand restore-save <backup.tar.gz> <title-id> <new-backup.tar.gz> [<nand>]
<nand> defaults to ${XDG_DATA_HOME:-$HOME/.local/share}/rpxrecomp/nand";

/// Layout 1 kept the OS title on the MLC and had no `slccmpt`.
const LAYOUT: u64 = 2;
const MANIFEST: &str = "nand.json";
const LOCK: &str = ".lock";
/// The name of a single file in its staging directory.
const STAGED: &str = "file";
const CONFLICTS: &str = "migrated-conflicts";

/// What the console creates when it formats its volumes (MCP), then the system data under `usr/save`.
const MLC_DIRECTORIES: [&str; 21] = [
    "sys",
    "usr",
    "sys/title",
    "sys/config",
    "sys/import",
    "sys/update",
    "usr/title",
    "usr/import",
    "usr/save",
    "usr/boss",
    "usr/nsec",
    "usr/packages",
    "usr/save/system",
    "usr/save/system/acp",
    "usr/save/system/act",
    "usr/save/system/boss",
    "usr/save/system/fpd",
    "usr/save/system/nim",
    "usr/save/system/pdm",
    "usr/save/system/no_delete/group",
    "usr/save/system/no_delete/pairing",
];
/// Where the Mii database is. A console has one before any game runs, and without this folder games that use
/// Miis stop as they start. The runtime gives every program the title IDs of the USA region
/// (`runtime/hle_misc.cpp`), so this is that region's Mii Maker for a dump of any region. The runtime adds
/// what is missing, with an empty database, when a program starts (`runtime/nand.cpp`).
const MII_DATABASE: &str = "mlc/usr/save/00050010/1004a100/user/common/db";
/// The sha256 of an empty Mii database's files, `FFL_HDB.dat` and the two `FFL_ODB`, as the runtime and games
/// write them.
const EMPTY_MII_FILES: [&str; 2] = [
    "a1a76d41336671a0e3944dd0d2028d15d5dc5cc05203a357cca84fd9d60d0d5f",
    "f1a72a46454e7ed644364c8ad2af6befef9dddb3106812bcf6f9f67599ffc4ce",
];
const SLC_DIRECTORIES: [&str; 11] = [
    "logs",
    "rights/ticket",
    "title",
    "import",
    "security",
    "proc",
    "proc/acp",
    "proc/prefs",
    "proc/usb",
    "tmp",
    "config",
];

/// Where the user's NAND lives unless a command names another.
pub fn default_root() -> Result<PathBuf, String> {
    let directory = |name: &str| std::env::var_os(name).map(PathBuf::from);
    root_in(directory("XDG_DATA_HOME"), directory("HOME"))
}

fn root_in(data: Option<PathBuf>, home: Option<PathBuf>) -> Result<PathBuf, String> {
    let absolute = |path: &PathBuf| path.is_absolute();
    let data = data
        .filter(absolute)
        .or_else(|| home.filter(absolute).map(|home| home.join(".local/share")))
        .ok_or("neither XDG_DATA_HOME nor HOME is an absolute path; name the console storage directory")?;
    Ok(data.join("rpxrecomp/nand"))
}

pub fn run(args: Vec<String>) -> Result<(), String> {
    let mut args = args.into_iter();
    let command = args.next().ok_or(USAGE)?;
    let mut json = false;
    let mut from = None;
    let mut paths = Vec::new();
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--json" if command == "install" && !json => json = true,
            "--from" if command == "init" || command == "upgrade" => {
                from = Some(PathBuf::from(args.next().ok_or(USAGE)?));
            }
            _ if !arg.starts_with('-') => paths.push(PathBuf::from(arg)),
            _ => return Err(USAGE.into()),
        }
    }
    let root = |index: usize| match paths.get(index) {
        Some(path) => Ok(path.clone()),
        None => default_root(),
    };
    match (command.as_str(), paths.len()) {
        ("init", 0 | 1) => init(&from.ok_or(USAGE)?, &root(0)?),
        ("install", 1 | 2) => {
            let root = root(1)?;
            install_title(&paths[0], &root)?.report(&root, json);
            Ok(())
        }
        ("tickets", 1 | 2) => {
            let root = root(1)?;
            let games = tickets::add_tickets(&paths[0], &root)?;
            if std::env::var_os("RPX_PROGRESS").is_some() {
                println!("rpx-progress: tickets {games}");
            }
            let s = if games == 1 { "" } else { "s" };
            println!("{}: added tickets for {games} game{s}", root.display());
            Ok(())
        }
        ("migrate", 1 | 2) => migrate(&paths[0], &root(1)?),
        ("verify", 0 | 1) => verify(&root(0)?),
        ("upgrade", 0 | 1) => upgrade(&root(0)?, from.as_deref()),
        ("backups", 2) => saves::backups(&paths[0], &paths[1].to_string_lossy()),
        ("restore-save", 3 | 4) => {
            let id = paths[1].to_string_lossy();
            saves::restore(&paths[0], &id, &paths[2], &root(3)?)
        }
        _ => Err(USAGE.into()),
    }
}

/// What `nand.json` records.
#[derive(Debug, Default, PartialEq)]
struct Manifest {
    /// The dumps directory the seed came from.
    from: String,
    /// Each file the seed holds, relative to the NAND, with its sha256.
    files: BTreeMap<String, String>,
    /// Files taken from a bundle's `vol`, by path in the NAND.
    migrated: BTreeMap<String, Migrated>,
    /// Bundle files that differ from the live one, by path in `migrated-conflicts`, with their sha256.
    conflicts: BTreeMap<String, String>,
}

#[derive(Debug, PartialEq)]
struct Migrated {
    bundle: String,
    sha256: String,
}

impl Manifest {
    fn to_json(&self) -> json::Value {
        use json::Value::{Number, Object, String as Text};
        let text = |value: &str| Text(value.to_string());
        let map = |entries: &BTreeMap<String, String>| {
            Object(entries.iter().map(|(k, v)| (k.clone(), text(v))).collect())
        };
        let migrated = self.migrated.iter().map(|(path, entry)| {
            let fields = [("bundle", &entry.bundle), ("sha256", &entry.sha256)];
            let fields = fields.map(|(name, value)| (name.to_string(), text(value)));
            (path.clone(), Object(fields.into_iter().collect()))
        });
        Object(BTreeMap::from([
            ("layout".into(), Number(LAYOUT)),
            (
                "seed".into(),
                Object(BTreeMap::from([
                    ("from".into(), text(&self.from)),
                    ("files".into(), map(&self.files)),
                ])),
            ),
            ("migrated".into(), Object(migrated.collect())),
            ("conflicts".into(), map(&self.conflicts)),
        ]))
    }

    fn from_json(value: &json::Value, expected: u64) -> Result<Manifest, String> {
        let layout = value.field("layout")?.number()?;
        if layout != expected {
            let upgrade = if layout < LAYOUT {
                "; `rpxrecomp nand upgrade` brings it up to date"
            } else {
                ""
            };
            return Err(format!(
                "layout {layout} is not supported (this tool writes {LAYOUT}){upgrade}"
            ));
        }
        let strings = |value: &json::Value| -> Result<BTreeMap<String, String>, String> {
            value
                .object()?
                .iter()
                .map(|(key, entry)| Ok((key.clone(), entry.string()?.to_string())))
                .collect()
        };
        let seed = value.field("seed")?;
        let migrated = value
            .field("migrated")?
            .object()?
            .iter()
            .map(|(path, entry)| {
                let migrated = Migrated {
                    bundle: entry.field("bundle")?.string()?.to_string(),
                    sha256: entry.field("sha256")?.string()?.to_string(),
                };
                Ok((path.clone(), migrated))
            })
            .collect::<Result<_, String>>()?;
        Ok(Manifest {
            from: seed.field("from")?.string()?.to_string(),
            files: strings(seed.field("files")?)?,
            migrated,
            conflicts: strings(value.field("conflicts")?)?,
        })
    }

    fn load(root: &Path) -> Result<Manifest, String> {
        Manifest::load_layout(root, LAYOUT)
    }

    fn load_layout(root: &Path, layout: u64) -> Result<Manifest, String> {
        let path = root.join(MANIFEST);
        let text = fs::read_to_string(&path).map_err(|e| format!("{}: {e}", path.display()))?;
        let value = json::parse(&text).map_err(|e| format!("{}: {e}", path.display()))?;
        Manifest::from_json(&value, layout).map_err(|e| format!("{}: {e}", path.display()))
    }

    /// Replaces the file in one step.
    fn save(&self, root: &Path) -> Result<(), String> {
        self.stage(root)?.publish()
    }

    /// Writes the file out beside its place, so that publishing it needs no more space.
    fn stage(&self, root: &Path) -> Result<StagedManifest, String> {
        let mut text = String::new();
        self.to_json().write(&mut text, 0);
        text.push('\n');
        let path = root.join(MANIFEST);
        let write = |file: &mut File| std::io::Write::write_all(file, text.as_bytes());
        title::Staging::new(&path)
            .and_then(|staging| {
                write_staged(&staging, write)?;
                Ok(staging)
            })
            .map(|staging| StagedManifest {
                staging,
                path: path.clone(),
            })
            .map_err(|e| format!("{}: {e}", path.display()))
    }
}

struct StagedManifest {
    staging: title::Staging,
    path: PathBuf,
}

impl StagedManifest {
    fn publish(&self) -> Result<(), String> {
        self.rename()?;
        self.sync()
    }

    fn rename(&self) -> Result<(), String> {
        fs::rename(self.staging.path.join(STAGED), &self.path)
            .map_err(|e| format!("{}: {e}", self.path.display()))
    }

    fn sync(&self) -> Result<(), String> {
        sync_dir(self.path.parent().unwrap_or(Path::new(".")))
            .map_err(|e| format!("{}: {e}", self.path.display()))
    }
}

/// The lock on a tree, released when dropped.
pub(crate) struct Lock(File);

impl Drop for Lock {
    /// A child forked meanwhile shares the open file until it execs, and closing this one alone
    /// would leave the tree locked for that long.
    fn drop(&mut self) {
        let _ = self.0.unlock();
    }
}

/// Takes the lock the runtime takes, so no program runs on the tree meanwhile.
pub(crate) fn lock(root: &Path) -> Result<Lock, String> {
    let path = root.join(LOCK);
    let file = File::options()
        .create(true)
        .write(true)
        .truncate(false)
        .open(&path)
        .map_err(|e| format!("{}: {e}", path.display()))?;
    file.try_lock().map_err(|e| lock_failure(root, &e))?;
    Ok(Lock(file))
}

/// Cafe shows only what follows the last colon and space, so that part is a sentence of its own.
fn lock_failure(root: &Path, error: &TryLockError) -> String {
    let root = root.display();
    match error {
        TryLockError::WouldBlock => format!("{root}: the storage is in use by another process"),
        TryLockError::Error(e) => {
            format!("{root}: the storage cannot be locked because of the error \"{e}\"")
        }
    }
}

fn relative(root: &Path, path: &Path) -> Result<String, String> {
    let relative = path.strip_prefix(root).map_err(|e| e.to_string())?;
    relative
        .to_str()
        .map(str::to_string)
        .ok_or_else(|| format!("{}: not valid UTF-8", path.display()))
}

/// Every regular file under `dir`, in path order.
pub(crate) fn files_under(dir: &Path) -> io::Result<Vec<PathBuf>> {
    let mut files = Vec::new();
    for path in title::list(dir)? {
        if path.is_dir() {
            files.extend(files_under(&path)?);
        } else {
            files.push(path);
        }
    }
    Ok(files)
}

fn create_dir(path: &Path) -> io::Result<()> {
    fs::DirBuilder::new()
        .recursive(true)
        .mode(0o700)
        .create(path)
}

/// Why programs cannot create the Mii database, with what to do about it. Names match in any letter case, as
/// for programs.
fn mii_database_problem(root: &Path) -> Option<&'static str> {
    let mut path = root.to_owned();
    for name in Path::new(MII_DATABASE) {
        let next = path.join(name);
        path = if next.symlink_metadata().is_ok() {
            next
        } else {
            let entries = title::list(&path).unwrap_or_default();
            let same = |entry: &PathBuf| {
                entry
                    .file_name()
                    .is_some_and(|file| file.eq_ignore_ascii_case(name))
            };
            match entries.into_iter().find(same) {
                Some(entry) => entry,
                None => return Some("the folder for Miis is missing. Start any game to add it"),
            }
        };
        if !path.is_dir() {
            return Some(
                "a file is in the way of the folder for Miis. Move it, then start any game",
            );
        }
    }
    None
}

/// Creates the directory and its missing parents, with their entries on disk.
fn create_dir_durably(path: &Path) -> io::Result<()> {
    let created = path
        .ancestors()
        .position(|ancestor| ancestor.is_dir())
        .unwrap_or(0);
    create_dir(path)?;
    path.ancestors()
        .skip(1)
        .take(created)
        .try_for_each(sync_dir)
}

fn sync_dir(path: &Path) -> io::Result<()> {
    File::open(path)?.sync_all()
}

/// Sync the complete file before publishing it and its directory entry.
fn stage_file(to: &Path, write: impl FnOnce(&mut File) -> io::Result<()>) -> io::Result<()> {
    let staging = title::Staging::new(to)?;
    publish_file(&staging, to, write)
}

fn publish_file(
    staging: &title::Staging,
    to: &Path,
    write: impl FnOnce(&mut File) -> io::Result<()>,
) -> io::Result<()> {
    let parent = to.parent().unwrap_or(Path::new("."));
    create_dir_durably(parent)?;
    write_staged(staging, write)?;
    fs::rename(staging.path.join(STAGED), to)?;
    sync_dir(parent)
}

fn write_staged(
    staging: &title::Staging,
    write: impl FnOnce(&mut File) -> io::Result<()>,
) -> io::Result<()> {
    let mut file = File::create_new(staging.path.join(STAGED))?;
    write(&mut file)?;
    file.sync_all()
}

fn copy_file(staging: &title::Staging, from: &Path, to: &Path) -> io::Result<()> {
    publish_file(staging, to, |file| {
        io::copy(&mut File::open(from)?, file)?;
        Ok(())
    })
}

fn is_empty_dir(path: &Path) -> bool {
    fs::read_dir(path).is_ok_and(|mut entries| entries.next().is_none())
}

/// A file or the entry in a directory that a guest cannot change: the installed titles.
fn read_only(path: &str) -> bool {
    ["mlc/sys/title/", "mlc/usr/title/", "slc/title/"]
        .iter()
        .any(|titles| path.starts_with(titles))
}

/// Creates the NAND at `root` from the console copies in `from`: `storage_mlc01` (the MLC),
/// `system/title` (the OS title), `system/config` and `system/proc/prefs` (the SLC's settings) and
/// `system/rights` (the ES ticket store MCP checks before it launches a title).
fn init(from: &Path, root: &Path) -> Result<(), String> {
    let storage = from.join("storage_mlc01");
    if !storage.join("sys/title").is_dir() {
        return Err(format!("{}: no sys/title", storage.display()));
    }
    if root.join(MANIFEST).exists() {
        return Err(format!("{}: already console storage", root.display()));
    }
    if root.exists() && !is_empty_dir(root) {
        return Err(format!("{}: not an empty directory", root.display()));
    }
    root.file_name()
        .ok_or("the console storage needs a directory name")?;
    let temp = title::Staging::new(root).map_err(error(root))?;
    let staging = &temp.path;
    let mut needed = title::tree_size(&storage, true).map_err(error(&storage))?;
    for part in ["title", "config", "proc/prefs", "rights"] {
        let part = from.join("system").join(part);
        needed += title::tree_size(&part, true).map_err(error(&part))?;
    }
    title::require_space(root.parent().unwrap_or(root), needed)?;
    seed(from, &storage, staging).map_err(error(staging))?;
    for (part, without) in missing_parts(&staging.join("slc")) {
        println!(
            "warning: {}/system/{part} is missing, so {without}",
            from.display()
        );
    }

    let mut manifest = Manifest {
        from: from
            .canonicalize()
            .map_err(error(from))?
            .to_string_lossy()
            .into_owned(),
        ..Manifest::default()
    };
    let paths = files_under(staging).map_err(error(staging))?;
    for (path, hash) in paths.iter().zip(sha256::files(&paths, |_| true)) {
        let hash = hash.map_err(error(path))?;
        manifest.files.insert(relative(staging, path)?, hash);
    }
    manifest.save(staging)?;
    temp.publish(root).map_err(error(root))?;
    println!(
        "{}: {} files from {}",
        root.display(),
        manifest.files.len(),
        manifest.from
    );
    Ok(())
}

/// Whether ES has a ticket for any title under `slc/rights`.
fn has_tickets(rights: &Path) -> bool {
    files_under(&rights.join("ticket/apps")).is_ok_and(|files| !files.is_empty())
}

/// What a system volume (`slc`) lacks that an incomplete dump leaves out, and what fails without it.
fn missing_parts(slc: &Path) -> Vec<(&'static str, &'static str)> {
    let mut missing = Vec::new();
    if !slc
        .join("title/00050010/1000400a/code/coreinit.rpl")
        .is_file()
    {
        missing.push(("title/00050010/1000400a", "no game can be compiled"));
    }
    if !slc.join("config/system.xml").is_file() {
        missing.push(("config", "the console has no settings"));
    }
    if !has_tickets(&slc.join("rights")) {
        missing.push(("rights", "no game can be added"));
    }
    missing
}

fn seed(from: &Path, storage: &Path, root: &Path) -> io::Result<()> {
    create_dir(root)?;
    create_dir(&root.join("slccmpt"))?;
    for (volume, directories) in [("mlc", &MLC_DIRECTORIES[..]), ("slc", &SLC_DIRECTORIES[..])] {
        for directory in directories {
            create_dir(&root.join(volume).join(directory))?;
        }
    }
    title::copy_tree(storage, &root.join("mlc"))?;
    create_dir(&root.join(MII_DATABASE))?;
    // The OS title sits beside the storage in a dump of the console's system volume, the SLC.
    let system = from.join("system");
    if system.join("title").is_dir() {
        title::copy_tree(&system.join("title"), &root.join("slc/title"))?;
    }
    for (copy, target) in [
        ("config", "config"),
        ("proc/prefs", "proc/prefs"),
        ("rights", "rights"),
    ] {
        let copy = system.join(copy);
        if copy.is_dir() {
            title::copy_tree(&copy, &root.join("slc").join(target))?;
        }
    }
    boot_the_menu(&root.join("mlc"), &root.join("slc/config/system.xml"))?;
    write_defaults(&root.join("slc/proc/prefs"))?;
    // The Menu starts System Settings' initial setup, as on a new console.
    set_element(&root.join("slc/proc/prefs/cafe.xml"), "initial_launch", "0")?;
    write_eula_app_xml(&root.join("mlc"))?;
    create_common_save_dirs(&root.join("mlc"))
}

/// The version titles (JPN, USA, EUR) with app type 0x10000015, whose `content/version.bin` MCP
/// reads for `MCP_GetSystemVersion` and whose `title_version` the Wii U Menu checks at boot.
const VERSION_TITLES: [&str; 3] = [
    "00050010/10041000",
    "00050010/10041100",
    "00050010/10041200",
];

fn has_version_title(mlc: &Path) -> bool {
    VERSION_TITLES.iter().any(|id| {
        let dir = mlc.join("sys/title").join(id);
        dir.join("code/app.xml").is_file() && dir.join("content/version.bin").is_file()
    })
}

/// Fallback `code/app.xml` for incomplete dumps that lack the real version title (`00050010/10041100`,
/// app type 0x10000015) and overlay applets' `code/app.xml`: assigns `0005001b/10051000` app type
/// 0x10000015 with version 0 so the Wii U Menu skips its post-update overlay applet check instead of
/// failing with error 157-9999. Never written when a real version title is present, because a second
/// 0x10000015 title without `content/version.bin` makes MCP `GetSystemVersion` return -196631
/// (`FSA_STATUS_NOT_FOUND`), causing ACP `ACPGetSystemInformation` fatal error -533212544.
const EULA_TITLE: &str = "0005001b/10051000";
const EULA_APP_XML: &str = r#"<?xml version="1.0" encoding="utf-8"?>
<app type="complex" access="777">
  <version type="unsignedInt" length="4">16</version>
  <os_version type="hexBinary" length="8">0000000000000000</os_version>
  <title_id type="hexBinary" length="8">0005001B10051000</title_id>
  <title_version type="hexBinary" length="2">0000</title_version>
  <sdk_version type="unsignedInt" length="4">0</sdk_version>
  <app_type type="hexBinary" length="4">10000015</app_type>
  <group_id type="hexBinary" length="4">00000000</group_id>
  <os_mask type="hexBinary" length="32">0000000000000000000000000000000000000000000000000000000000000000</os_mask>
  <common_id type="hexBinary" length="8">0000000000000000</common_id>
</app>
"#;

/// Fallback `app.xml` for incomplete dumps, written unless it or a real version title exists.
fn write_eula_app_xml(mlc: &Path) -> io::Result<Option<PathBuf>> {
    let title = mlc.join("sys/title").join(EULA_TITLE);
    let app = title.join("code/app.xml");
    if !title.is_dir() || has_version_title(mlc) {
        return Ok(None);
    }
    if !app.exists() {
        let staging = title::Staging::new(&mlc.join("sys/title"))?;
        publish_file(&staging, &app, |file| {
            std::io::Write::write_all(file, EULA_APP_XML.as_bytes())
        })?;
    }
    Ok(Some(app))
}

/// An installed title whose meta.xml declares a common save size has its `user/common` directory;
/// ACP only mounts it, and the Wii U Menu writes there before it creates any save directory. The dumps
/// leave most saves out.
fn create_common_save_dirs(mlc: &Path) -> io::Result<()> {
    for high in title::list(&mlc.join("sys/title")).unwrap_or_default() {
        for title in title::list(&high)? {
            let meta = fs::read_to_string(title.join("meta/meta.xml")).unwrap_or_default();
            if meta_number(&meta, "common_save_size").is_some_and(|size| size > 0) {
                let save = mlc
                    .join("usr/save")
                    .join(high.file_name().unwrap_or_default())
                    .join(title.file_name().unwrap_or_default());
                create_dir(&save.join("user/common"))?;
            }
        }
    }
    Ok(())
}

/// The hexBinary value of a meta.xml element.
fn meta_number(meta: &str, name: &str) -> Option<u64> {
    let start = meta.find(&format!("<{name} "))?;
    let value = &meta[start + meta[start..].find('>')? + 1..];
    u64::from_str_radix(&value[..value.find('<')?], 16).ok()
}

/// Names the path in an I/O error.
fn error(path: &Path) -> impl Fn(io::Error) -> String + use<> {
    let path = path.to_path_buf();
    move |e| format!("{}: {e}", path.display())
}

/// A homebrew setup can make Health and Safety, whose program it replaces with a payload loader, the
/// coldboot title in system.xml. The NAND boots the installed Wii U Menu, as a stock console does. A dump can
/// have other regions' Menus without their program, so one with a program comes first.
fn boot_the_menu(mlc: &Path, system: &Path) -> io::Result<()> {
    let titles = title::list(&mlc.join("sys/title/00050010")).unwrap_or_default();
    let menu = titles
        .iter()
        .filter_map(|title| {
            let low = u32::from_str_radix(&title.file_name()?.to_string_lossy(), 16).ok()?;
            let program = title::list(&title.join("code")).is_ok_and(|files| {
                files.iter().any(|file| {
                    file.extension()
                        .is_some_and(|extension| extension.eq_ignore_ascii_case("rpx"))
                })
            });
            (low & !0xF00 == 0x1004_0000).then_some((!program, low))
        })
        .min()
        .map(|(_, low)| low);
    match menu {
        Some(menu) => set_element(system, "default_title_id", &format!("00050010{menu:08X}")),
        None => Ok(()),
    }
}

/// Replaces the value of a config file's element, when the file has it.
fn set_element(path: &Path, name: &str, value: &str) -> io::Result<()> {
    let Ok(text) = fs::read_to_string(path) else {
        return Ok(());
    };
    let open = format!("<{name} ");
    let start = text
        .find(&open)
        .and_then(|at| Some(at + text[at..].find('>')? + 1));
    let close = format!("</{name}>");
    let end = start.and_then(|start| Some(start + text[start..].find(&close)?));
    let (Some(start), Some(end)) = (start, end) else {
        return Ok(());
    };
    fs::write(path, format!("{}{value}{}", &text[..start], &text[end..]))
}

/// The runtime's built-in settings, for dumps without the console's own, but with the initial setup still to run.
fn write_defaults(prefs: &Path) -> io::Result<()> {
    // Initial setup to run, EULA accepted, English, USA; Quick Start configured.
    let files: [(&str, &[(&str, &str, u32, u32)]); 2] = [
        (
            "cafe",
            &[
                ("language", "unsignedInt", 4, 1),
                ("cntry_reg", "unsignedInt", 4, 49),
                ("eula_agree", "unsignedByte", 1, 1),
                ("initial_launch", "unsignedByte", 1, 0),
            ],
        ),
        ("caffeine", &[("version", "unsignedShort", 2, 1)]),
    ];
    for (root, items) in files {
        let path = prefs.join(format!("{root}.xml"));
        if path.exists() {
            continue;
        }
        let mut xml = format!(
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<{root} type=\"complex\" access=\"777\">\n"
        );
        for (name, kind, length, value) in items {
            let _ = writeln!(
                xml,
                "  <{name} type=\"{kind}\" length=\"{length}\" access=\"777\">{value}</{name}>"
            );
        }
        let _ = writeln!(xml, "</{root}>");
        fs::write(path, xml)?;
    }
    Ok(())
}

/// Checks the layout and that no installed title changed. Seeded files outside the titles (saves,
/// settings) may change or go, as programs write them.
fn verify(root: &Path) -> Result<(), String> {
    let _lock = lock(root)?;
    let manifest = Manifest::load(root)?;
    let mut problems = Vec::new();
    let volumes = [("mlc", &MLC_DIRECTORIES[..]), ("slc", &SLC_DIRECTORIES[..])];
    for (volume, directories) in volumes {
        for directory in directories {
            let path = format!("{volume}/{directory}");
            if !root.join(&path).is_dir() {
                problems.push(format!("{path}: missing directory"));
            }
        }
    }
    let (mut intact, mut changed, mut removed) = (0, 0, 0);
    fn missing(e: &io::Error) -> bool {
        matches!(
            e.kind(),
            io::ErrorKind::NotFound | io::ErrorKind::NotADirectory
        )
    }
    let paths: Vec<PathBuf> = manifest.files.keys().map(|path| root.join(path)).collect();
    let hashes = sha256::files(&paths, |e| !missing(e));
    for ((path, hash), current) in manifest.files.iter().zip(hashes) {
        let current = match current {
            Ok(current) => Some(current),
            Err(e) if missing(&e) => None,
            Err(e) => return Err(format!("{path}: {e}")),
        };
        match current {
            Some(current) if current == *hash => intact += 1,
            Some(_) if read_only(path) => problems.push(format!("{path}: changed")),
            None if read_only(path) => problems.push(format!("{path}: missing")),
            Some(_) => changed += 1,
            None => removed += 1,
        }
    }
    for (part, without) in missing_parts(&root.join("slc")) {
        problems.push(format!("slc/{part}: not in the dump, so {without}"));
    }
    let miis = mii_database_problem(root);
    if let Some(problem) = miis {
        problems.push(format!("{MII_DATABASE}: {problem}"));
    }
    let titles = root.join("mlc/sys/title");
    if titles.is_dir() {
        for file in files_under(&titles).map_err(|e| format!("{}: {e}", titles.display()))? {
            let key = relative(root, &file)?;
            if !manifest.files.contains_key(&key) {
                problems.push(format!("{key}: unrecorded system title file"));
            }
        }
    }
    println!(
        "{}: {} seeded files, {intact} unchanged, {changed} changed and {removed} removed outside the titles; {} migrated, {} conflicts",
        root.display(),
        manifest.files.len(),
        manifest.migrated.len(),
        manifest.conflicts.len(),
    );
    if problems.is_empty() {
        println!("ok");
        return Ok(());
    }
    for problem in &problems {
        println!("{problem}");
    }
    // Alone, it needs no new NAND, so the summary says what helps.
    if let (Some(problem), 1) = (miis, problems.len()) {
        return Err(problem.into());
    }
    let s = if problems.len() == 1 { "" } else { "s" };
    Err(format!("{} problem{s}", problems.len()))
}

/// Brings a layout 1 NAND up to date: the titles its seed took from the dump's system volume move
/// from `mlc/sys/title` to `slc/title`, where MCP reads the OS title, `slccmpt` is created and the
/// EULA title gets its `code/app.xml`. Needs the dump it came from. A run that stopped before it
/// saved the manifest can be run again.
fn upgrade(root: &Path, from: Option<&Path>) -> Result<(), String> {
    let _lock = lock(root)?;
    if let Ok(manifest) = Manifest::load(root) {
        create_dir(&root.join(MII_DATABASE)).map_err(|e| format!("{MII_DATABASE}: {e}"))?;
        sync_system_titles(root, manifest, from)?;
        println!("{}: layout {LAYOUT}", root.display());
        return Ok(());
    }
    let mut manifest = Manifest::load_layout(root, 1)?;
    let slccmpt = root.join("slccmpt");
    create_dir(&slccmpt).map_err(error(&slccmpt))?;
    let seed_from = PathBuf::from(&manifest.from);
    let system = seed_from.join("system/title");
    let mut moved = 0;
    for high in title::list(&system).map_err(error(&system))? {
        for title in title::list(&high).map_err(error(&high))? {
            let id = relative(&system, &title)?;
            if seed_from.join("storage_mlc01/sys/title").join(&id).exists() {
                continue;
            }
            let old = root.join("mlc/sys/title").join(&id);
            let new = root.join("slc/title").join(&id);
            let prefix = format!("mlc/sys/title/{id}/");
            match (old.is_dir(), new.exists()) {
                (true, false) => {
                    let parent = new.parent().unwrap_or(root);
                    create_dir_durably(parent).map_err(error(parent))?;
                    fs::rename(&old, &new).map_err(error(&new))?;
                    for path in [&old, &new] {
                        let parent = path.parent().unwrap_or(root);
                        sync_dir(parent).map_err(error(parent))?;
                    }
                }
                // A run that stopped before saving the manifest moved this title already.
                (false, true) => {
                    let mut seeded = manifest
                        .files
                        .keys()
                        .filter_map(|path| path.strip_prefix(&prefix))
                        .peekable();
                    if seeded.peek().is_none() {
                        continue;
                    }
                    if let Some(rest) = seeded.find(|rest| !new.join(rest).is_file()) {
                        return Err(format!("{}: {rest} missing", new.display()));
                    }
                }
                (true, true) => {
                    return Err(format!(
                        "{} and {} both exist",
                        old.display(),
                        new.display()
                    ));
                }
                (false, false) => continue,
            }
            let files = std::mem::take(&mut manifest.files);
            manifest.files = files
                .into_iter()
                .map(|(path, hash)| match path.strip_prefix(&prefix) {
                    Some(rest) => (format!("slc/title/{id}/{rest}"), hash),
                    None => (path, hash),
                })
                .collect();
            moved += 1;
        }
    }
    let mlc = root.join("mlc");
    if let Some(app) = write_eula_app_xml(&mlc).map_err(error(&mlc))? {
        let hash = sha256::file(&app).map_err(error(&app))?;
        manifest.files.insert(relative(root, &app)?, hash);
    }
    manifest.save(root)?;
    sync_system_titles(root, manifest, from)?;
    println!(
        "{}: layout {LAYOUT}, {moved} titles moved to slc/title",
        root.display()
    );
    Ok(())
}

/// Fills missing system-title files (`mlc/sys/title/<high>/<low>/...`) from the dump the NAND came
/// from or `--from`, and replaces the synthetic `0005001b/10051000/code/app.xml` fallback once a
/// real version title (`00050010/10041x00`, app type 0x10000015) is present. Older partial seeds
/// lacked the version title and many overlay applets' `code/app.xml`; filling all missing system
/// titles together keeps both MCP `GetSystemVersion` and the Wii U Menu's post-update applet check
/// working.
fn sync_system_titles(
    root: &Path,
    mut manifest: Manifest,
    from: Option<&Path>,
) -> Result<(), String> {
    let dump = from
        .unwrap_or(Path::new(&manifest.from))
        .join("storage_mlc01/sys/title");
    if !dump.is_dir() {
        return Ok(());
    }
    let mlc = root.join("mlc");
    let target_root = mlc.join("sys/title");
    // A crash can leave the temporary file behind. Keep it outside the installed titles.
    let staging = title::Staging::new(&target_root).map_err(error(&target_root))?;
    let eula = target_root.join(EULA_TITLE).join("code/app.xml");
    let synthetic = sha256::bytes(EULA_APP_XML.as_bytes());
    let mut added = 0usize;
    let mut replaced_eula = false;
    let mut needed = 0;
    for high in title::list(&dump).map_err(error(&dump))? {
        for title_dir in title::list(&high).unwrap_or_default() {
            if !title_dir.is_dir() {
                continue;
            }
            for path in files_under(&title_dir).map_err(error(&title_dir))? {
                if !target_root.join(relative(&dump, &path)?).exists() {
                    needed += fs::metadata(&path).map_err(error(&path))?.len();
                }
            }
        }
    }
    title::require_space(&target_root, needed)?;

    for high in title::list(&dump).map_err(error(&dump))? {
        if !high.is_dir() {
            continue;
        }
        for title_dir in title::list(&high).map_err(error(&high))? {
            if !title_dir.is_dir() {
                continue;
            }
            for src in files_under(&title_dir).map_err(error(&title_dir))? {
                let rel = relative(&dump, &src)?;
                let dst = target_root.join(&rel);
                let key = relative(root, &dst)?;
                if dst.try_exists().map_err(error(&dst))? {
                    // The rename may have completed just before an interrupted manifest save.
                    if let Some(old) = manifest.files.get(&key)
                        && (dst != eula || old != &synthetic)
                    {
                        continue;
                    }
                    let hash = sha256::file(&dst).map_err(error(&dst))?;
                    if dst == eula && hash == synthetic {
                        continue;
                    }
                    if hash != sha256::file(&src).map_err(error(&src))? {
                        return Err(format!(
                            "{}: unrecorded contents differ from {}; left unchanged",
                            dst.display(),
                            src.display()
                        ));
                    }
                    manifest.files.insert(key, hash);
                } else {
                    copy_file(&staging, &src, &dst).map_err(error(&dst))?;
                    let hash = sha256::file(&dst).map_err(error(&dst))?;
                    manifest.files.insert(key, hash);
                }
                added += 1;
            }
        }
    }

    if has_version_title(&mlc) {
        let real = dump.join(EULA_TITLE).join("code/app.xml");
        let key = relative(root, &eula)?;
        if fs::read(&eula).is_ok_and(|bytes| bytes == EULA_APP_XML.as_bytes()) {
            if real.is_file() {
                copy_file(&staging, &real, &eula).map_err(error(&eula))?;
                let hash = sha256::file(&eula).map_err(error(&eula))?;
                manifest.files.insert(key, hash);
            } else {
                fs::remove_file(&eula).map_err(error(&eula))?;
                sync_dir(eula.parent().unwrap()).map_err(error(&eula))?;
                manifest.files.remove(&key);
            }
            replaced_eula = true;
        } else if !eula.try_exists().map_err(error(&eula))?
            && manifest.files.get(&key) == Some(&synthetic)
        {
            manifest.files.remove(&key);
            replaced_eula = true;
        }
    }

    if added > 0 || replaced_eula {
        manifest.save(root)?;
        println!(
            "{}: synced {added} system title file(s){}",
            root.display(),
            if replaced_eula {
                ", replaced synthetic EULA app.xml"
            } else {
                ""
            }
        );
    }
    Ok(())
}

/// A file in a bundle's `vol` that holds data the NAND does not.
struct Candidate {
    bundle: String,
    path: PathBuf,
    sha256: String,
    modified: std::time::SystemTime,
}

/// Carries saves a bundle's `vol` holds over to the NAND. A file the NAND lacks, or still holds as
/// seeded or as an empty Mii database, is taken from the bundle with the newest copy; other differing copies go to
/// `migrated-conflicts/<bundle>/`. Nothing is written into a bundle, and a second run copies nothing.
fn migrate(bundles: &Path, root: &Path) -> Result<(), String> {
    let _lock = lock(root)?;
    let mut manifest = Manifest::load(root)?;

    // Saves by path under the storage, from every bundle that has a vol.
    let mut found: BTreeMap<String, Vec<Candidate>> = BTreeMap::new();
    for bundle in title::list(bundles).map_err(error(bundles))? {
        let vol = bundle.join("vol");
        if !vol.is_dir() {
            continue;
        }
        let name = bundle
            .file_name()
            .unwrap_or_default()
            .to_string_lossy()
            .into_owned();
        for path in files_under(&vol).map_err(error(&vol))? {
            let relative = relative(&vol, &path)?;
            let Some(save) = relative
                .strip_prefix("storage_mlc01/")
                .filter(|p| p.starts_with("usr/") && !read_only(&format!("mlc/{p}")))
            else {
                if !is_copy_of_install(&relative) {
                    println!("not migrated: {name}/vol/{relative}");
                }
                continue;
            };
            let metadata = fs::metadata(&path).map_err(error(&path))?;
            found.entry(save.to_string()).or_default().push(Candidate {
                bundle: name.clone(),
                sha256: sha256::file(&path).map_err(error(&path))?,
                modified: metadata.modified().map_err(error(&path))?,
                path,
            });
        }
    }

    let (mut copied, mut conflicted) = (0, 0);
    for (save, candidates) in found {
        let target = root.join("mlc").join(&save);
        let live = match sha256::file(&target) {
            Ok(hash) => Some(hash),
            Err(e) if e.kind() == io::ErrorKind::NotFound => None,
            Err(e) => return Err(format!("{}: {e}", target.display())),
        };
        let seeded = manifest.files.get(&format!("mlc/{save}"));
        // Copies that match the NAND or the seed carry nothing new.
        let mut news: Vec<&Candidate> = candidates
            .iter()
            .filter(|c| Some(&c.sha256) != live.as_ref() && Some(&c.sha256) != seeded)
            .collect();
        news.sort_by_key(|c| c.modified);
        let empty = live
            .as_deref()
            .is_some_and(|hash| EMPTY_MII_FILES.contains(&hash));
        let untouched = live.is_none() || live.as_ref() == seeded || empty;
        let winner = if untouched { news.pop() } else { None };
        if let Some(winner) = winner {
            install(&winner.path, &target, winner.modified).map_err(error(&target))?;
            manifest.migrated.insert(
                format!("mlc/{save}"),
                Migrated {
                    bundle: winner.bundle.clone(),
                    sha256: winner.sha256.clone(),
                },
            );
            println!("copied {} from {}", save, winner.bundle);
            copied += 1;
        }
        for other in news
            .iter()
            .filter(|c| Some(&c.sha256) != winner.map(|w| &w.sha256))
        {
            let kept = format!("{CONFLICTS}/{}/{save}", other.bundle);
            if manifest.conflicts.get(&kept) == Some(&other.sha256) {
                continue;
            }
            let destination = root.join(&kept);
            install(&other.path, &destination, other.modified).map_err(error(&destination))?;
            manifest
                .conflicts
                .insert(kept.clone(), other.sha256.clone());
            println!("conflict: {save} from {} kept as {kept}", other.bundle);
            conflicted += 1;
        }
    }
    if copied + conflicted != 0 {
        manifest.save(root)?;
    }
    println!("copied {copied} files, {conflicted} conflicts");
    Ok(())
}

/// What the old bundles copied from the dumps into `vol`, which the NAND holds already.
fn is_copy_of_install(relative: &str) -> bool {
    relative.starts_with("content/")
        || relative.starts_with("shared_fonts/")
        || relative.starts_with("storage_mlc01/sys/")
        || relative.starts_with("storage_mlc01/usr/title/")
}

/// Copies to a name beside the target, then renames it into place.
fn install(from: &Path, to: &Path, modified: std::time::SystemTime) -> io::Result<()> {
    stage_file(to, |file| {
        io::copy(&mut File::open(from)?, file)?;
        file.set_modified(modified)
    })
}

use crate::sha256;

/// The part of JSON `nand.json` uses: objects, strings and unsigned integers.
mod json {
    use std::collections::BTreeMap;

    #[derive(Debug, PartialEq)]
    pub enum Value {
        Number(u64),
        String(String),
        Object(BTreeMap<String, Value>),
    }

    impl Value {
        pub fn field(&self, name: &str) -> Result<&Value, String> {
            self.object()?
                .get(name)
                .ok_or_else(|| format!("no \"{name}\""))
        }

        pub fn object(&self) -> Result<&BTreeMap<String, Value>, String> {
            match self {
                Value::Object(entries) => Ok(entries),
                _ => Err("expected an object".into()),
            }
        }

        pub fn string(&self) -> Result<&str, String> {
            match self {
                Value::String(text) => Ok(text),
                _ => Err("expected a string".into()),
            }
        }

        pub fn number(&self) -> Result<u64, String> {
            match self {
                Value::Number(number) => Ok(*number),
                _ => Err("expected a number".into()),
            }
        }

        pub fn write(&self, out: &mut String, depth: usize) {
            match self {
                Value::Number(number) => out.push_str(&number.to_string()),
                Value::String(text) => write_string(out, text),
                Value::Object(entries) if entries.is_empty() => out.push_str("{}"),
                Value::Object(entries) => {
                    out.push_str("{\n");
                    for (index, (key, value)) in entries.iter().enumerate() {
                        out.push_str(&"  ".repeat(depth + 1));
                        write_string(out, key);
                        out.push_str(": ");
                        value.write(out, depth + 1);
                        out.push_str(if index + 1 < entries.len() {
                            ",\n"
                        } else {
                            "\n"
                        });
                    }
                    out.push_str(&"  ".repeat(depth));
                    out.push('}');
                }
            }
        }
    }

    fn write_string(out: &mut String, text: &str) {
        out.push('"');
        for letter in text.chars() {
            match letter {
                '"' => out.push_str("\\\""),
                '\\' => out.push_str("\\\\"),
                '\n' => out.push_str("\\n"),
                letter if (letter as u32) < 0x20 => {
                    out.push_str(&format!("\\u{:04x}", letter as u32));
                }
                letter => out.push(letter),
            }
        }
        out.push('"');
    }

    pub fn parse(text: &str) -> Result<Value, String> {
        let mut parser = Parser {
            text: text.as_bytes(),
            at: 0,
        };
        let value = parser.value()?;
        parser.space();
        if parser.at != parser.text.len() {
            return Err(format!("unexpected text at byte {}", parser.at));
        }
        Ok(value)
    }

    struct Parser<'a> {
        text: &'a [u8],
        at: usize,
    }

    impl Parser<'_> {
        fn space(&mut self) {
            while self.text.get(self.at).is_some_and(u8::is_ascii_whitespace) {
                self.at += 1;
            }
        }

        fn expect(&mut self, byte: u8) -> Result<(), String> {
            self.space();
            if self.text.get(self.at) == Some(&byte) {
                self.at += 1;
                Ok(())
            } else {
                Err(format!("expected '{}' at byte {}", byte as char, self.at))
            }
        }

        fn value(&mut self) -> Result<Value, String> {
            self.space();
            match self.text.get(self.at) {
                Some(b'{') => self.object(),
                Some(b'"') => self.string().map(Value::String),
                Some(b'0'..=b'9') => self.number(),
                _ => Err(format!("unexpected text at byte {}", self.at)),
            }
        }

        fn object(&mut self) -> Result<Value, String> {
            self.expect(b'{')?;
            let mut entries = BTreeMap::new();
            self.space();
            if self.text.get(self.at) == Some(&b'}') {
                self.at += 1;
                return Ok(Value::Object(entries));
            }
            loop {
                self.space();
                let key = self.string()?;
                self.expect(b':')?;
                entries.insert(key, self.value()?);
                self.space();
                match self.text.get(self.at) {
                    Some(b',') => self.at += 1,
                    Some(b'}') => {
                        self.at += 1;
                        return Ok(Value::Object(entries));
                    }
                    _ => return Err(format!("expected ',' or '}}' at byte {}", self.at)),
                }
            }
        }

        fn number(&mut self) -> Result<Value, String> {
            let start = self.at;
            while self.text.get(self.at).is_some_and(u8::is_ascii_digit) {
                self.at += 1;
            }
            let digits = std::str::from_utf8(&self.text[start..self.at]).unwrap_or_default();
            digits
                .parse()
                .map(Value::Number)
                .map_err(|e| format!("number at byte {start}: {e}"))
        }

        fn string(&mut self) -> Result<String, String> {
            self.expect(b'"')?;
            let mut bytes = Vec::new();
            loop {
                let byte = *self.text.get(self.at).ok_or("unterminated string")?;
                self.at += 1;
                match byte {
                    b'"' => return String::from_utf8(bytes).map_err(|e| e.to_string()),
                    b'\\' => {
                        let escape = *self.text.get(self.at).ok_or("unterminated string")?;
                        self.at += 1;
                        match escape {
                            b'n' => bytes.push(b'\n'),
                            b't' => bytes.push(b'\t'),
                            b'"' | b'\\' | b'/' => bytes.push(escape),
                            b'u' => {
                                let code = self
                                    .text
                                    .get(self.at..self.at + 4)
                                    .ok_or("short \\u escape")?;
                                let code = std::str::from_utf8(code).unwrap_or_default();
                                let letter = u32::from_str_radix(code, 16)
                                    .ok()
                                    .and_then(char::from_u32)
                                    .ok_or_else(|| format!("bad \\u escape at byte {}", self.at))?;
                                bytes.extend(letter.to_string().as_bytes());
                                self.at += 4;
                            }
                            _ => return Err(format!("bad escape at byte {}", self.at)),
                        }
                    }
                    _ => bytes.push(byte),
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::{MetadataExt, PermissionsExt};

    /// A scratch directory removed when dropped.
    struct Scratch(PathBuf);

    impl Scratch {
        fn new(name: &str) -> Scratch {
            let path =
                std::env::temp_dir().join(format!("rpxrecomp-nand-{}-{name}", std::process::id()));
            let _ = fs::remove_dir_all(&path);
            fs::create_dir_all(&path).unwrap();
            Scratch(path)
        }

        fn path(&self, path: &str) -> PathBuf {
            self.0.join(path)
        }

        fn write(&self, path: &str, text: &str) {
            let path = self.path(path);
            fs::create_dir_all(path.parent().unwrap()).unwrap();
            fs::write(path, text).unwrap();
        }

        fn read(&self, path: &str) -> String {
            fs::read_to_string(self.path(path)).unwrap()
        }
    }

    impl Drop for Scratch {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    /// Dumps with one title, one save and the settings; `with_system` leaves the OS title and
    /// settings out when false.
    fn dumps(scratch: &Scratch, with_system: bool) {
        scratch.write(
            "dumps/storage_mlc01/sys/title/00050010/10040100/content/a.arc",
            "arc",
        );
        scratch.write(
            "dumps/storage_mlc01/sys/title/00050010/10040100/meta/meta.xml",
            "<menu><common_save_size type=\"hexBinary\" length=\"8\">0000000002C00000</common_save_size></menu>",
        );
        scratch.write(
            "dumps/storage_mlc01/sys/title/0005001b/10051000/content/eula.szs",
            "eula",
        );
        scratch.write(
            "dumps/storage_mlc01/usr/save/00050010/1004a100/user/common/stadio.sav",
            "seed",
        );
        scratch.write(
            "dumps/storage_mlc01/usr/save/00050010/1004a100/user/common/db/FFL_ODB.dat",
            "db",
        );
        if with_system {
            scratch.write(
                "dumps/system/title/00050010/1000400a/code/coreinit.rpl",
                "rpl",
            );
            scratch.write(
                "dumps/system/config/system.xml",
                "<system><default_title_id type=\"hexBinary\" length=\"8\">000500101004E100</default_title_id></system>",
            );
            scratch.write("dumps/system/rights/ticket/sys/1.tik", "tik");
            scratch.write("dumps/system/rights/ticket/apps/0000/00000000.tik", "tik");
            scratch.write(
                "dumps/system/proc/prefs/cafe.xml",
                "<cafe><initial_launch type=\"unsignedByte\">2</initial_launch></cafe>",
            );
        }
    }

    fn arguments(words: &[&str]) -> Vec<String> {
        words.iter().map(|word| word.to_string()).collect()
    }

    fn init_in(scratch: &Scratch, with_system: bool) -> PathBuf {
        dumps(scratch, with_system);
        let nand = scratch.path("nand");
        run(arguments(&[
            "init",
            "--from",
            scratch.path("dumps").to_str().unwrap(),
            nand.to_str().unwrap(),
        ]))
        .unwrap();
        nand
    }

    /// A decrypted game dump in the scratch directory.
    fn game_dump(scratch: &Scratch, id: &str) -> PathBuf {
        let dir = format!("game/{id}");
        let app = format!("<app><title_id type=\"hexBinary\">{id}</title_id></app>");
        scratch.write(&format!("{dir}/code/app.xml"), &app);
        scratch.write(&format!("{dir}/code/game.rpx"), "rpx");
        scratch.write(&format!("{dir}/code/title.tmd"), "tmd");
        scratch.write(&format!("{dir}/content/data.bin"), "data");
        scratch.path(&dir)
    }

    fn install_game(game: &Path, nand: &Path) -> Result<(), String> {
        run(arguments(&[
            "install",
            game.to_str().unwrap(),
            nand.to_str().unwrap(),
        ]))
    }

    fn seed_ticket(nand: &Path, relative_path: &str, id: u64) -> Vec<u8> {
        let ticket = nand.join(relative_path);
        let mut real = vec![0; 0x2A4];
        real[0x1DC..0x1E4].copy_from_slice(&id.to_be_bytes());
        fs::create_dir_all(ticket.parent().unwrap()).unwrap();
        fs::write(&ticket, &real).unwrap();
        real
    }

    #[test]
    fn install_adds_a_game_when_the_nand_has_its_ticket() {
        let scratch = Scratch::new("install");
        let nand = init_in(&scratch, true);
        let real = seed_ticket(
            &nand,
            "slc/rights/ticket/apps/0008/00000002.tik",
            0x0005_0000_1017_6900,
        );
        let game = game_dump(&scratch, "0005000010176900");
        install_game(&game, &nand).unwrap();
        let title = "mlc/usr/title/00050000/10176900";
        assert_eq!(
            scratch.read(&format!("nand/{title}/content/data.bin")),
            "data"
        );
        assert_eq!(
            fs::read(nand.join("slc/rights/ticket/apps/0008/00000002.tik")).unwrap(),
            real
        );
        let list = fs::read(nand.join("slc/rights/sys/title.list")).unwrap();
        assert_eq!(list, 0x0005_0000_1017_6900u64.to_be_bytes());
        let manifest = Manifest::load(&nand).unwrap();
        assert!(
            manifest
                .files
                .contains_key(&format!("{title}/code/title.tmd"))
        );
        verify(&nand).unwrap();
        fs::write(nand.join(title).join("content/data.bin"), "changed").unwrap();
        assert!(verify(&nand).is_err());
    }

    #[test]
    fn install_adds_add_on_content_that_has_no_program() {
        let scratch = Scratch::new("install-add-on");
        let nand = init_in(&scratch, true);
        let id = "0005000c10176900";
        let real = seed_ticket(
            &nand,
            "slc/rights/ticket/apps/0002/00000006.tik",
            0x0005_000c_1017_6900,
        );
        scratch.write(
            "dlc/code/app.xml",
            &format!("<app><title_id type=\"hexBinary\">{id}</title_id></app>"),
        );
        scratch.write("dlc/code/title.tmd", "tmd");
        scratch.write("dlc/content/0010/pack.bin", "pack");
        scratch.write("dlc/content/0401/extra.bin", "extra");
        install_game(&scratch.path("dlc"), &nand).unwrap();
        let title = "mlc/usr/title/0005000c/10176900";
        assert_eq!(
            scratch.read(&format!("nand/{title}/content/0010/pack.bin")),
            "pack"
        );
        assert_eq!(
            fs::read(nand.join("slc/rights/ticket/apps/0002/00000006.tik")).unwrap(),
            real
        );
        let list = fs::read(nand.join("slc/rights/sys/title.list")).unwrap();
        assert_eq!(list, 0x0005_000c_1017_6900u64.to_be_bytes());
        verify(&nand).unwrap();
    }

    #[test]
    fn install_replaces_another_version_and_leaves_the_same_one() {
        let scratch = Scratch::new("install-twice");
        let nand = init_in(&scratch, true);
        let ticket = nand.join("slc/rights/ticket/apps/0008/00000002.tik");
        let real = seed_ticket(
            &nand,
            "slc/rights/ticket/apps/0008/00000002.tik",
            0x0005_0000_1017_6900,
        );
        let game = game_dump(&scratch, "0005000010176900");
        install_game(&game, &nand).unwrap();
        assert_eq!(fs::read(&ticket).unwrap(), real);
        let title = nand.join("mlc/usr/title/00050000/10176900");
        let inode = |path: &Path| fs::metadata(path).unwrap().ino();
        let first = inode(&title);
        scratch.write(
            "nand/mlc/usr/save/00050000/10176900/user/save.dat",
            "progress",
        );
        install_game(&game, &nand).unwrap();
        assert_eq!(inode(&title), first);

        // Other files make another version, whatever the version number says.
        scratch.write("game/0005000010176900/content/data.bin", "tada");
        scratch.write("game/0005000010176900/content/new.bin", "new");
        fs::remove_file(game.join("code/title.tmd")).unwrap();
        install_game(&game, &nand).unwrap();
        assert!(title::same_tree(&game, &title).unwrap());
        verify(&nand).unwrap();
        let prefix = "mlc/usr/title/00050000/10176900/";
        let recorded = |nand: &Path| -> Vec<String> {
            let files = Manifest::load(nand).unwrap().files;
            let ours = files.keys().filter_map(|path| path.strip_prefix(prefix));
            ours.map(str::to_string).collect()
        };
        let files = [
            "code/app.xml",
            "code/game.rpx",
            "content/data.bin",
            "content/new.bin",
        ];
        assert_eq!(recorded(&nand), files);
        // A damaged copy is repaired from a good one.
        fs::write(title.join("content/data.bin"), "bad!").unwrap();
        install_game(&game, &nand).unwrap();
        verify(&nand).unwrap();

        // A version that cannot be added keeps the installed one and its record.
        fs::remove_file(game.join("code/game.rpx")).unwrap();
        scratch.write(
            "game/0005000010176900/code/cos.xml",
            "<app><argstr>game.rpx</argstr></app>",
        );
        let error = install_game(&game, &nand).unwrap_err();
        assert!(error.contains("its program game.rpx is missing"), "{error}");
        scratch.write("game/0005000010176900/code/game.rpx", "newer");
        std::os::unix::fs::symlink("nowhere", game.join("content/z.bin")).unwrap();
        install_game(&game, &nand).unwrap_err();
        assert_eq!(recorded(&nand), files);
        verify(&nand).unwrap();
        assert_eq!(title::list(title.parent().unwrap()).unwrap(), [title]);
        assert_eq!(
            scratch.read("nand/mlc/usr/save/00050000/10176900/user/save.dat"),
            "progress"
        );
    }

    /// A NAND with an installed game and the dump it came from.
    fn installed(scratch: &Scratch) -> (PathBuf, PathBuf, PathBuf) {
        let nand = init_in(scratch, true);
        let ticket = "slc/rights/ticket/apps/0008/00000002.tik";
        seed_ticket(&nand, ticket, 0x0005_0000_1017_6900);
        let game = game_dump(scratch, "0005000010176900");
        install_game(&game, &nand).unwrap();
        let title = nand.join("mlc/usr/title/00050000/10176900");
        (nand, game, title)
    }

    #[test]
    fn install_records_files_that_a_stopped_one_left_unrecorded() {
        let scratch = Scratch::new("install-repair");
        let (nand, game, title) = installed(&scratch);
        let complete = Manifest::load(&nand).unwrap().files;
        let mut manifest = Manifest::load(&nand).unwrap();
        manifest
            .files
            .retain(|path, _| !path.starts_with("mlc/usr/title/"));
        manifest.save(&nand).unwrap();
        install_game(&game, &nand).unwrap();
        assert_eq!(Manifest::load(&nand).unwrap().files, complete);
        // A record of a damaged file is not replaced by the damage.
        fs::write(title.join("content/data.bin"), "bad!").unwrap();
        install_game(&title, &nand).unwrap();
        assert_eq!(Manifest::load(&nand).unwrap().files, complete);
    }

    #[test]
    fn install_refuses_a_source_that_overlaps_the_installed_title() {
        let scratch = Scratch::new("install-overlap");
        let (nand, game, title) = installed(&scratch);
        // Neither a game inside the installed one nor one around the storage, also through a link.
        let inside = title.join("content/other");
        title::copy_tree(&game, &inside).unwrap();
        fs::write(inside.join("content/data.bin"), "tada").unwrap();
        std::os::unix::fs::symlink(&inside, scratch.path("link")).unwrap();
        let around = scratch.path("");
        title::copy_tree(&game.join("code"), &around.join("code")).unwrap();
        for source in [&inside, &scratch.path("link"), &around] {
            let error = install_game(source, &nand).unwrap_err();
            assert!(error.contains("overlaps"), "{error}");
            assert_eq!(
                fs::read_to_string(inside.join("content/data.bin")).unwrap(),
                "tada"
            );
        }
        // The installed copy itself is already there.
        install_game(&title, &nand).unwrap();
        assert!(inside.exists());
        // What a stopped installation left is no source, and choosing it does not remove it.
        let stopped = title.with_file_name(".rpxrecomp-1-0.partial");
        title::copy_tree(&game, &stopped).unwrap();
        assert!(
            install_game(&stopped, &nand)
                .unwrap_err()
                .contains("overlaps")
        );
        assert!(stopped.exists());
    }

    #[test]
    fn install_stays_inside_the_storage() {
        let scratch = Scratch::new("install-link");
        let (nand, game, title) = installed(&scratch);
        // The storage itself can be a link.
        std::os::unix::fs::symlink(&nand, scratch.path("linked")).unwrap();
        fs::write(game.join("content/data.bin"), "tada").unwrap();
        install_game(&game, &scratch.path("linked")).unwrap();
        assert!(title::same_tree(&game, &title).unwrap());

        fs::write(game.join("content/data.bin"), "third").unwrap();
        for folder in ["mlc/usr/title", "mlc/usr/title/00050000"] {
            let folder = nand.join(folder);
            let save = scratch.path("nand/mlc/usr/save/00050000");
            let below = title.strip_prefix(&folder).unwrap();
            fs::create_dir_all(save.join(below).join("user")).unwrap();
            fs::write(save.join(below).join("user/save.dat"), "progress").unwrap();
            fs::create_dir_all(save.join(".rpxrecomp-1-0.partial")).unwrap();
            fs::rename(&folder, scratch.path("aside")).unwrap();
            std::os::unix::fs::symlink(&save, &folder).unwrap();
            let error = install_game(&game, &nand).unwrap_err();
            assert!(error.contains("link"), "{error}");
            assert_eq!(
                fs::read_to_string(save.join(below).join("user/save.dat")).unwrap(),
                "progress"
            );
            assert!(save.join(".rpxrecomp-1-0.partial").exists());
            fs::remove_file(&folder).unwrap();
            fs::rename(scratch.path("aside"), &folder).unwrap();
        }

        // The games can be on another drive.
        let titles = nand.join("mlc/usr/title");
        fs::rename(&titles, scratch.path("drive")).unwrap();
        std::os::unix::fs::symlink(scratch.path("drive"), &titles).unwrap();
        install_game(&game, &nand).unwrap();
        assert!(title::same_tree(&game, &title).unwrap());

        // But not lead back from there.
        let save = scratch.path("save");
        fs::create_dir_all(save.join("10176900/user")).unwrap();
        fs::remove_dir_all(scratch.path("drive/00050000")).unwrap();
        std::os::unix::fs::symlink(&save, scratch.path("drive/00050000")).unwrap();
        assert!(install_game(&game, &nand).unwrap_err().contains("link"));
        assert!(save.join("10176900/user").exists());
    }

    #[test]
    fn install_says_what_to_choose_instead_of_a_wrong_folder() {
        let scratch = Scratch::new("install-wrong");
        let nand = init_in(&scratch, true);
        let game = game_dump(&scratch, "0005000010176900");
        scratch.write("encrypted/title.tmd", "tmd");
        scratch.write("encrypted/00000000.app", "app");
        scratch.write("game.wua", "packed");
        scratch.write("other/readme.txt", "text");
        for (chosen, reason) in [
            (
                game.parent().unwrap().to_owned(),
                "not a decrypted game folder",
            ),
            (game.join("code"), "not a decrypted game folder"),
            (scratch.path("other"), "not a decrypted game folder"),
            (scratch.path("missing"), "not a decrypted game folder"),
            (scratch.path("encrypted"), "still encrypted"),
            (scratch.path("game.wua"), "Packed games do not work"),
        ] {
            let error = install_game(&chosen, &nand).unwrap_err();
            assert!(error.contains(reason), "{error}");
            assert!(
                error.contains("with code, content and meta inside"),
                "{error}"
            );
        }
    }

    #[test]
    fn copies_of_a_read_only_dump_are_writable() {
        let scratch = Scratch::new("read-only");
        dumps(&scratch, true);
        let save = "storage_mlc01/usr/save/00050010/1004a100/user/common/stadio.sav";
        let settings = "system/proc/prefs/cafe.xml";
        for file in [save, settings] {
            let path = scratch.path("dumps").join(file);
            fs::set_permissions(path, fs::Permissions::from_mode(0o444)).unwrap();
        }
        let nand = scratch.path("nand");
        init(&scratch.path("dumps"), &nand).unwrap();
        for file in [
            save.replace("storage_mlc01", "mlc"),
            settings.replace("system", "slc"),
        ] {
            File::options().append(true).open(nand.join(file)).unwrap();
        }
    }

    #[test]
    fn an_incomplete_dump_is_named_when_checking_and_adding() {
        let scratch = Scratch::new("incomplete");
        let nand = init_in(&scratch, false);
        let missing: Vec<_> = missing_parts(&nand.join("slc"))
            .iter()
            .map(|(part, _)| *part)
            .collect();
        assert_eq!(missing, ["title/00050010/1000400a", "config", "rights"]);
        assert_eq!(verify(&nand).unwrap_err(), "3 problems");
        let error = install_game(&game_dump(&scratch, "0005000010176900"), &nand).unwrap_err();
        assert!(
            error.contains("your console storage has no game tickets"),
            "{error}"
        );
        let complete = Scratch::new("complete");
        assert!(missing_parts(&init_in(&complete, true).join("slc")).is_empty());
    }

    #[test]
    fn install_clears_copies_that_were_stopped() {
        let scratch = Scratch::new("stopped");
        let nand = init_in(&scratch, true);
        let titles = nand.join("mlc/usr/title/00050000");
        scratch.write(
            "nand/mlc/usr/title/00050000/.rpxrecomp-1-0.partial/code/a.rpx",
            "half",
        );
        scratch.write("nand/mlc/usr/title/00050000/10101d00/code/a.rpx", "game");
        // It is cleared before anything else can fail.
        install_game(&game_dump(&scratch, "0005000010176900"), &nand).unwrap_err();
        assert!(!titles.join(".rpxrecomp-1-0.partial").exists());
        assert!(titles.join("10101d00/code/a.rpx").exists());
    }

    #[test]
    fn the_nand_boots_a_menu_that_has_its_program() {
        let scratch = Scratch::new("menus");
        let boots = |low: &str| {
            boot_the_menu(&scratch.path("mlc"), &scratch.path("system.xml")).unwrap();
            assert_eq!(
                scratch.read("system.xml"),
                format!("<default_title_id type=\"hexBinary\">00050010{low}</default_title_id>")
            );
        };
        scratch.write(
            "system.xml",
            "<default_title_id type=\"hexBinary\">0</default_title_id>",
        );
        let titles = "mlc/sys/title/00050010";
        scratch.write(&format!("{titles}/10040000/meta/meta.xml"), "");
        boots("10040000");
        scratch.write(&format!("{titles}/10040200/code/men.RPX"), "");
        boots("10040200");
    }

    #[test]
    fn install_refuses_a_ticket_whose_signature_is_wrong() {
        use super::signature::tests::{certificate, sign};
        let scratch = Scratch::new("signature");
        let nand = init_in(&scratch, true);
        let path = "slc/rights/ticket/apps/0008/00000002.tik";
        let game = game_dump(&scratch, "0005000010176900");
        let mut wrong = seed_ticket(&nand, path, 0x0005_0000_1017_6900);
        sign(&mut wrong, "XS");
        let right = wrong.clone();
        wrong[0x1E6] ^= 1;
        fs::write(nand.join(path), &wrong).unwrap();
        fs::create_dir_all(nand.join("slc/rights/sys")).unwrap();
        fs::write(nand.join("slc/rights/sys/cert.sys"), certificate("XS")).unwrap();
        let error = install_game(&game, &nand).unwrap_err();
        assert!(error.contains("signature is wrong"), "{error}");
        assert!(!nand.join("mlc/usr/title/00050000/10176900").exists());
        assert!(!nand.join("slc/rights/sys/title.list").exists());
        // Another ticket for the game in the same file is enough.
        fs::write(nand.join(path), [&wrong[..], &right].concat()).unwrap();
        install_game(&game, &nand).unwrap();
        // It is checked again for a game that is already there.
        fs::write(nand.join(path), &wrong).unwrap();
        let error = install_game(&game, &nand).unwrap_err();
        assert!(error.contains("signature is wrong"), "{error}");
        // Of a ticket that is cut off, nobody can tell.
        let mut long = [wrong, vec![0; 0xAC]].concat();
        long[0x1BC] = 1;
        long[0x2A8..0x2AC].copy_from_slice(&0xACu32.to_be_bytes());
        sign(&mut long, "XS");
        fs::write(nand.join(path), &long[..0x2B0]).unwrap();
        install_game(&game, &nand).unwrap();
        // DLC does not start by itself.
        let id = 0x0005_000C_1017_6900;
        let path = "slc/rights/ticket/apps/0002/00000006.tik";
        let mut wrong = seed_ticket(&nand, path, id);
        sign(&mut wrong, "XS");
        wrong[0x1E6] ^= 1;
        fs::write(nand.join(path), &wrong).unwrap();
        install_game(&game_dump(&scratch, &format!("{id:016x}")), &nand).unwrap();
    }

    #[test]
    fn install_refuses_a_title_without_an_es_ticket() {
        let scratch = Scratch::new("install-no-ticket");
        let nand = init_in(&scratch, true);
        let error = install_game(&game_dump(&scratch, "0005000010176900"), &nand).unwrap_err();
        assert!(
            error.contains("no ticket for it (0005000010176900)"),
            "{error}"
        );
        assert!(!nand.join("mlc/usr/title/00050000/10176900").exists());
        assert!(
            !nand
                .join("slc/rights/ticket/apps/0008/00000002.tik")
                .exists()
        );

        // A shared ticket file without this title ID is also refused.
        let ticket = nand.join("slc/rights/ticket/apps/0008/00000002.tik");
        let other = vec![0; 0x2A4];
        fs::create_dir_all(ticket.parent().unwrap()).unwrap();
        fs::write(&ticket, &other).unwrap();
        let error = install_game(&game_dump(&scratch, "0005000010176900"), &nand).unwrap_err();
        assert!(
            error.contains("no ticket for it (0005000010176900)"),
            "{error}"
        );
        assert_eq!(fs::read(&ticket).unwrap(), other);
        assert!(!nand.join("mlc/usr/title/00050000/10176900").exists());
    }

    #[test]
    fn install_refuses_what_is_not_a_game_dump() {
        let scratch = Scratch::new("install-refuse");
        let nand = init_in(&scratch, true);
        let system = game_dump(&scratch, "0005001010047100");
        let error = install_game(&system, &nand).unwrap_err();
        assert!(error.contains("not a game"), "{error}");
        assert!(!nand.join("mlc/usr/title/00050010/10047100").exists());
    }

    #[test]
    fn install_adds_a_dump_that_has_no_tmd() {
        let scratch = Scratch::new("install-no-tmd");
        let nand = init_in(&scratch, true);
        seed_ticket(
            &nand,
            "slc/rights/ticket/apps/0008/00000002.tik",
            0x0005_0000_1017_6900,
        );
        let game = game_dump(&scratch, "0005000010176900");
        fs::remove_file(game.join("code/title.tmd")).unwrap();
        install_game(&game, &nand).unwrap();
        let title = nand.join("mlc/usr/title/00050000/10176900");
        assert!(title.join("code/game.rpx").is_file());
        let ticket = nand.join("slc/rights/ticket/apps/0008/00000002.tik");
        assert!(ticket.is_file());
        verify(&nand).unwrap();
    }

    #[test]
    fn sha256_matches_known_values() {
        assert_eq!(
            sha256::bytes(b""),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
        );
        assert_eq!(
            sha256::bytes(b"abc"),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        );
        let long = b"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
        assert_eq!(
            sha256::bytes(long),
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"
        );
        assert_eq!(
            sha256::bytes(&vec![b'a'; 1_000_000]),
            "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"
        );
    }

    #[test]
    fn json_round_trips() {
        let manifest = Manifest {
            from: "/dumps/with \"quotes\" and \\".into(),
            files: BTreeMap::from([
                ("mlc/a".into(), "00".into()),
                ("slc/b c".into(), "11".into()),
            ]),
            migrated: BTreeMap::from([(
                "mlc/x".into(),
                Migrated {
                    bundle: "menu".into(),
                    sha256: "22".into(),
                },
            )]),
            conflicts: BTreeMap::from([("migrated-conflicts/set/x".into(), "33".into())]),
        };
        let mut text = String::new();
        manifest.to_json().write(&mut text, 0);
        let parsed = Manifest::from_json(&json::parse(&text).unwrap(), LAYOUT).unwrap();
        assert_eq!(parsed, manifest);
        assert!(json::parse("{\"layout\": }").is_err());
        let newer =
            json::parse("{\"layout\": 3, \"seed\": {}, \"migrated\": {}, \"conflicts\": {}}")
                .unwrap();
        assert!(
            Manifest::from_json(&newer, LAYOUT)
                .unwrap_err()
                .contains("layout 3")
        );
    }

    #[test]
    fn init_seeds_the_volumes() {
        let scratch = Scratch::new("init");
        let nand = init_in(&scratch, true);
        let read = |path: &str| fs::read_to_string(nand.join(path)).unwrap();
        assert_eq!(read("mlc/sys/title/00050010/10040100/content/a.arc"), "arc");
        assert_eq!(read("slc/title/00050010/1000400a/code/coreinit.rpl"), "rpl");
        assert_eq!(
            read("slc/config/system.xml"),
            "<system><default_title_id type=\"hexBinary\" length=\"8\">0005001010040100</default_title_id></system>"
        );
        assert_eq!(
            read("slc/proc/prefs/cafe.xml"),
            "<cafe><initial_launch type=\"unsignedByte\">0</initial_launch></cafe>"
        );
        assert!(nand.join("slc/proc/prefs/caffeine.xml").is_file());
        assert_eq!(read("slc/rights/ticket/sys/1.tik"), "tik");
        for directory in [
            "mlc/usr/save/system/no_delete/pairing",
            "mlc/sys/config",
            "slc/rights/ticket",
            "slc/tmp",
            "slccmpt",
        ] {
            assert!(nand.join(directory).is_dir(), "{directory}");
        }
        // FPD creates the first account.
        assert!(is_empty_dir(&nand.join("mlc/usr/save/system/act")));
        assert!(
            nand.join("mlc/usr/save/00050010/10040100/user/common")
                .is_dir()
        );
        let eula = "mlc/sys/title/0005001b/10051000/code/app.xml";
        assert!(read(eula).contains(">10000015</app_type>"));
        let manifest = Manifest::load(&nand).unwrap();
        assert_eq!(
            manifest.files["mlc/sys/title/00050010/10040100/content/a.arc"],
            sha256::bytes(b"arc")
        );
        assert_eq!(manifest.files[eula], sha256::bytes(EULA_APP_XML.as_bytes()));
        assert!(!manifest.files.contains_key(MANIFEST));
        assert!(!nand.with_file_name("nand.partial").exists());
        assert_eq!(
            fs::metadata(&nand).unwrap().permissions().mode() & 0o777,
            0o700
        );
        verify(&nand).unwrap();
        // It is no place to seed again.
        let again = run(arguments(&[
            "init",
            "--from",
            scratch.path("dumps").to_str().unwrap(),
            nand.to_str().unwrap(),
        ]));
        assert!(again.unwrap_err().contains("already console storage"));
    }

    #[test]
    fn init_without_console_settings_writes_defaults() {
        let scratch = Scratch::new("defaults");
        let nand = init_in(&scratch, false);
        let cafe = fs::read_to_string(nand.join("slc/proc/prefs/cafe.xml")).unwrap();
        assert!(
            cafe.contains(
                "<language type=\"unsignedInt\" length=\"4\" access=\"777\">1</language>"
            )
        );
        assert!(cafe.contains(">49</cntry_reg>") && cafe.contains(">0</initial_launch>"));
    }

    #[test]
    fn init_refuses_a_directory_in_use_and_missing_dumps() {
        let scratch = Scratch::new("refuse");
        dumps(&scratch, true);
        scratch.write("full/file", "x");
        let from = scratch.path("dumps");
        let error = init(&from, &scratch.path("full")).unwrap_err();
        assert!(error.contains("not an empty directory"));
        let error = init(&scratch.path("nothing"), &scratch.path("nand")).unwrap_err();
        assert!(error.contains("no sys/title"));
        // An empty directory is fine.
        fs::create_dir_all(scratch.path("empty")).unwrap();
        init(&from, &scratch.path("empty")).unwrap();
        assert!(scratch.path("empty/mlc").is_dir());
    }

    #[test]
    fn concurrent_init_keeps_other_staging_directories() {
        let scratch = Scratch::new("concurrent-init");
        dumps(&scratch, true);
        scratch.write("nand.partial/sentinel", "keep");
        let from = scratch.path("dumps");
        let nand = scratch.path("nand");
        std::thread::scope(|scope| {
            let first = scope.spawn(|| init(&from, &nand));
            let second = init(&from, &nand);
            assert_ne!(first.join().unwrap().is_ok(), second.is_ok());
        });
        assert_eq!(scratch.read("nand.partial/sentinel"), "keep");
        verify(&nand).unwrap();
    }

    #[test]
    fn verify_tolerates_saves_and_rejects_changed_titles() {
        let scratch = Scratch::new("verify");
        let nand = init_in(&scratch, true);
        scratch.write(
            "nand/mlc/usr/save/00050010/1004a100/user/common/stadio.sav",
            "played",
        );
        fs::remove_file(nand.join("mlc/usr/save/00050010/1004a100/user/common/db/FFL_ODB.dat"))
            .unwrap();
        verify(&nand).unwrap();
        scratch.write(
            "nand/mlc/sys/title/00050010/10040100/content/a.arc",
            "patched",
        );
        assert_eq!(verify(&nand).unwrap_err(), "1 problem");
        fs::remove_dir(nand.join("slc/tmp")).unwrap();
        assert_eq!(verify(&nand).unwrap_err(), "2 problems");
    }

    const OS_TITLE: &str = "title/00050010/1000400a";
    const EULA_APP: &str = "mlc/sys/title/0005001b/10051000/code/app.xml";

    /// Turns the manifest into layout 1's, which listed the OS title on the MLC and had no app.xml
    /// for the EULA title, and returns the layout 2 one.
    fn downgrade_manifest(scratch: &Scratch) -> String {
        let text = scratch.read("nand/nand.json");
        let old = text
            .replace("\"layout\": 2", "\"layout\": 1")
            .replace("slc/title/", "mlc/sys/title/")
            .lines()
            .filter(|line| !line.contains(EULA_APP))
            .collect::<Vec<_>>()
            .join("\n")
            + "\n";
        assert!(!old.contains(EULA_APP) && text.contains(EULA_APP));
        scratch.write("nand/nand.json", &old);
        text
    }

    #[test]
    fn games_can_create_the_mii_database() {
        let scratch = Scratch::new("miis");
        dumps(&scratch, false);
        let nand = scratch.path("nand");
        fs::remove_dir_all(scratch.path("dumps/storage_mlc01/usr/save/00050010")).unwrap();
        init(&scratch.path("dumps"), &nand).unwrap();
        assert!(nand.join(MII_DATABASE).is_dir());
        // An older NAND gets it when it is brought up to date.
        fs::remove_dir_all(nand.join("mlc/usr/save/00050010")).unwrap();
        upgrade(&nand, None).unwrap();
        assert!(nand.join(MII_DATABASE).is_dir());
    }

    #[test]
    fn verify_says_how_to_get_the_mii_folder_and_leaves_it_to_the_runtime() {
        let scratch = Scratch::new("miis-verify");
        let nand = init_in(&scratch, true);
        verify(&nand).unwrap();
        let (database, common) = (nand.join(MII_DATABASE), nand.join(MII_DATABASE).join(".."));
        let common = fs::canonicalize(common).unwrap();
        fs::remove_dir_all(&database).unwrap();
        let problem = verify(&nand).unwrap_err();
        assert!(problem.contains("missing") && problem.contains("Start any game"));
        assert!(!database.exists());
        // Programs find it in any letter case.
        fs::create_dir(common.join("DB")).unwrap();
        verify(&nand).unwrap();
        fs::remove_dir(common.join("DB")).unwrap();
        // Neither a file nor a link that leads nowhere is one.
        fs::write(&database, "mine").unwrap();
        assert!(verify(&nand).unwrap_err().contains("in the way"));
        assert_eq!(fs::read_to_string(&database).unwrap(), "mine");
        fs::remove_file(&database).unwrap();
        std::os::unix::fs::symlink("nowhere", &database).unwrap();
        assert!(verify(&nand).unwrap_err().contains("in the way"));
        // With other problems it is one of several.
        fs::remove_dir_all(nand.join("slc/tmp")).unwrap();
        assert_eq!(verify(&nand).unwrap_err(), "2 problems");
    }

    #[test]
    fn upgrade_moves_the_os_title_to_the_slc() {
        let scratch = Scratch::new("upgrade");
        let nand = init_in(&scratch, true);
        let os = OS_TITLE;
        fs::create_dir_all(nand.join("mlc/sys/title/00050010")).unwrap();
        fs::rename(nand.join("slc").join(os), nand.join("mlc/sys").join(os)).unwrap();
        fs::remove_dir(nand.join("slccmpt")).unwrap();
        let eula = EULA_APP;
        fs::remove_file(nand.join(eula)).unwrap();
        let text = downgrade_manifest(&scratch);
        assert!(verify(&nand).unwrap_err().contains("nand upgrade"));

        run(arguments(&["upgrade", nand.to_str().unwrap()])).unwrap();
        assert_eq!(
            scratch.read("nand/slc/title/00050010/1000400a/code/coreinit.rpl"),
            "rpl"
        );
        assert!(!nand.join("mlc/sys").join(os).exists());
        assert!(nand.join("slccmpt").is_dir());
        assert_eq!(scratch.read(&format!("nand/{eula}")), EULA_APP_XML);
        assert_eq!(scratch.read("nand/nand.json"), text);
        verify(&nand).unwrap();
        upgrade(&nand, None).unwrap();
    }

    #[test]
    fn upgrade_adds_the_version_title() {
        let scratch = Scratch::new("version-title");
        let nand = init_in(&scratch, true);
        let version = "mlc/sys/title/00050010/10041100/content/version.bin";
        let version_app = "mlc/sys/title/00050010/10041100/code/app.xml";
        let applet_app = "mlc/sys/title/00050030/1001410a/code/app.xml";
        let eula_app = format!("mlc/sys/title/{EULA_TITLE}/code/app.xml");
        upgrade(&nand, None).unwrap();
        assert!(!nand.join(version).exists());

        scratch.write(
            "dumps/storage_mlc01/sys/title/00050010/10041100/content/version.bin",
            "VER",
        );
        scratch.write(
            "dumps/storage_mlc01/sys/title/00050010/10041100/code/app.xml",
            "<app><app_type>10000015</app_type></app>",
        );
        scratch.write(
            "dumps/storage_mlc01/sys/title/00050030/1001410a/code/app.xml",
            "<app><app_type>D0000017</app_type></app>",
        );
        scratch.write(
            &format!("dumps/storage_mlc01/sys/title/{EULA_TITLE}/code/app.xml"),
            "<app><app_type>1800001c</app_type></app>",
        );
        upgrade(&nand, None).unwrap();
        assert_eq!(scratch.read(&format!("nand/{version}")), "VER");
        assert_eq!(
            scratch.read(&format!("nand/{version_app}")),
            "<app><app_type>10000015</app_type></app>"
        );
        assert_eq!(
            scratch.read(&format!("nand/{applet_app}")),
            "<app><app_type>D0000017</app_type></app>"
        );
        assert_eq!(
            scratch.read(&format!("nand/{eula_app}")),
            "<app><app_type>1800001c</app_type></app>"
        );
        verify(&nand).unwrap();

        let saved = scratch.read("nand/nand.json");
        upgrade(&nand, None).unwrap();
        assert_eq!(scratch.read("nand/nand.json"), saved);
    }

    #[test]
    fn upgrade_reconciles_interrupted_title_copies_without_overwriting_changes() {
        let scratch = Scratch::new("interrupted-copy");
        let nand = init_in(&scratch, true);
        let rel = "sys/title/00050030/1001410a/code/app.xml";
        let dst = nand.join("mlc").join(rel);
        scratch.write(&format!("dumps/storage_mlc01/{rel}"), "complete");
        // Simulate abrupt termination before rename, without running the staging destructor.
        let abandoned = title::Staging::new(&nand.join("mlc/sys/title")).unwrap();
        fs::write(abandoned.path.join("file"), "part").unwrap();
        std::mem::forget(abandoned);
        let failed = stage_file(&dst, |file| {
            std::io::Write::write_all(file, b"part")?;
            Err(io::Error::other("interrupted"))
        });
        assert!(failed.is_err());
        assert!(!dst.exists());
        fs::write(&dst, "part").unwrap();
        assert!(upgrade(&nand, None).unwrap_err().contains("differ"));
        assert_eq!(fs::read_to_string(&dst).unwrap(), "part");
        assert!(verify(&nand).is_err());
        fs::write(&dst, "complete").unwrap();
        upgrade(&nand, None).unwrap();
        assert_eq!(
            Manifest::load(&nand).unwrap().files[&format!("mlc/{rel}")],
            sha256::bytes(b"complete")
        );
        verify(&nand).unwrap();
    }

    #[test]
    fn upgrade_repairs_synthetic_eula_even_when_version_title_already_exists() {
        let scratch = Scratch::new("repair-eula");
        let nand = init_in(&scratch, true);
        let eula_app = format!("mlc/sys/title/{EULA_TITLE}/code/app.xml");
        assert_eq!(scratch.read(&format!("nand/{eula_app}")), EULA_APP_XML);

        // Simulate a NAND that already received 00050010/10041100 from an earlier upgrade
        // while keeping the synthetic EULA app.xml (colliding app_type 10000015).
        scratch.write(
            "nand/mlc/sys/title/00050010/10041100/content/version.bin",
            "VER",
        );
        scratch.write(
            "nand/mlc/sys/title/00050010/10041100/code/app.xml",
            "<app><app_type>10000015</app_type></app>",
        );

        scratch.write(
            "full/storage_mlc01/sys/title/00050010/10041100/content/version.bin",
            "VER",
        );
        scratch.write(
            "full/storage_mlc01/sys/title/00050010/10041100/code/app.xml",
            "<app><app_type>10000015</app_type></app>",
        );
        scratch.write(
            &format!("full/storage_mlc01/sys/title/{EULA_TITLE}/code/app.xml"),
            "<app><app_type>1800001c</app_type></app>",
        );
        scratch.write(
            "full/storage_mlc01/sys/title/00050030/1001310a/code/app.xml",
            "<app><app_type>D0000002</app_type></app>",
        );

        upgrade(&nand, Some(&scratch.path("full"))).unwrap();
        assert_eq!(
            scratch.read(&format!("nand/{eula_app}")),
            "<app><app_type>1800001c</app_type></app>"
        );
        assert_eq!(
            scratch.read("nand/mlc/sys/title/00050030/1001310a/code/app.xml"),
            "<app><app_type>D0000002</app_type></app>"
        );
        verify(&nand).unwrap();
    }

    #[test]
    fn init_skips_synthetic_eula_when_version_title_exists() {
        let scratch = Scratch::new("init-version-title");
        dumps(&scratch, true);
        scratch.write(
            "dumps/storage_mlc01/sys/title/00050010/10041100/content/version.bin",
            "VER",
        );
        scratch.write(
            "dumps/storage_mlc01/sys/title/00050010/10041100/code/app.xml",
            "<app><app_type>10000015</app_type></app>",
        );
        let nand = scratch.path("nand");
        init(&scratch.path("dumps"), &nand).unwrap();
        assert!(!nand.join(EULA_APP).exists());
        verify(&nand).unwrap();
    }

    #[test]
    fn upgrade_finishes_a_run_that_stopped_before_saving() {
        let scratch = Scratch::new("resumed");
        let nand = init_in(&scratch, true);
        // The run moved the OS title and wrote the app.xml, then stopped.
        let text = downgrade_manifest(&scratch);

        upgrade(&nand, None).unwrap();
        assert_eq!(scratch.read("nand/nand.json"), text);
        verify(&nand).unwrap();
    }

    #[test]
    fn upgrade_refuses_a_title_in_both_places_or_incomplete() {
        let scratch = Scratch::new("ambiguous");
        let nand = init_in(&scratch, true);
        downgrade_manifest(&scratch);
        let rpl = "code/coreinit.rpl";
        scratch.write(&format!("nand/mlc/sys/{OS_TITLE}/{rpl}"), "rpl");
        let error = upgrade(&nand, None).unwrap_err();
        assert!(error.contains("both"), "{error}");

        fs::remove_dir_all(nand.join("mlc/sys").join(OS_TITLE)).unwrap();
        fs::remove_file(nand.join("slc").join(OS_TITLE).join(rpl)).unwrap();
        let error = upgrade(&nand, None).unwrap_err();
        assert!(error.contains(rpl), "{error}");
        Manifest::load_layout(&nand, 1).unwrap();
    }

    #[test]
    fn verify_refuses_a_tree_that_is_in_use() {
        let scratch = Scratch::new("locked");
        let nand = init_in(&scratch, true);
        let held = lock(&nand).unwrap();
        let saved = scratch.read("nand/nand.json");
        scratch.write("nand/nand.json", "manifest update in progress");
        assert!(verify(&nand).unwrap_err().contains("in use"));
        assert!(upgrade(&nand, None).unwrap_err().contains("in use"));
        assert!(migrate_in(&scratch, &nand).unwrap_err().contains("in use"));
        scratch.write("nand/nand.json", &saved);
        drop(held);
        verify(&nand).unwrap();
    }

    #[test]
    fn only_a_held_lock_reads_as_in_use() {
        let root = Path::new("nand");
        assert_eq!(
            lock_failure(root, &TryLockError::WouldBlock),
            "nand: the storage is in use by another process"
        );
        let failed = lock_failure(
            root,
            &TryLockError::Error(io::Error::other("no locks here")),
        );
        assert_eq!(
            failed,
            "nand: the storage cannot be locked because of the error \"no locks here\""
        );
    }

    #[test]
    #[expect(unsafe_code, reason = "pre_exec holds the child between fork and exec")]
    fn a_lock_ends_while_a_forked_child_shares_it() {
        use std::os::unix::process::CommandExt;
        use std::time::Duration;
        let scratch = Scratch::new("forked");
        fs::create_dir_all(scratch.path("nand")).unwrap();
        let held = lock(&scratch.path("nand")).unwrap();
        // The child holds a copy of every open file until it execs.
        let mut command = std::process::Command::new("true");
        // SAFETY: sleeping is async-signal-safe.
        unsafe {
            command.pre_exec(|| {
                std::thread::sleep(Duration::from_secs(1));
                Ok(())
            });
        }
        let child = std::thread::spawn(move || command.status().unwrap());
        std::thread::sleep(Duration::from_millis(200));
        drop(held);
        let relocked = lock(&scratch.path("nand"));
        assert!(child.join().unwrap().success());
        relocked.unwrap();
    }

    fn bundle_save(scratch: &Scratch, bundle: &str, path: &str, text: &str) {
        scratch.write(&format!("bundles/{bundle}/vol/storage_mlc01/{path}"), text);
    }

    const SAVE: &str = "usr/save/00050010/1004a100/user/common/stadio.sav";
    const ODB: &str = "usr/save/00050010/1004a100/user/common/db/FFL_ODB.dat";

    fn migrate_in(scratch: &Scratch, nand: &Path) -> Result<(), String> {
        migrate(&scratch.path("bundles"), nand)
    }

    fn tree_hashes(dir: &Path) -> Vec<(PathBuf, String)> {
        files_under(dir)
            .unwrap()
            .into_iter()
            .map(|path| {
                let hash = sha256::file(&path).unwrap();
                (path, hash)
            })
            .collect()
    }

    #[test]
    fn migrate_takes_changed_and_new_files_once() {
        let scratch = Scratch::new("migrate");
        let nand = init_in(&scratch, true);
        // Seed copies, one played save and a file the dumps never had.
        bundle_save(&scratch, "set", SAVE, "seed");
        bundle_save(&scratch, "set", ODB, "db");
        bundle_save(&scratch, "mii", SAVE, "played");
        bundle_save(
            &scratch,
            "menu",
            "usr/save/00050010/10040100/user/common/Barista.dat",
            "grid",
        );
        scratch.write("bundles/menu/vol/content/Layout.arc", "arc");
        scratch.write(
            "bundles/menu/vol/storage_mlc01/sys/title/0005001b/10042400/content/f.ttf",
            "font",
        );
        let before = tree_hashes(&scratch.path("bundles"));

        migrate_in(&scratch, &nand).unwrap();
        assert_eq!(scratch.read(&format!("nand/mlc/{SAVE}")), "played");
        assert_eq!(
            scratch.read("nand/mlc/usr/save/00050010/10040100/user/common/Barista.dat"),
            "grid"
        );
        assert_eq!(scratch.read(&format!("nand/mlc/{ODB}")), "db");
        let manifest = Manifest::load(&nand).unwrap();
        assert_eq!(manifest.migrated.len(), 2);
        assert_eq!(manifest.migrated[&format!("mlc/{SAVE}")].bundle, "mii");
        assert!(manifest.conflicts.is_empty());
        assert_eq!(tree_hashes(&scratch.path("bundles")), before);
        verify(&nand).unwrap();

        let saved = scratch.read("nand/nand.json");
        migrate_in(&scratch, &nand).unwrap();
        assert_eq!(scratch.read("nand/nand.json"), saved);
        assert_eq!(scratch.read(&format!("nand/mlc/{SAVE}")), "played");
    }

    #[test]
    fn migrate_keeps_other_copies_as_conflicts() {
        let scratch = Scratch::new("conflicts");
        let nand = init_in(&scratch, true);
        bundle_save(&scratch, "mii", SAVE, "older");
        bundle_save(&scratch, "set", SAVE, "newer");
        let old = File::options()
            .write(true)
            .open(scratch.path(&format!("bundles/mii/vol/storage_mlc01/{SAVE}")))
            .unwrap();
        old.set_modified(std::time::UNIX_EPOCH).unwrap();

        migrate_in(&scratch, &nand).unwrap();
        assert_eq!(scratch.read(&format!("nand/mlc/{SAVE}")), "newer");
        assert_eq!(
            scratch.read(&format!("nand/{CONFLICTS}/mii/{SAVE}")),
            "older"
        );
        let manifest = Manifest::load(&nand).unwrap();
        assert_eq!(manifest.migrated[&format!("mlc/{SAVE}")].bundle, "set");
        assert_eq!(manifest.conflicts.len(), 1);

        let saved = scratch.read("nand/nand.json");
        migrate_in(&scratch, &nand).unwrap();
        assert_eq!(scratch.read("nand/nand.json"), saved);
    }

    #[test]
    fn migrate_does_not_overwrite_a_file_a_program_changed() {
        let scratch = Scratch::new("live");
        let nand = init_in(&scratch, true);
        scratch.write(&format!("nand/mlc/{SAVE}"), "live");
        bundle_save(&scratch, "set", SAVE, "seed");
        bundle_save(&scratch, "mii", SAVE, "played");

        migrate_in(&scratch, &nand).unwrap();
        assert_eq!(scratch.read(&format!("nand/mlc/{SAVE}")), "live");
        assert_eq!(
            scratch.read(&format!("nand/{CONFLICTS}/mii/{SAVE}")),
            "played"
        );
        assert!(
            !scratch
                .path(&format!("nand/{CONFLICTS}/set/{SAVE}"))
                .exists()
        );
        assert!(Manifest::load(&nand).unwrap().migrated.is_empty());
    }

    #[test]
    fn migrate_replaces_an_empty_mii_database() {
        let scratch = Scratch::new("migrate-miis");
        let nand = init_in(&scratch, true);
        // As the runtime writes them when a title starts.
        let mut empty = vec![0; 0x43840];
        empty[..4].copy_from_slice(b"FFOC");
        empty[0x4383E..].copy_from_slice(&[0x85, 0x6D]);
        let mut hidden = vec![0; 0xAC00];
        hidden[4..2008].fill(0xFF);
        hidden[..4].copy_from_slice(b"FFHA");
        hidden[0xABFE..].copy_from_slice(&[0xA7, 0x7A]);
        for (name, data) in [("FFL_ODB.dat", empty), ("FFL_HDB.dat", hidden)] {
            fs::write(nand.join(MII_DATABASE).join(name), data).unwrap();
            let save = MII_DATABASE.strip_prefix("mlc/").unwrap();
            bundle_save(&scratch, "mk8", &format!("{save}/{name}"), "miis");
        }
        migrate_in(&scratch, &nand).unwrap();
        for name in ["FFL_ODB.dat", "FFL_HDB.dat"] {
            assert_eq!(
                fs::read(nand.join(MII_DATABASE).join(name)).unwrap(),
                b"miis"
            );
        }
        assert!(Manifest::load(&nand).unwrap().conflicts.is_empty());
    }

    #[test]
    fn migrate_leaves_installed_titles_alone() {
        let scratch = Scratch::new("titles");
        let title = "usr/title/00050000/10101010/content/data.bin";
        scratch.write(&format!("dumps/storage_mlc01/{title}"), "newer");
        let nand = init_in(&scratch, true);
        // A bundle made from an older dump, with a title the NAND does not have.
        bundle_save(&scratch, "game", title, "older");
        bundle_save(
            &scratch,
            "game",
            "usr/title/00050000/10202020/content/data.bin",
            "other",
        );

        migrate_in(&scratch, &nand).unwrap();
        assert_eq!(scratch.read(&format!("nand/mlc/{title}")), "newer");
        assert!(!nand.join("mlc/usr/title/00050000/10202020").exists());
        assert!(!nand.join(CONFLICTS).exists());
        assert!(Manifest::load(&nand).unwrap().migrated.is_empty());
        verify(&nand).unwrap();
    }

    #[test]
    fn migrate_needs_a_nand() {
        let scratch = Scratch::new("none");
        fs::create_dir_all(scratch.path("bundles")).unwrap();
        fs::create_dir_all(scratch.path("empty")).unwrap();
        assert!(migrate_in(&scratch, &scratch.path("empty")).is_err());
    }

    #[test]
    fn the_environment_picks_the_default_root() {
        let root = |data: &str, home: &str| root_in(Some(data.into()), Some(home.into()));
        assert_eq!(
            root("/data", "/home/user").unwrap(),
            Path::new("/data/rpxrecomp/nand")
        );
        assert_eq!(
            root("relative", "/home/user").unwrap(),
            Path::new("/home/user/.local/share/rpxrecomp/nand")
        );
        assert!(root("relative", "relative").is_err());
        assert!(root_in(None, None).is_err());
    }

    #[test]
    fn wrong_arguments_show_the_usage() {
        assert_eq!(run(arguments(&["init"])), Err(USAGE.into()));
        assert_eq!(run(arguments(&["frobnicate"])), Err(USAGE.into()));
        assert_eq!(run(arguments(&["verify", "a", "b"])), Err(USAGE.into()));
    }
}
