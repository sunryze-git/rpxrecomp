//! Restoring a save backup with the real program and the system's tar.

use std::fs;
use std::os::unix::fs::{MetadataExt, PermissionsExt, symlink};
use std::os::unix::process::ExitStatusExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Output};
use std::time::Duration;

const PROGRAM: &str = env!("CARGO_BIN_EXE_rpxrecomp");
const ID: &str = "0005000010101d00";
const SAVES: &str = "usr/save/00050000/10101d00";
const OTHER: &str = "usr/save/00050000/10101e00";

type Tree = Vec<(PathBuf, Option<Vec<u8>>)>;

struct Console(PathBuf);

impl Console {
    /// A storage with saves of two games, and a backup of the first from before its save changed.
    fn new(name: &str) -> Console {
        let console = Console(Path::new(env!("CARGO_TARGET_TMPDIR")).join(name));
        let _ = fs::remove_dir_all(&console.0);
        fs::create_dir_all(console.path("backups")).unwrap();
        console.write(SAVES, "user/80000001/save.dat", "old");
        console.write(SAVES, "user/common/shared", "both");
        console.write(SAVES, "meta/meta.xml", "<menu/>");
        console.write(OTHER, "user/80000001/save.dat", "other");
        console.write("usr/save/system", "act/account.dat", "account");
        console.archive("old.tar.gz", SAVES);
        console.write(SAVES, "user/80000001/save.dat", "current");
        console.write(SAVES, "user/80000001/later", "later");
        console
    }

    fn path(&self, path: &str) -> PathBuf {
        self.0.join(path)
    }

    fn mlc(&self, path: &str) -> PathBuf {
        self.path("nand/mlc").join(path)
    }

    fn write(&self, folder: &str, file: &str, text: &str) {
        let path = self.mlc(folder).join(file);
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(path, text).unwrap();
    }

    fn archive(&self, name: &str, folder: &str) {
        let status = Command::new("tar")
            .arg("-czf")
            .arg(self.path("backups").join(name))
            .arg("-C")
            .arg(self.path("nand/mlc"))
            .arg(folder)
            .status();
        assert!(status.unwrap().success());
    }

    /// Stands in for tar, with the real one as $TAR.
    fn fake_tar(&self, script: &str) {
        let path = self.path("bin/tar");
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(&path, format!("#!/bin/bash\n{script}\n")).unwrap();
        fs::set_permissions(&path, fs::Permissions::from_mode(0o755)).unwrap();
    }

    fn restore(&self, archive: &str) -> Command {
        let mut command = Command::new(PROGRAM);
        let real = Command::new("bash").args(["-c", "command -v tar"]).output();
        let real = String::from_utf8(real.unwrap().stdout).unwrap();
        let path = std::env::var("PATH").unwrap();
        command
            .env("TAR", real.trim())
            .env("CONSOLE", &self.0)
            .env("PATH", format!("{}:{path}", self.path("bin").display()))
            .args(["nand", "restore-save"])
            .arg(self.path("backups").join(archive))
            .arg(ID)
            .arg(self.path("backups/kept.tar.gz"))
            .arg(self.path("nand"));
        command
    }

    fn backups(&self) -> Vec<String> {
        let mut names: Vec<_> = fs::read_dir(self.path("backups"))
            .unwrap()
            .map(|entry| entry.unwrap().file_name().into_string().unwrap())
            .collect();
        names.sort();
        names
    }

    /// Fails to restore, and changes nothing below usr/save.
    fn refuses(&self, archive: &str, reason: &str) {
        let before = tree(&self.mlc("usr/save"));
        let output = self.restore(archive).output().unwrap();
        assert!(
            !output.status.success() && errors(&output).contains(reason),
            "{}",
            errors(&output)
        );
        assert_eq!(tree(&self.mlc("usr/save")), before);
        assert!(!self.path("backups/kept.tar.gz").exists());
        assert!(!self.path("backups/kept.tar.gz.partial").exists());
    }
}

impl Drop for Console {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn errors(output: &Output) -> String {
    String::from_utf8_lossy(&output.stderr).into_owned()
}

/// Every file with its contents, and every folder.
fn tree(folder: &Path) -> Tree {
    let mut entries = Vec::new();
    for entry in fs::read_dir(folder).unwrap() {
        let path = entry.unwrap().path();
        if path.is_dir() {
            entries.extend(tree(&path));
            entries.push((path, None));
        } else {
            let data = fs::read(&path).unwrap();
            entries.push((path, Some(data)));
        }
    }
    entries.sort();
    entries
}

#[test]
fn restoring_replaces_the_saves_of_one_game_and_can_be_undone() {
    let console = Console::new("saves-restore");
    let current = tree(&console.mlc(SAVES));
    let others = (
        tree(&console.mlc(OTHER)),
        tree(&console.mlc("usr/save/system")),
    );
    assert!(console.restore("old.tar.gz").status().unwrap().success());
    let save = |file: &str| fs::read_to_string(console.mlc(SAVES).join(file)).unwrap();
    assert_eq!(save("user/80000001/save.dat"), "old");
    assert_eq!(save("user/common/shared"), "both");
    assert_eq!(save("meta/meta.xml"), "<menu/>");
    assert!(!console.mlc(SAVES).join("user/80000001/later").exists());
    assert_eq!(
        fs::read_dir(console.mlc("usr/save/00050000"))
            .unwrap()
            .count(),
        2
    );
    assert_eq!(console.backups(), ["kept.tar.gz", "old.tar.gz"]);

    // The backup from before is one like any other. A second one never replaces it.
    let restored = tree(&console.mlc(SAVES));
    let output = console.restore("old.tar.gz").output().unwrap();
    assert!(!output.status.success() && errors(&output).contains("exists already"));
    assert_eq!(tree(&console.mlc(SAVES)), restored);
    fs::rename(
        console.path("backups/kept.tar.gz"),
        console.path("backups/undo.tar.gz"),
    )
    .unwrap();
    assert!(console.restore("undo.tar.gz").status().unwrap().success());
    assert_eq!(tree(&console.mlc(SAVES)), current);
    assert_eq!(
        (
            tree(&console.mlc(OTHER)),
            tree(&console.mlc("usr/save/system"))
        ),
        others
    );
}

#[test]
fn a_backup_of_every_game_restores_one() {
    let console = Console::new("saves-all");
    console.archive("all.tar.gz", "usr/save");
    let current = tree(&console.mlc(SAVES));
    console.write(OTHER, "user/80000001/save.dat", "changed");
    // Without current saves there is nothing to back up.
    fs::remove_dir_all(console.mlc(SAVES)).unwrap();
    assert!(console.restore("all.tar.gz").status().unwrap().success());
    assert_eq!(tree(&console.mlc(SAVES)), current);
    assert_eq!(
        fs::read(console.mlc(OTHER).join("user/80000001/save.dat")).unwrap(),
        b"changed"
    );
    assert_eq!(console.backups(), ["all.tar.gz", "old.tar.gz"]);
}

#[test]
fn a_backup_that_does_not_fit_changes_nothing() {
    let console = Console::new("saves-refused");
    console.refuses("missing.tar.gz", "No such file");
    console.archive("other.tar.gz", OTHER);
    console.refuses("other.tar.gz", "damaged or has no saves");

    // Cut off anywhere, also where every file is complete already.
    let whole = fs::read(console.path("backups/old.tar.gz")).unwrap();
    for cut in [0, 1, whole.len() / 2, whole.len() - 1] {
        fs::write(console.path("backups/cut.tar.gz"), &whole[..cut]).unwrap();
        console.refuses("cut.tar.gz", "damaged");
    }

    let secret = console.path("secret");
    fs::write(&secret, "secret").unwrap();
    let kept = console.path("kept-saves");
    fs::rename(console.mlc(SAVES), &kept).unwrap();
    let link = console.mlc(SAVES).join("user/link");
    fs::create_dir_all(link.parent().unwrap()).unwrap();
    symlink(&secret, &link).unwrap();
    console.archive("link.tar.gz", SAVES);
    fs::remove_file(&link).unwrap();
    console.archive("empty.tar.gz", SAVES);
    console.write(SAVES, "user/a", "a");
    fs::hard_link(
        console.mlc(SAVES).join("user/a"),
        console.mlc(SAVES).join("user/b"),
    )
    .unwrap();
    console.archive("hard.tar.gz", SAVES);
    // A name that leads out of the save's folder.
    let status = Command::new("tar")
        .arg("-czPf")
        .arg(console.path("backups/outside.tar.gz"))
        .arg("-C")
        .arg(console.path("nand/mlc"))
        .arg(format!("--transform=s,.*,{SAVES}/../../../../../escaped,"))
        .arg(format!("{SAVES}/user/a"))
        .status();
    assert!(status.unwrap().success());
    fs::remove_dir_all(console.mlc(SAVES)).unwrap();
    fs::rename(&kept, console.mlc(SAVES)).unwrap();
    console.refuses("link.tar.gz", "not a plain file");
    console.refuses("hard.tar.gz", "not a plain file");
    console.refuses("empty.tar.gz", "empty");
    console.refuses("outside.tar.gz", "damaged");
    assert!(!console.path("escaped").exists() && !console.path("nand/escaped").exists());
    assert_eq!(fs::read_to_string(&secret).unwrap(), "secret");
}

#[test]
fn a_failed_backup_of_the_current_saves_changes_nothing() {
    let console = Console::new("saves-backup-fails");
    console.fake_tar(r#"[ "$1" = -xzf ] && exec "$TAR" "$@"; echo half >"$2"; exit 1"#);
    console.refuses("old.tar.gz", "could not be backed up");
}

#[test]
fn the_backup_of_the_current_saves_is_no_part_of_them() {
    let console = Console::new("saves-kept-inside");
    let before = tree(&console.mlc("usr/save"));
    let refuses = |folder: PathBuf| {
        let output = Command::new(PROGRAM)
            .args(["nand", "restore-save"])
            .arg(console.path("backups/old.tar.gz"))
            .arg(ID)
            .arg(folder.join("kept.tar.gz"))
            .arg(console.path("nand"))
            .output()
            .unwrap();
        assert!(!output.status.success() && errors(&output).contains("among the saves"));
        assert_eq!(tree(&console.mlc("usr/save")), before);
    };
    for folder in [SAVES, OTHER, "usr/save/00050000"] {
        refuses(console.mlc(folder));
    }
    // Also when a link leads to saves that are kept elsewhere.
    let games = console.path("games");
    fs::rename(console.mlc("usr/save/00050000"), &games).unwrap();
    symlink(&games, console.mlc("usr/save/00050000")).unwrap();
    refuses(games.join("10101d00/user"));
    // Beside the save is the staging folder, which moves too.
    refuses(games);
}

/// tar would write the backup into the save that is then removed.
#[test]
fn a_link_in_the_place_of_the_backup_is_not_followed() {
    let console = Console::new("saves-linked-partial");
    let save = console.mlc(SAVES).join("user/80000001/save.dat");
    symlink(&save, console.path("backups/kept.tar.gz.partial")).unwrap();
    assert!(console.restore("old.tar.gz").status().unwrap().success());
    let kept = console.path("backups/kept.tar.gz");
    assert!(kept.symlink_metadata().unwrap().is_file());
    fs::rename(kept, console.path("backups/before.tar.gz")).unwrap();
    assert!(console.restore("before.tar.gz").status().unwrap().success());
    assert_eq!(fs::read_to_string(save).unwrap(), "current");
}

#[test]
fn folders_without_files_are_replaced_without_a_backup() {
    let console = Console::new("saves-only-folders");
    fs::remove_dir_all(console.mlc(SAVES)).unwrap();
    fs::create_dir_all(console.mlc(SAVES).join("user/80000001")).unwrap();
    assert!(console.restore("old.tar.gz").status().unwrap().success());
    assert!(console.mlc(SAVES).join("user/80000001/save.dat").is_file());
    assert_eq!(console.backups(), ["old.tar.gz"]);
}

/// A game that starts and saves between the backup and the replacement would lose that progress.
#[test]
fn no_program_can_use_the_storage_during_a_restore() {
    let console = Console::new("saves-locked");
    console.fake_tar(
        r#"flock -n "$CONSOLE/nand/.lock" true && echo free >>"$CONSOLE/log" || echo held >>"$CONSOLE/log"
"$TAR" "$@"; result=$?
flock -n "$CONSOLE/nand/.lock" true && echo free >>"$CONSOLE/log"
exit $result"#,
    );
    assert!(console.restore("old.tar.gz").status().unwrap().success());
    assert_eq!(
        fs::read_to_string(console.path("log")).unwrap(),
        "held\nheld\n"
    );

    // And a running one keeps its saves.
    fs::remove_file(console.path("backups/kept.tar.gz")).unwrap();
    let running = fs::File::open(console.path("nand/.lock")).unwrap();
    running.lock().unwrap();
    console.refuses("old.tar.gz", "in use");
}

/// Killed while tar works or right after it, on the way to the exchange.
#[test]
fn a_restore_killed_before_the_exchange_keeps_the_old_saves() {
    let console = Console::new("saves-killed-before");
    let current = tree(&console.mlc(SAVES));
    for step in ["-xzf", "-czf"] {
        for script in [
            r#"kill -9 $PPID; sleep 5"#,
            r#""$TAR" "$@"; kill -9 $PPID; sleep 5"#,
        ] {
            console.fake_tar(&format!(
                r#"[ "$1" = {step} ] || exec "$TAR" "$@"; {script}"#
            ));
            let status = console.restore("old.tar.gz").status().unwrap();
            assert_eq!(status.signal(), Some(9));
            assert_eq!(tree(&console.mlc(SAVES)), current, "{step}: {script}");
            assert!(!console.path("backups/kept.tar.gz").exists());
        }
    }
    fs::remove_file(console.path("bin/tar")).unwrap();
    assert!(console.restore("old.tar.gz").status().unwrap().success());
}

/// Killed at the first sight of the restored folder, while the old one goes.
#[test]
fn a_restore_killed_after_the_exchange_has_the_new_saves() {
    let console = Console::new("saves-killed-after");
    let old = tree(&console.mlc(SAVES));
    let new = {
        fs::rename(console.mlc(SAVES), console.path("aside")).unwrap();
        console.write(SAVES, "user/80000001/save.dat", "new");
        console.archive("new.tar.gz", SAVES);
        let new = tree(&console.mlc(SAVES));
        fs::remove_dir_all(console.mlc(SAVES)).unwrap();
        fs::rename(console.path("aside"), console.mlc(SAVES)).unwrap();
        new
    };
    // It takes a while to remove these.
    for n in 0..3000 {
        console.write(SAVES, &format!("user/80000001/{n}"), "current");
    }
    let folder = || fs::metadata(console.mlc(SAVES)).unwrap().ino();
    let before = folder();
    let mut child = console.restore("new.tar.gz").spawn().unwrap();
    while folder() == before {
        assert!(
            child.try_wait().unwrap().is_none(),
            "ended without a restore"
        );
    }
    child.kill().unwrap();
    assert_eq!(child.wait().unwrap().signal(), Some(9));
    assert_eq!(tree(&console.mlc(SAVES)), new);
    let left = fs::read_dir(console.mlc("usr/save/00050000")).unwrap();
    assert_eq!(left.count(), 3, "the old folder was already gone");
    // What it replaced is in the backup, and the next restore clears the rest.
    fs::rename(
        console.path("backups/kept.tar.gz"),
        console.path("backups/undo.tar.gz"),
    )
    .unwrap();
    assert!(console.restore("undo.tar.gz").status().unwrap().success());
    let undone = tree(&console.mlc(SAVES));
    assert!(old.iter().all(|entry| undone.contains(entry)) && undone.len() == old.len() + 3000);
    let left = fs::read_dir(console.mlc("usr/save/00050000")).unwrap();
    assert_eq!(left.count(), 2);
}

/// And at any other time.
#[test]
fn a_killed_restore_leaves_the_old_or_the_new_saves() {
    let console = Console::new("saves-killed");
    for n in 0..300 {
        console.write(SAVES, &format!("user/80000001/{n}"), "old");
    }
    console.archive("old.tar.gz", SAVES);
    let old = tree(&console.mlc(SAVES));
    for n in 0..300 {
        console.write(SAVES, &format!("user/80000001/{n}"), "current");
    }
    console.archive("current.tar.gz", SAVES);
    let current = tree(&console.mlc(SAVES));
    let (mut kept, mut replaced) = (0, 0);
    for step in 0..60 {
        let mut child = console.restore("old.tar.gz").spawn().unwrap();
        std::thread::sleep(Duration::from_micros(step * 1000));
        let _ = child.kill();
        child.wait().unwrap();
        let found = tree(&console.mlc(SAVES));
        if found == current {
            kept += 1;
        } else {
            assert_eq!(found, old, "killed after {step} ms");
            replaced += 1;
            // What it replaced is in the backup, whether or not the old folder is gone.
            let _ = fs::remove_file(console.path("backups/old-kept.tar.gz"));
            fs::rename(
                console.path("backups/kept.tar.gz"),
                console.path("backups/old-kept.tar.gz"),
            )
            .unwrap();
            assert!(
                console
                    .restore("old-kept.tar.gz")
                    .status()
                    .unwrap()
                    .success()
            );
            assert_eq!(tree(&console.mlc(SAVES)), current);
        }
        let _ = fs::remove_file(console.path("backups/kept.tar.gz"));
    }
    eprintln!("{kept} kept the old saves, {replaced} have the new ones");
    // The next one works, and clears what the others left.
    assert!(console.restore("old.tar.gz").status().unwrap().success());
    assert_eq!(tree(&console.mlc(SAVES)), old);
    assert_eq!(
        fs::read_dir(console.mlc("usr/save/00050000"))
            .unwrap()
            .count(),
        2
    );
}

#[test]
fn lists_the_backups_of_a_game_by_their_contents() {
    let console = Console::new("saves-list");
    console.archive("All saves.tar.gz", "usr/save");
    console.archive("Another name.tar.gz", SAVES);
    console.archive("old name.tar.gz", OTHER);
    fs::write(console.path("backups/broken.tar.gz"), "no archive").unwrap();
    fs::write(console.path("backups/x.tar.gz.partial"), "").unwrap();
    let list = |id: &str| {
        let output = Command::new(PROGRAM)
            .args(["nand", "backups"])
            .arg(console.path("backups"))
            .arg(id)
            .output()
            .unwrap();
        assert!(output.status.success() && errors(&output).contains("broken.tar.gz"));
        String::from_utf8(output.stdout).unwrap()
    };
    assert_eq!(
        list(ID),
        "all\tAll saves.tar.gz\ngame\tAnother name.tar.gz\ngame\told.tar.gz\n"
    );
    assert_eq!(
        list("0005000010101E00"),
        "all\tAll saves.tar.gz\ngame\told name.tar.gz\n"
    );
    assert_eq!(list("0005000010101f00"), "");
}
