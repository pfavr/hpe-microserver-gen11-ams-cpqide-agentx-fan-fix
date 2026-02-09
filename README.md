# cpqIde AgentX LD_PRELOAD Patcher

An `LD_PRELOAD` shim for `cpqIde` that intercepts outgoing AgentX Response PDUs and applies a targeted adjustment to a specific temperature-like OID, without changing message sizes.

This is intended for environments where `cpqIde` talks AgentX over a local UNIX socket (e.g. `/var/agentx/bmc`), and you want to patch values *inside* cpqIde’s outbound AgentX replies.

## What it patches (very specific)

Only within AgentX **Response** PDUs (PDU type `18`) and only when the Response error field is `0` (noError):

- VarBind type must be **GAUGE32** (`66`)
- VarBind OID must match:

`1.3.6.1.4.1.232.14.2.4.1.1.23.1.*`

Then it applies:

`value := max(0, value - SUBTRACT_AMOUNT)` (32-bit arithmetic)

No other OIDs or types are modified.

## Build options (compile-time)

- `SUBTRACT_AMOUNT` (default `25`)
- `DEBUGENABLE=1` prints a log line whenever a value is (or would be) patched
- `DRYRUN=1` prints but does not modify bytes

Examples:

```sh
make
make DEBUGENABLE=1
make DEBUGENABLE=1 DRYRUN=1
make SUBTRACT_AMOUNT=10
