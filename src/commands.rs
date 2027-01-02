//! CLI bindings for console operations and Cafe launches.
use rpxrecomp::{
    package,
    platform::{self, Console},
};
use std::env;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::Command;

const TITLE_USAGE: &str = "usage: rpxrecomp title list [--nand <dir>] [--json]
       rpxrecomp title build <game-id> [--nand <dir>] [--out <build-root>]
       rpxrecomp title import <title-dir> [--nand <dir>] [--out <build-root>]";

pub fn title(mut args: impl Iterator<Item = String>) -> Result<(), String> {
    let operation = args.next().ok_or(TITLE_USAGE)?;
    if matches!(operation.as_str(), "-h" | "--help") {
        println!("{TITLE_USAGE}");
        return Ok(());
    }
    let path = |value: Option<String>| {
        value
            .filter(|s| !s.is_empty() && !s.starts_with('-'))
            .map(PathBuf::from)
            .ok_or(TITLE_USAGE)
    };
    let mut nand = None;
    let mut output = None;
    let mut value = None;
    let mut json = false;
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--json" if operation == "list" && !json => json = true,
            "--nand" if nand.is_none() => nand = Some(path(args.next())?),
            "--out" if output.is_none() && operation != "list" => output = Some(path(args.next())?),
            _ if !arg.is_empty() && !arg.starts_with('-') && value.is_none() => value = Some(arg),
            _ => return Err(TITLE_USAGE.into()),
        }
    }
    let console = Console::open(nand, output)?;
    match (operation.as_str(), value.as_deref()) {
        ("list", None) => {
            let mut command = helper("rpx-services", "services")?;
            command.env("RECOMP_NAND", &console.nand).arg("titles");
            if json {
                command.arg("--json");
            }
            execute(command)
        }
        ("build", Some(id)) if id.len() == 16 && id.bytes().all(|b| b.is_ascii_hexdigit()) => {
            rpxrecomp::handle_interrupts();
            console.build_game(u64::from_str_radix(id, 16).map_err(|_not_hex| TITLE_USAGE)?)
        }
        ("import", Some(dir)) => {
            let result = console.install(Path::new(dir))?;
            println!("{result}");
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

fn helper(name: &str, target: &str) -> Result<Command, String> {
    let directory = match package::root() {
        Some(root) => root.join("bin"),
        None => platform::build_root()?.join("host"),
    };
    let path = directory.join(name);
    if !path.is_file() {
        return Err(format!(
            "{} is missing (build with make {target})",
            path.display()
        ));
    }
    Ok(Command::new(path))
}

fn execute(mut command: Command) -> Result<(), String> {
    let error = command.exec();
    Err(format!(
        "{}: {error}",
        command.get_program().to_string_lossy()
    ))
}

pub fn console(args: impl Iterator<Item = String>) -> Result<(), String> {
    let mut command = helper("rpx-services", "services")?;
    command.args(args);
    execute(command)
}

pub fn run_cafe(args: impl Iterator<Item = String>) -> Result<(), String> {
    let mut command = helper("cafe", "host")?;
    let mut args = args.peekable();
    if args.peek().is_none() {
        command.arg("--boot");
    } else {
        command.args(args);
    }
    execute(command)
}
