# HPE MicroServer Gen11 — cpqIde Fan Fix

## The Problem

On HPE ProLiant MicroServer Gen11 systems, the AMS (Agentless Management Service) sub-agent `cpqIde` reports SATA/IDE disk temperatures to iLO via **AgentX** over a UNIX socket. These reported temperatures can be significantly higher than the actual drive temperatures (observed ~25 °C above reality), causing iLO to ramp fans to maximum speed unnecessarily — even when the drives are well within safe operating range.

## The Fix

This project provides a lightweight `LD_PRELOAD` shim that sits between `cpqIde` and its AgentX socket (`/var/agentx/bmc`). It intercepts outgoing AgentX **Response** PDUs and subtracts a configurable offset (default **25**) from a single, specific temperature OID — correcting the inflated reading before iLO sees it.

- **No binary patching** — the original `cpqIde` binary is untouched
- **Minimal blast radius** — only one OID, one VarBind type, only successful responses
- **Survives updates** — installed as a systemd drop-in; easy to remove
- **Safe to test** — built-in `DRYRUN` mode lets you verify before committing

## Who Is This For?

Owners of HPE ProLiant MicroServer Gen11 systems running Linux with AMS installed, who experience excessive fan noise caused by inflated disk temperature reports to iLO.

## Tested With

| Component | Details |
|---|---|
| Server | HPE ProLiant MicroServer Gen11 (P75207-425) |
| CPU | Intel Xeon E-2434 |
| BIOS | U65 v2.30 (2025-08-07) |
| iLO | iLO 6, firmware 1.74 |
| OS | Debian GNU/Linux 13.3 |
| Drives | Seagate Exos X24 24TB (ST24000NM002H), firmware SE06 |
| NVMe | Samsung 990 PRO 4TB, firmware 8B2QJXD7 (PCIe riser) |

## What It Patches

Only within AgentX **Response** PDUs (type `18`), when the error field is `0` (noError):

- VarBind type must be **GAUGE32** (`66`)
- VarBind OID must match: `1.3.6.1.4.1.232.14.2.4.1.1.23.1.*`

Then it applies:

`value := max(0, value - SUBTRACT_AMOUNT)` (32-bit arithmetic)

No other OIDs or types are modified.

## Results

With the fix applied, the **06-AHCI HD Max** temperature sensor in iLO reports a corrected value (40 °C in this example), well below the caution threshold of 72 °C. Without the fix, the inflated reading (~65 °C) would push iLO toward aggressive fan ramping.

![iLO temperature sensors — "06-AHCI HD Max" showing corrected 40 °C](images/ilo-temperatures.png)

As a result, the fan stays at a quiet **20%** instead of spinning up unnecessarily:

![iLO fan status — Fan 1 at 20% speed](images/ilo-fans.png)

## Build

### Compile-time options

| Variable | Default | Description |
|---|---|---|
| `SUBTRACT_AMOUNT` | `25` | Degrees to subtract from the reported temperature |
| `DEBUG_ENABLE` | `0` | Set to `1` to log old/new values when a patch is applied |
| `DRYRUN` | `0` | Set to `1` to log without modifying bytes |

### Examples

```sh
make                                  # production build
make DEBUG_ENABLE=1                   # with patch logging
make DEBUG_ENABLE=1 DRYRUN=1          # log only, no modification
make SUBTRACT_AMOUNT=10               # custom offset
make show-config                      # print current build settings
```

## Install / Uninstall

```sh
sudo make install        # installs .so + systemd drop-in, restarts cpqIde
sudo make uninstall      # removes .so + drop-in, restarts cpqIde
```

The installer creates a systemd drop-in at `/etc/systemd/system/cpqIde.service.d/10-agentx-preload.conf` that sets `LD_PRELOAD` for the service.

Pass `NO_RESTART=1` to skip the automatic `systemctl restart`.

## Why This Happens — And Why HPE Should Fix It

The `cpqIde` agent appears to apply a thermal offset (~25 °C) to drive temperatures reported via SMART. This likely originates from a conservative case-to-media thermal compensation, but it produces grossly inflated readings for standard enterprise drives like the Seagate Exos X24, which already report accurate case temperatures via SMART attribute 194. HPE-branded drives (identical hardware, HPE firmware) presumably compensate for this by reporting lower raw values, making third-party drives appear dangerously hot by comparison. HPE doesn't even offer drives at the 24TB capacity this server supports — customers have no choice but to use third-party drives. Reports of this behavior date back to at least 2011, spanning every ProLiant generation from G7 onward — this is not an oversight.

At a minimum, HPE should provide a BIOS or iLO setting to disable or adjust the drive temperature offset, or to exclude drive temperatures from fan control entirely (since if the rest of the system — CPU, chipset, VR, board zones — runs at normal temperatures, the drives are adequately cooled). The current situation forces customers to either tolerate 100% fan speed or resort to community workarounds like this one. A proper fix would actually sell more MicroServers — the Gen11 is excellent hardware let down by an artificial compatibility penalty on standard enterprise drives.

## License

MIT — see [LICENSE](LICENSE) and [DISCLAIMER](DISCLAIMER.md).

This project is an independent community workaround. It is not affiliated with, endorsed by, or supported by Hewlett Packard Enterprise (HPE). All trademarks (HPE, ProLiant, MicroServer, iLO) are property of their respective owners and are used here solely for identification purposes.
