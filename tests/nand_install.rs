use std::fs;
use std::path::Path;
use std::process::Command;

const PROGRAM: &str = env!("CARGO_BIN_EXE_rpxrecomp");
const TITLE: &str = "mlc/usr/title/00050000/10176900";

fn write(path: &Path, bytes: &[u8]) {
    fs::create_dir_all(path.parent().unwrap()).unwrap();
    fs::write(path, bytes).unwrap();
}

fn run(arguments: &[&Path]) {
    assert!(
        Command::new(PROGRAM)
            .arg("nand")
            .args(arguments)
            .status()
            .unwrap()
            .success()
    );
}

/// A console storage with a ticket for the game, and the game's dump without its program.
fn console(dumps: &Path, game: &Path, nand: &Path) {
    write(
        &dumps.join("storage_mlc01/sys/title/00050010/10040100/content/a"),
        b"a",
    );
    run(&[Path::new("init"), Path::new("--from"), dumps, nand]);
    let mut ticket = vec![0; 0x2A4];
    ticket[0x1DC..0x1E4].copy_from_slice(&0x0005_0000_1017_6900u64.to_be_bytes());
    write(
        &nand.join("slc/rights/ticket/apps/0008/00000002.tik"),
        &ticket,
    );
    write(
        &game.join("code/app.xml"),
        b"<app><title_id>0005000010176900</title_id></app>",
    );
}

/// A replacement whose record cannot be written keeps the installed version and its record.
#[test]
fn a_full_disk_keeps_the_installed_version() {
    let scratch = Path::new(env!("CARGO_TARGET_TMPDIR")).join("nand-install");
    let _ = fs::remove_dir_all(&scratch);
    let (dumps, game, nand) = (
        scratch.join("dumps"),
        scratch.join("game"),
        scratch.join("nand"),
    );
    console(&dumps, &game, &nand);
    write(&game.join("code/game.rpx"), b"old");
    run(&[Path::new("install"), &game, &nand]);
    let record = fs::read(nand.join("nand.json")).unwrap();

    write(&game.join("code/game.rpx"), b"new");
    for n in 0..200 {
        write(&game.join(format!("content/{n}")), b"new");
    }
    // Every file fits except the new record.
    let status = Command::new("bash")
        .args([
            "-c",
            "trap '' XFSZ; ulimit -f 16; exec \"$@\"",
            "bash",
            PROGRAM,
        ])
        .args(["nand", "install"])
        .args([&game, &nand])
        .status()
        .unwrap();
    assert!(!status.success());
    assert_eq!(
        fs::read(nand.join(TITLE).join("code/game.rpx")).unwrap(),
        b"old"
    );
    assert_eq!(fs::read(nand.join("nand.json")).unwrap(), record);
    assert_eq!(
        fs::read_dir(nand.join("mlc/usr/title/00050000"))
            .unwrap()
            .count(),
        1
    );

    run(&[Path::new("install"), &game, &nand]);
    assert_eq!(
        fs::read(nand.join(TITLE).join("code/game.rpx")).unwrap(),
        b"new"
    );
    let record = fs::read_to_string(nand.join("nand.json")).unwrap();
    assert!(record.contains(&format!("{TITLE}/content/199")));
    fs::remove_dir_all(&scratch).unwrap();
}

#[test]
fn a_link_in_a_title_is_not_installed() {
    use std::os::unix::fs::symlink;
    let scratch = Path::new(env!("CARGO_TARGET_TMPDIR")).join("nand-install-links");
    let _ = fs::remove_dir_all(&scratch);
    let (dumps, game, nand) = (
        scratch.join("dumps"),
        scratch.join("game"),
        scratch.join("nand"),
    );
    console(&dumps, &game, &nand);
    write(&game.join("code/game.rpx"), b"old");
    write(&scratch.join("private/key"), b"secret");
    fs::create_dir(game.join("content")).unwrap();
    let link = game.join("content/key");
    symlink(scratch.join("private/key"), &link).unwrap();
    let output = Command::new(PROGRAM)
        .args(["nand", "install"])
        .args([&game, &nand])
        .output()
        .unwrap();
    assert!(!output.status.success());
    let error = String::from_utf8_lossy(&output.stderr);
    assert!(error.contains("content/key"), "{error}");
    assert!(!nand.join(TITLE).exists());

    // The folder chosen can be a link.
    fs::remove_file(&link).unwrap();
    let chosen = scratch.join("chosen");
    symlink(&game, &chosen).unwrap();
    run(&[Path::new("install"), &chosen, &nand]);
    assert!(nand.join(TITLE).join("code/game.rpx").is_file());
    fs::remove_dir_all(&scratch).unwrap();
}
