# IOSU and IPC

[Architecture](architecture.md) / [System boot](system.md#booting-the-whole-system)

A PowerPC library uses the same interprocess communication (IPC) interface to reach
a recompiled IOSU process or a host service.

- Opening `/dev/mcp` gives the caller a handle to the management process (MCP).
- Opening `/dev/fsa` gives it a handle to the host filesystem server.

![For a request to /dev/mcp, the host bridge copies buffers into IOSU memory, queues the request for MCP and returns the reply to the original client if it is still active.](iosu-request.svg)

## Device handlers

| Device | Handler | Request handling |
|---|---|---|
| `/dev/mcp` | Recompiled MCP | A resource manager receives the request through its queue. |
| `/dev/fsa` | Host filesystem server | The host resolves paths using the client's working directory and title. |
| `/dev/socket` | Host socket service | The host uses its own sockets for the client's network operations. |

A resource manager is the process that registers a device and answers requests for it.

MCP starts services before PowerPC startup completes. The default bundle also includes:

| Process | Provides |
|---|---|
| ACP | Application services such as save mounts |
| FPD | Accounts and friends |
| AUXIL | Settings and input |

The [process selection](runtime.md#iosu-processes) determines which managers the bundle
provides. Host services for omitted processes register with MCP through its process
manager device, `/dev/pm`.

> [!NOTE]
> A title that needs a specific recompiled service still needs the corresponding process in the bundle.

## Following a reply

For a call to MCP, the host copies the request buffers into IOSU memory. In
[iosu_ipc.cpp](../runtime/iosu_ipc.cpp), `forward` queues the request and arranges for
`finish` to handle the reply.

| Caller | Behavior |
|---|---|
| Synchronous host call | Waits for the result |
| Reply by queue message or callback | Can keep running until the message arrives or the callback runs |

A title can exit before MCP replies. By then, another title may use the same addresses.
`finish` checks the original process instance:

1. If it has exited or is shutting down, the host skips the copy.
2. Otherwise, `finish` selects [the caller's memory](memory.md) and copies the output buffers back.

### Kernel requests to MCP

The kernel also talks to MCP on its own behalf. During [title launch](system.md#launching-titles),
`launch_title` sends the partition, prepare and launch requests in order. A failed request
stops the sequence.
