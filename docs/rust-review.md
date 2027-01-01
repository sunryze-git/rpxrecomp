# Reviewing Rust changes

Three briefs for a fresh reviewer, a person or an agent. Give it one brief, the diff, and the repository at
the changed revision. Do not add your own view of the change.

| Brief | Use it for |
|---|---|
| [A. Idiomatic Rust](#a-idiomatic-rust) | Every Rust change that is not only mechanical |
| [B. Unsafe code and borders](#b-unsafe-code-and-borders) | A change to unsafe code, `extern` items, `Drop`, threads, or what they rely on |
| [C. Behavior and tests](#c-behavior-and-tests) | Every change to what the code does |

## For every brief

- Read [rust.md](rust.md), the diff and the code around it. Judge only what the diff adds or makes worse.
- Report only what breaks a rule of your brief. Taste, style and what `make lint` checks do not count.
- Before you report, look for what would prove you wrong: a caller, a check, a comment.
- Give one line for each rule of your brief: `<number> pass`, `<number> fail` or `<number> does not apply`.
  Under a fail, put `file:line`, what goes wrong in a concrete case, and the smallest fix.
- Mark each finding. **Blocks**: it can cause a wrong result, a crash, a lost error or undefined behavior, or
  it adds code that a rule forbids. **Remark**: anything else.
- "Pass, nothing found" is a good answer. Do not look for something to say.
- Change no files. Say what you could not check.

## A. Idiomatic Rust

Check rules 1 to 8, 12 to 16, 18 and 19.

Read each function that changed as its caller would. For each `unwrap`, `expect`, `as`, `_ =>`, dropped error,
`clone`, lock, new `pub`, trait and option, find the rule that covers it and decide.

## B. Unsafe code and borders

Check rules 9 to 13.

For each unsafe block, and each safe function that one relies on, treat the `SAFETY` comment as a claim. Find
the code that makes it true, and name it. Then try to break it with a null pointer, a length of zero, too
large or not matching, an odd address, a second thread, a call after release, an early return, and a panic at
each step. For each value that crosses a border, compare both declarations field by field, and say who frees
it and when.

## C. Behavior and tests

Check rule 17 and these:

- **C1. The change does what its description says, and nothing else.** List each difference in results,
  output, files, errors and timing that you find. One the description leaves out fails.
- **C2. Each new or changed test can fail.** Name a likely mistake in the code under test that it would catch.
  It fails this rule if you find none, or if its expected value comes from the code under test.
- **C3. What changed is tested**, including its failures, or the description says why not.

The old code is the reference. For code that replaces C++, the C++ is, unless a console test shows otherwise.
