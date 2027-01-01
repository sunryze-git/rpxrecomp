//! System calls that std has no safe function for.
#![expect(
    unsafe_code,
    reason = "libc declares them, and this module makes them safe to call"
)]

use std::ffi::CString;
use std::fs::File;
use std::io;
use std::os::fd::AsRawFd;
use std::os::unix::ffi::OsStrExt;
use std::os::unix::process::CommandExt;
use std::path::Path;
use std::process::{Child, Command};
use std::sync::atomic::{AtomicBool, Ordering};

static INTERRUPTED: AtomicBool = AtomicBool::new(false);

/// Makes the signals that stop a build end it with an error, so that its files are removed.
pub fn handle_interrupts() {
    extern "C" fn interrupt(_: libc::c_int) {
        INTERRUPTED.store(true, Ordering::Relaxed);
    }
    let handler = interrupt as extern "C" fn(libc::c_int);
    for signal in [libc::SIGINT, libc::SIGTERM, libc::SIGHUP] {
        // SAFETY: the handler only stores to an atomic.
        unsafe { libc::signal(signal, handler as libc::sighandler_t) };
    }
}

pub(crate) fn interrupted() -> bool {
    INTERRUPTED.load(Ordering::Relaxed)
}

/// Asks the process group that `leader` started to end. The caller has not waited for it yet, so the ID is
/// still its own.
pub(crate) fn terminate_group(leader: &Child) {
    // SAFETY: kill takes no pointers, so it cannot break memory safety.
    unsafe { libc::kill(-(leader.id() as libc::pid_t), libc::SIGTERM) };
}

/// Makes the program end with the thread that starts it.
pub(crate) fn end_with_parent(command: &mut Command) {
    // SAFETY: between fork and exec this only makes a system call and reads errno.
    unsafe {
        command.pre_exec(|| {
            if libc::prctl(libc::PR_SET_PDEATHSIG, libc::SIGKILL) == 0 {
                Ok(())
            } else {
                Err(io::Error::last_os_error())
            }
        });
    }
}

/// Writes out everything that was copied, before what it replaces goes.
pub(crate) fn sync_file_system(path: &Path) -> io::Result<()> {
    let directory = File::open(path)?;
    // SAFETY: the descriptor stays open during the call.
    if unsafe { libc::syncfs(directory.as_raw_fd()) } == 0 {
        Ok(())
    } else {
        Err(io::Error::last_os_error())
    }
}

/// Swaps two paths in one step, so that a complete one is at each at any time.
pub(crate) fn exchange(a: &Path, b: &Path) -> io::Result<()> {
    rename(a, b, libc::RENAME_EXCHANGE)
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

/// The free space on a file system where a copy takes its full size. Others can compress it or share its
/// blocks with the source, so there only the copy itself can tell.
pub(crate) fn free_space(directory: &Path) -> Option<u64> {
    const EXT4: u32 = 0xEF53;
    const TMPFS: u32 = 0x0102_1994;
    let path = CString::new(directory.as_os_str().as_bytes()).ok()?;
    let mut system = std::mem::MaybeUninit::<libc::statfs>::uninit();
    // SAFETY: the path ends in a null byte, and the kernel writes one statfs to the pointer.
    if unsafe { libc::statfs(path.as_ptr(), system.as_mut_ptr()) } != 0 {
        return None;
    }
    // SAFETY: statfs succeeded, so it filled the structure.
    let system = unsafe { system.assume_init() };
    matches!(system.f_type as u32, EXT4 | TMPFS).then(|| system.f_bavail * system.f_bsize as u64)
}
