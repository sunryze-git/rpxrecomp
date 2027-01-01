# Writing Rust here

These rules cover what the compiler, rustfmt and Clippy cannot check. `make lint` runs the lints, and
[Cargo.toml](../Cargo.toml) says why each is on. Reviewers cite a rule by its number.

The goals are code that is safe, idiomatic, lean, fast, made of modules that can be built and tested alone,
and cleanly separated from other languages. Where two of them pull apart:

- **Sound always, then safe over fast.** No measurement excuses undefined behavior. Sound unsafe code for
  speed needs the proof in rule 19.
- **Lean over modular.** A layer for a user who does not exist yet is a cost, not a structure (rule 15).
- **Little unsafe code over none.** A small sound block is better than a detour that hides the same risk.
- **A clean border over more Rust.** New code is Rust when it belongs on the Rust side. Do not move working
  C++ over function by function: each move adds a border.

## Errors

**1. Return an error for what the outside can cause. Panic only for a bug in this program.** The outside is
input, files, the system, the GPU and the guest. Use `unwrap` only when writing to a `String` or when the same
function shows why it cannot fail. Otherwise give the reason:

```rust
_ => unreachable!(),                                 // bad: says nothing when it happens
_ => unreachable!("uncached context offset {off}"),  // good
```

**2. Every error reaches the caller, or the code says why it may go.** On a `Result`, `let _ =`, `if let Ok`,
`.ok()`, `.flatten()` and `unwrap_or_default()` all drop the error. Printing it is not handling it: the caller
must not go on as if the work was done. Cleaning up in `Drop` or after another error may fail silently.

**3. Keep the cause.** An error says what was being done, to what, and what the system answered.

```rust
// bad: a disk error reads as "in use"
file.try_lock().map_err(|_| format!("{}: in use by another process", path.display()))?;
// good
file.try_lock().map_err(|e| match e {
    TryLockError::WouldBlock => format!("{}: in use by another process", path.display()),
    TryLockError::Error(e) => format!("{}: {e}", path.display()),
})?;
```

**4. Use `String` for an error that only a person reads, and an enum once code acts on which error it is.**
Never compare message text.

## Types

**5. Give a value its own type when mixing it up with another would compile and be wrong.** Examples are guest
and host addresses, addresses in two memories, and an ARM code address that carries the Thumb bit. Plain
numbers such as register fields stay `u32`.

```rust
owners.insert(addr | thumb_bit(entry), entry);   // bad: addr, entry and the key are all u32
owners.insert(CodeKey::new(addr, mode), entry);  // good
```

**6. Name choices at the call.** Use an enum or a struct with named fields where a `bool` would not explain
itself, and an enum for fields that are only valid together.

```rust
self.block(13, mask, pop, !pop, pop, true, pc);                                             // bad
self.block(13, mask, Block { load: pop, pre: !pop, up: pop, writeback: true }, pc);         // good
```

**7. Convert once, where data enters.** Byte order ends at the function that reads the bytes. Narrow a size or
an address from outside with `try_from`. Keep `as` for bit operations, for changing the sign on purpose and
for values whose bounds the same function shows.

**8. Name the variants of our own enums in a `match`** unless `_` is right for any variant added later, such
as `_ => Effects::ALL`, which assumes the most.

## Unsafe code and other languages

**9. Unsafe code lives in a module that exists to make it safe**, such as [src/sys.rs](../src/sys.rs). Its
safe functions are sound for every argument; one that is not is an `unsafe fn` with a `# Safety` section. A
`SAFETY` comment names the fact that makes the block sound and who ensures it.

**10. Each foreign interface has one border module per direction.** It holds the `extern` items and `#[repr(C)]`
types, checks pointers and lengths, turns them into slices, references and our own types, and has no other
logic. Nothing behind it sees a foreign type, global or callback. Say who owns each pointer and until when.
Prefer a border of files or processes, which needs no unsafe code: Cafe runs the recompiler as a program and
loads what it wrote.

```rust
/// # Safety
/// `queue` comes from `queue_create`, and no other call uses it meanwhile. `bytes` points to `len` bytes that
/// are set, not part of the queue, and stay unchanged until this returns. Either may be null.
#[unsafe(no_mangle)]
unsafe extern "C" fn queue_push(queue: *mut Queue, bytes: *const u8, len: usize) -> bool {
    // SAFETY: the caller promises a live queue that nothing else uses.
    let Some(queue) = (unsafe { queue.as_mut() }) else { return false };
    if bytes.is_null() || len > MAX_PUSH { return false }
    // SAFETY: the caller promises the bytes, and MAX_PUSH is far below isize::MAX.
    let bytes = unsafe { std::slice::from_raw_parts(bytes, len) };
    guard(queue, |queue| queue.push(bytes))  // catches a panic, as rule 11 says
}
```

**11. Nothing unwinds across the border.** An exported function that can panic catches it, tells the other
side, and does not use the broken state again. C++ that Rust calls is `noexcept`. A panic that leaves an
exported function aborts the process, and a C++ exception that enters Rust is undefined behavior
([Rustonomicon](https://doc.rust-lang.org/nomicon/ffi.html#ffi-and-unwinding)).

## Ownership and threads

**12. Each resource has one owner, which releases it in `Drop`**, also when setup fails halfway. Work that
still uses it must end first. A dropped `Child` keeps running, so every way out of the function waits for it. If
the caller must know that finishing failed, a method returns that, and `Drop` only cleans up: see
`Staging::publish` in [src/title.rs](../src/title.rs). Borrow to read, and clone when both sides need their own.

**13. Share mutable state only when two owners really need it at once.** First pass `&mut`, return a value or
send a message: `in_order` in [src/parallel.rs](../src/parallel.rs) gives each thread its own results and
joins them. `Rc<RefCell<_>>` and `Arc<Mutex<_>>` need a comment on who shares what. An atomic stronger than
`Relaxed` names its partner.

## Structure

**14. A module has one job and shows as little as possible.** Start private, then `pub(super)`, `pub(crate)`,
`pub`: the compiler cannot report an unused item that the library exports. Split where a part can be named and
tested alone, not at a line count.

**15. Build nothing for a user who does not exist yet:** no trait, generic, option or parameter with one possible
value. A test that needs a stand-in is a user. A type or function with one user is fine if it keeps a promise,
owns a resource or contains unsafe code. A change also removes what it replaces.

## Tests and debug code

**16. Keep decisions apart from devices, files and guest memory**, so that a test only passes values:
`cap_jobs(cpus, memory)` decides, and `build_jobs()` asks the system.

**17. Tests run the code that ships, not a copy of it, and each can fail.** Code that only tests or tools need
sits behind `#[cfg(test)]`, a feature or in its own program, never as a branch in the live path. Hooks and
output for one investigation go before the merge.

## Names, comments and speed

**18. Comments give what the code cannot:** a reason, a unit, a source or a limit of the hardware. Names use
the hardware's own words. A number with a meaning gets a name, or at least the form its source uses.

```rust
"icmp uge i32 {ea}, 4230610944"  // bad
"icmp uge i32 {ea}, {CORE}"      // good, with const CORE: u32 = 0xFC2A_0000
```

**19. Write the plain version first.** Less clear or unsafe code for speed needs a before and after
measurement of the same workload in the pull request, and a comment that says what it gains.

## Lints

- Add a lint when it would have caught a real mistake or settles a question that reviews keep raising. Give
  the reason in `Cargo.toml`. Do not turn on a whole group.
- For an exception, put `#[expect(the_lint, reason = "...")]` on the smallest item. Do not use `allow`, which
  stays when nothing needs it. Code that is unused is removed, not excused.
