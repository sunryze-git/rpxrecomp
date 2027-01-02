# PowerPC process memory

[Architecture](architecture.md) / [Function discovery](internals.md#function-discovery)

A PowerPC program uses 32-bit addresses for both data and code.

| Access | How the host handles it |
|---|---|
| Load data | Adds the guest address to the base of the program's memory |
| Call a recompiled function through a pointer | Uses the guest address to look up a native function |

![Data accesses add a guest offset to the process memory base. Indirect calls index a separate table of compiled functions by instruction address.](memory-process.svg)

## Address space and function table

1. The [recompiler](../src/emit.rs) chooses a base address from the program's slot, such as
   `root` or `master`, and records it in the [bundle](usage.md#what-a-bundle-holds).
2. [The loader](../runtime/core.cpp) reserves 4 GiB at that base, enough for every 32-bit offset, and keeps
   [both ends](internals.md#addresses-that-are-not-plain-memory) unmapped.
3. `map_sections` commits the ranges listed in the bundle and loads each module's image.
4. `build_code_table` allocates one slot per four-byte instruction from the lowest compiled
   entry address to the highest. Only the function entries in the bundle get pointers.
5. The loader sets aside memory for the process to allocate from and binds imported functions and data.

For example, if the lowest entry is `0x1000`, the function at `0x1010` is 16 bytes
away. Its pointer goes in slot 4.

## Switching the active view

| Mechanism | Does | Example |
|---|---|---|
| [`ProcessScope`](../runtime/runtime.h) | Sets the calling host thread's current process and `ppc_mem` pointer, then restores the previous values when the scope ends | A worker delivering an [IOSU reply](iosu.md#following-a-reply) enters the scope of the process that sent the request before writing to its buffers |
| `ProcessLocal` | Gives each process its own copy of runtime state | A heap lookup uses the [heap table](../runtime/memory.cpp) of the current process |

During a [foreground switch](system.md#launching-titles),
the kernel saves a 64 MiB area called the foreground bucket and copies it into the next owner's memory.
Region 7 carries the copy data used by system applications. See `take_copy_data` and
`give_copy_data` in [kernel.cpp](../runtime/kernel.cpp).
