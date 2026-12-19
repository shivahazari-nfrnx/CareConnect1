# CareConnect

LoRa nurse-call system for hospital wards. A patient presses a key on a bedside button; the call
travels over LoRa to the floor relay, from the relay to the hub radio, and appears on the nurses'
dashboard on a Raspberry Pi.

```
Patient button (Heltec V3)  --LoRa SF7-->  Floor relay F101 (Heltec V3)  --LoRa SF9-->  Hub radio 0100 (Heltec V3)  --USB-->  Raspberry Pi 5 hub + dashboard (port 8080)
```

## Folders

| Folder / file | What it is |
| --- | --- |
| `components/` | Firmware (ESP-IDF 5.5.6, RadioLib 6.6.0): `role_patient`, `role_relay`, `role_hub_radio`, `proto` (packet format, signing, airtime), `radio`, `display`, `role_stress` |
| `main/`, `CMakeLists.txt` | ESP-IDF project entry point |
| `boards/` | Per-board settings (`relay1.cfg`, `patient1.cfg`, `hub.cfg`, ...). See `boards/README.md` |
| `cc_build.ps1` | Build and flash any board: `.\cc_build.ps1 relay1 -Port COM4` |
| `hub/` | Pi hub: `careconnect_hub.py` (serial link, database, dashboard), `loss_report.py`, tests, systemd service. See `hub/README.md` |
| `careconnect_hub_ai_v0.1.zip`, `hub_ai_v0.2/` | Hub AI (stuck keys, battery, links, airtime). Install v0.1, then copy the v0.2 files over it |
| `hardware/` | PCB designs (CC-PB-01 patient button, CC-RL-01 relay), gerbers, BOMs, zero-PCB build guide |
| `docs/` | Test reports and security tests |
| `logs/` | Overnight test of 18-19 Dec 2026 (relay log, Pi log, loss report) |
| `relay_log.py` | Logs a relay's serial output to `logs/` with timestamps |
| `PHASE1_LORA_ONLY_GUIDE.md`, `CARECONNECT_HANDOFF.md` | Setup guide and earlier handoff notes |

## Build and flash (Windows, ESP-IDF PowerShell)

```
.\cc_build.ps1 hub -Port COMx                      # hub radio
.\cc_build.ps1 relay1 -Port COMx                   # floor relay F101
.\cc_build.ps1 patient1 -Id 0x1001 -Port COMx      # patient button 1001
.\cc_build.ps1 patient1 -Id 0x1001 -Port COMx -AutoTest 600 -Random -MaxPerHour 20   # test mode
```

## Secrets (not in this repository)

- **Network key** `boards/network_key.txt`: every board must be built with the same key. It is not
  committed. Make a new one with `.\cc_build.ps1 ... -NewKey` and reflash every board before any
  real installation.
- **Dashboard users and passwords** live only in the Pi's database: `python3 careconnect_hub.py --add-user NAME`.

## Status (19 Dec 2026)

- Overnight test 18-19 Dec: 456 calls, no real call lost. Found label resends, false relay OFFLINE,
  battery reports blocking calls, and a stuck NURSE key on 1003.
- Fixed on 19 Dec and flashed to all boards: calls always go before battery reports, no battery
  reports without a cell, stuck-key guard on buttons and flood guard on the relay, hub radio LABEL
  fix, Pi offline timeout 300 s, STUCK KEY on the dashboard, loss report counts check-ins.
- Still to do: bench-test those fixes, repair 1003's NURSE key (GPIO 5), official 27 W power
  supply for the Pi, next overnight test with real batteries.
