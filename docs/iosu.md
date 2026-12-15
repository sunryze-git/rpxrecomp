# IOSU and IPC

[Architecture](architecture.md) / [System boot](system.md#booting-the-whole-system)

A PowerPC library uses the same interprocess communication (IPC) interface to reach
a recompiled IOSU process or a host service. Opening `/dev/mcp` gives the caller a
handle to the management process (MCP). Opening `/dev/fsa` gives it a handle to the
host filesystem server.

![For a request to /dev/mcp, the host bridge copies buffers into IOSU memory, queues the request for MCP and returns the reply to the original client if it is still active.](iosu-request.svg)

## Device handlers

| Device | Handler | Request handling |
|---|---|---|
| `/dev/mcp` | Recompiled MCP | A resource manager receives the request through its queue. |
| `/dev/fsa` | Host filesystem server | The host resolves paths using the client's working directory and title. |
| `/dev/socket` | Host socket service | The host uses its own sockets for the client's network operations. |

A resource manager is the process that registers a device and answers requests for it.
MCP starts services before PowerPC startup completes. The default bundle also includes
ACP for application services such as save mounts, FPD for accounts and friends, and
AUXIL for settings and input.

The [process selection](runtime.md#iosu-processes) determines which managers the bundle
provides. Host services for omitted processes register with MCP through its process
manager device, `/dev/pm`. A title that needs a specific recompiled service still needs
the corresponding process in the bundle.

## Following a reply

For a call to MCP, the host copies the request buffers into IOSU memory. In
[iosu_ipc.cpp](../runtime/iosu_ipc.cpp), `forward` queues the request and arranges for
`finish` to handle the reply. A synchronous host call waits for the result. If the caller
asks for a reply by queue message or callback, it can keep running until the message
arrives or the callback runs.

A title can exit before MCP replies. By then, another title may use the same addresses.
`finish` checks the original process instance. If it has exited or is shutting down,
the host skips the copy. Otherwise, it selects [the caller's memory](memory.md) and
copies the output buffers back.

The kernel also talks to MCP on its own behalf. During [title launch](system.md#launching-titles),
`launch_title` sends the partition, prepare and launch requests in order. A failed request
stops the sequence.
