# QAConanChat

A server-side plugin for **Conan Exiles Enhanced** dedicated servers (loaded via the
[Conan-Api](https://github.com/Sollace/Conan-Api) plugin framework) that bridges in-game
chat with an external relay service — cross-server chat, Discord integration, and a
`/link` identity command, without touching RCON.

## What it does

- **Outbound**: hooks the server's chat broadcast, batches messages, and POSTs them to a
  relay agent (`POST /v1/plugin/events`, bearer-auth) as structured events.
- **Inbound**: long-polls the agent's outbox (`GET /v1/plugin/outbox?wait=N`) and injects
  relayed lines into game chat — rendered as `[Origin] [Name]: text` — targeting every
  connected player via per-controller RPCs on the game thread.
- **`/link <code>` / `!link <code>`**: intercepted in-process (never broadcast), forwarded
  to the relay as a `link.request` carrying the invoker's authoritative character id, with
  a private in-game acknowledgement. Used to tie a game identity to an external account
  (e.g. Discord) via a short-lived code.
- **Heartbeats** with live counters (captured / delivered / dropped) for monitoring.

## Design notes

- Pure logic (wire format, queues, config parsing, command parsing, rate limiting) lives
  in headers and is covered by host-native tests — no game headers needed to run them.
- Only `Main.cpp` touches the game process: one chat hook, one repeating game-thread task
  for injection. The hook itself makes **no game calls**; replies are queued and delivered
  by the game-thread task, which revalidates the target controller against the live object
  list before injecting.
- All wire I/O happens on a worker thread (WinHTTP), never on the game thread.
- Fail-closed throughout: malformed commands are rejected per-item, unknown channels are
  dropped, credentials with control characters are refused, queues are bounded.

## Building

Cross-compiled for the Windows server binary. Host-native tests plus a MinGW link:

```sh
make test   # builds & runs the host-native test suite (g++)
make        # cross-compiles QAConanChat.dll (x86_64-w64-mingw32)
```

## Installing

Copy `QAConanChat.dll`, `PluginInfo.json`, and a `config.json` into the server's
`ConanSandbox/Binaries/Win64/Conan-Api/Plugins/QAConanChat/` directory.

`config.json`:

```json
{
  "base_url": "http://<agent-host>:<port>",
  "token": "<bearer token>",
  "server_id": "<server id the relay knows you by>",
  "poll_wait_s": 25,
  "timeout_s": 10
}
```

The relay side is any service implementing the small events/outbox HTTP contract; a
reference test double is included at `tools/stub_server.py`.

## Caveats

- Chat structure offsets are validated at runtime with guarded reads, but a game update
  can still change layouts — re-verify after patches.
- Injection uses the game's own text-creation functions with fresh allocations per
  recipient; sharing allocations across recipients will double-free.
