//! CLI bindings for console operations and the standalone runtime.
use rpxrecomp::{
    package,
    platform::{self, Console},
};
use std::env;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::Command;

pub const TITLE_USAGE: &str = "usage: rpxrecomp title list [--nand <dir>]
       rpxrecomp title build <game-id> [--nand <dir>] [--out <build-root>]
       rpxrecomp title import <title-dir> [--nand <dir>] [--out <build-root>]";

pub fn title(mut args: impl Iterator<Item = String>) -> Result<(), String> {
    let operation = args.next().ok_or(TITLE_USAGE)?;
    let mut nand = None;
    let mut output = None;
    let mut value = None;
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--nand" if nand.is_none() => {
                nand = Some(PathBuf::from(args.next().ok_or(TITLE_USAGE)?))
            }
            "--out" if output.is_none() && operation != "list" => {
                output = Some(PathBuf::from(args.next().ok_or(TITLE_USAGE)?))
            }
            _ if !arg.starts_with('-') && value.is_none() => value = Some(arg),
            _ => return Err(TITLE_USAGE.into()),
        }
    }
    let console = Console::open(nand, output)?;
    match (operation.as_str(), value.as_deref()) {
        ("list", None) => {
            for id in console.games()? {
                println!("{id:016x}");
            }
            Ok(())
        }
        ("build", Some(id)) if id.len() == 16 && id.bytes().all(|b| b.is_ascii_hexdigit()) => {
            rpxrecomp::handle_interrupts();
            console.build_game(u64::from_str_radix(id, 16).map_err(|_| TITLE_USAGE)?)
        }
        ("import", Some(dir)) => {
            let result = console.install(Path::new(dir))?;
            println!("{:016x}: {:?}", result.id, result.action);
            if let Some(id) = result.game {
                rpxrecomp::handle_interrupts();
                console.build_game(id).map_err(|e| {
                    format!("installation succeeded, but {id:016x} could not be compiled: {e}")
                })?;
            }
            Ok(())
        }
        _ => Err(TITLE_USAGE.into()),
    }
}

pub fn setup(args: impl Iterator<Item = String>) -> Result<(), String> {
    let repo = package::root().unwrap_or_else(|| PathBuf::from(env!("CARGO_MANIFEST_DIR")));
    let script = repo.join("scripts/setup.sh");
    let tool = env::current_exe().map_err(|e| e.to_string())?;
    let error = Command::new(&script)
        .env("RPX_SETUP_TOOL", tool)
        .env("RPX_SKIP_HOST", "1")
        .args(args)
        .exec();
    Err(format!("{}: {error}", script.display()))
}

pub fn run(args: impl Iterator<Item = String>) -> Result<(), String> {
    let runtime = match package::root() {
        Some(root) => root.join("bin/rpx-runtime"),
        None => platform::build_root()?.join("host/rpx-runtime"),
    };
    let error = Command::new(&runtime).args(args).exec();
    Err(format!(
        "{}: {error} (build the runtime with make runtime)",
        runtime.display()
    ))
}
