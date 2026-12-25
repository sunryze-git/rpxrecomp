//! `rpxrecomp nand backups` and `restore-save`: finds the save backups of a title and puts one back.
//! A backup is what Cafe makes: a `.tar.gz` of `usr/save` or of one title's folder in it.

use super::{lock, sync_dir, sync_file_system};
use crate::title;
use std::fs::{self, File};
use std::io::{BufRead, BufReader, ErrorKind};
use std::os::unix::fs::MetadataExt;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

/// A title's save folder on the MLC, which is also its name in a backup.
fn save_folder(id: &str) -> Result<String, String> {
    if id.len() != 16 || !id.bytes().all(|c| c.is_ascii_hexdigit()) {
        return Err(format!("{id}: not a title ID"));
    }
    let id = id.to_ascii_lowercase();
    Ok(format!("usr/save/{}/{}", &id[..8], &id[8..]))
}

/// The system's tar, which ends with this process: one that went on would write where the next restore cleans.
fn tar() -> Command {
    let mut tar = Command::new("tar");
    tar.env_remove("TAR_OPTIONS").stdin(Stdio::null());
    // SAFETY: prctl is async-signal-safe.
    unsafe {
        tar.pre_exec(|| {
            if libc::prctl(libc::PR_SET_PDEATHSIG, libc::SIGKILL) == 0 {
                Ok(())
            } else {
                Err(std::io::Error::last_os_error())
            }
        });
    }
    tar
}

fn failed(path: &Path) -> impl Fn(std::io::Error) -> String + '_ {
    move |e| format!("{}: {e}", path.display())
}

/// Prints a line for each backup in `folder` that holds saves of the title: `game` or `all` for what it
/// is a backup of, a tab and the file name.
pub(super) fn backups(folder: &Path, id: &str) -> Result<(), String> {
    let member = save_folder(id)?;
    let folder = fs::canonicalize(folder).map_err(failed(folder))?;
    for path in title::list(&folder).map_err(failed(&folder))? {
        let Some(name) = path.file_name().and_then(|name| name.to_str()) else {
            continue;
        };
        if !name.ends_with(".tar.gz") || name.contains(char::is_control) || !path.is_file() {
            continue;
        }
        match scope(&path, &member) {
            Ok(Some(scope)) => println!("{scope}\t{name}"),
            Ok(None) => {}
            Err(e) => eprintln!("{e}"),
        }
    }
    Ok(())
}

/// Whether an archive is a backup of this title or of every title with saves of this one.
fn scope(archive: &Path, member: &str) -> Result<Option<&'static str>, String> {
    let mut child = tar()
        .arg("-tzf")
        .arg(archive)
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .spawn()
        .map_err(|e| format!("tar: {e}"))?;
    let inside = format!("{member}/");
    let mut found = None;
    // A backup starts with the folder it is of, so one of another title needs no further reading.
    let mut other = false;
    let output = BufReader::new(child.stdout.take().ok_or("tar: no output")?);
    for (index, line) in output.split(b'\n').enumerate() {
        let line = line.map_err(failed(archive))?;
        if line.starts_with(inside.as_bytes()) {
            found = Some(if index == 0 { "game" } else { "all" });
            break;
        }
        if index == 0 && line != b"usr/save/" {
            other = true;
            break;
        }
    }
    if found.is_some() || other {
        let _ = child.kill();
        let _ = child.wait();
        return Ok(found);
    }
    let status = child.wait().map_err(failed(archive))?;
    if status.success() {
        Ok(None)
    } else {
        Err(format!("{}: this backup cannot be read", archive.display()))
    }
}

/// Replaces the saves of a title with those in `archive`, after backing up the current ones to `kept`.
/// The lock is held throughout, so no program changes a save between its backup and its replacement.
/// An error leaves the current saves in place.
pub(super) fn restore(archive: &Path, id: &str, kept: &Path, root: &Path) -> Result<(), String> {
    let member = save_folder(id)?;
    let archive = &fs::canonicalize(archive).map_err(failed(archive))?;
    let _lock = lock(root)?;
    let mlc = root.join("mlc");
    let saves = mlc.join(&member);
    let current = saves.symlink_metadata().is_ok();
    // A backup of anything but plain files could not be restored, and without files there is nothing to keep.
    let files = if current { plain_files(&saves)? } else { 0 };
    if let Some(parent) = saves.parent() {
        title::remove_abandoned(parent).map_err(failed(parent))?;
    }
    let staging = title::Staging::new(&saves).map_err(failed(&saves))?;
    unpack(archive, &member, &staging.path)?;
    sync_file_system(&staging.path).map_err(failed(&staging.path))?;
    if files > 0 {
        back_up(&mlc, &member, kept)?;
    }
    replace(staging, &saves, current)?;
    println!("{}: restored {id}", root.display());
    Ok(())
}

fn unpack(archive: &Path, member: &str, to: &Path) -> Result<(), String> {
    let strip = format!("--strip-components={}", member.split('/').count());
    let status = tar()
        .arg("-xzf")
        .arg(archive)
        .arg("-C")
        .arg(to)
        .args([&strip, "--no-same-owner", "--no-same-permissions", member])
        .status()
        .map_err(|e| format!("tar: {e}"))?;
    if !status.success() {
        return Err(format!(
            "{}: this backup is damaged or has no saves of this game",
            archive.display()
        ));
    }
    if plain_files(to)? == 0 {
        return Err(format!("{}: this backup is empty", archive.display()));
    }
    Ok(())
}

/// Counts the files in a save folder. A link could lead a program out of the console storage.
fn plain_files(path: &Path) -> Result<usize, String> {
    let info = path.symlink_metadata().map_err(failed(path))?;
    if info.is_dir() {
        let entries = title::list(path).map_err(failed(path))?;
        return entries.iter().map(|entry| plain_files(entry)).sum();
    }
    if info.is_file() && info.nlink() == 1 {
        return Ok(1);
    }
    Err(format!(
        "{}: the saves hold a link or something else that is not a plain file",
        path.display()
    ))
}

/// Archives the current saves. The file has its name only once it is complete and on the disk.
fn back_up(mlc: &Path, member: &str, kept: &Path) -> Result<(), String> {
    let parent = kept.parent().filter(|path| !path.as_os_str().is_empty());
    let parent = parent.unwrap_or(Path::new("."));
    let parent = fs::canonicalize(parent).map_err(failed(parent))?;
    let kept = parent.join(kept.file_name().ok_or("the backup needs a file name")?);
    // There it could go with the folder that the restore replaces, or with the staging folder beside that one.
    // A link can lead to both elsewhere.
    for saves in [mlc.join("usr/save"), mlc.join(member).join("..")] {
        if parent.starts_with(fs::canonicalize(&saves).map_err(failed(&saves))?) {
            return Err(format!(
                "{}: the backup cannot be among the saves",
                kept.display()
            ));
        }
    }
    if kept.symlink_metadata().is_ok() {
        return Err(format!("{}: this file exists already", kept.display()));
    }
    let mut partial = kept.clone().into_os_string();
    partial.push(".partial");
    let partial = PathBuf::from(partial);
    // Left by a run that died. tar would write through it if it is a link.
    match fs::remove_file(&partial) {
        Err(e) if e.kind() != ErrorKind::NotFound => return Err(failed(&partial)(e)),
        _ => {}
    }
    let write = || {
        File::create_new(&partial).map_err(failed(&partial))?;
        let status = tar()
            .arg("-czf")
            .arg(&partial)
            .arg("-C")
            .arg(mlc)
            .arg(member)
            .status()
            .map_err(|e| format!("tar: {e}"))?;
        if !status.success() {
            return Err(format!(
                "{}: the current saves could not be backed up",
                kept.display()
            ));
        }
        File::open(&partial)
            .and_then(|file| file.sync_all())
            .and_then(|()| fs::rename(&partial, &kept))
            .and_then(|()| sync_dir(&parent))
            .map_err(failed(&kept))
    };
    write().inspect_err(|_| {
        let _ = fs::remove_file(&partial);
    })
}

/// Puts the staged folder in place in one step. The old one goes only when that is on the disk.
fn replace(staging: title::Staging, saves: &Path, current: bool) -> Result<(), String> {
    let parent = saves.parent().unwrap_or(saves);
    if !current {
        staging.publish(saves).map_err(failed(saves))?;
        return sync_dir(parent).or_else(|e| {
            eprintln!("{}: {e}", saves.display());
            Ok(())
        });
    }
    staging.exchange(saves).map_err(failed(saves))?;
    if let Err(e) = sync_dir(parent) {
        // Without a way back the restored saves stay, which are complete too.
        if staging.exchange(saves).is_ok() {
            return Err(failed(saves)(e));
        }
        eprintln!("{}: {e}", saves.display());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn saves(name: &str) -> (title::Staging, PathBuf) {
        let scratch = title::Staging::new(&std::env::temp_dir().join(name)).unwrap();
        let saves = scratch.path.join("saves/game");
        fs::create_dir_all(&saves).unwrap();
        fs::write(saves.join("file"), "old").unwrap();
        (scratch, saves)
    }

    fn staged(saves: &Path) -> title::Staging {
        let staging = title::Staging::new(saves).unwrap();
        fs::write(staging.path.join("file"), "new").unwrap();
        staging
    }

    #[test]
    fn a_failed_exchange_keeps_the_old_saves() {
        let (_scratch, saves) = saves("exchange");
        let staging = staged(&saves);
        fs::remove_dir_all(&staging.path).unwrap();
        replace(staging, &saves, true).unwrap_err();
        assert_eq!(fs::read_to_string(saves.join("file")).unwrap(), "old");
    }

    #[test]
    fn the_old_saves_go_after_the_exchange() {
        let (_scratch, saves) = saves("replaced");
        replace(staged(&saves), &saves, true).unwrap();
        assert_eq!(fs::read_to_string(saves.join("file")).unwrap(), "new");
        assert_eq!(title::list(saves.parent().unwrap()).unwrap().len(), 1);
    }

    #[test]
    fn a_title_id_names_one_folder() {
        assert_eq!(
            save_folder("0005000010101D00").unwrap(),
            "usr/save/00050000/10101d00"
        );
        for wrong in [
            "",
            "00050000/10101d0",
            "0005000010101d0",
            "../../../../../..",
        ] {
            save_folder(wrong).unwrap_err();
        }
    }
}
