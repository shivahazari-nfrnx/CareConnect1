# CareConnect for a 2- or 3-floor building

One hub radio on the Raspberry Pi (floor 1), one floor relay per floor, and the patient
buttons. Each floor has its own channel for its buttons; every relay talks to the hub
on P1 at SF9.

## Plan

| Floor | Buttons and relay on | Relay ID | Button IDs | Button backup (relay down) | Relay test ID (`-Bench`) |
|---|---|---|---|---|---|
| 1 (hub) | P1 865.2325 MHz | F101 | 0x1001 – 0x1099 | P2 (floor 2 relay) | 0x10FE |
| 2 | P2 865.5325 MHz | F201 | 0x2001 – 0x2099 | P1 (floor 1 relay) | 0x20FE |
| 3 | P3 866.1250 MHz | F301 | 0x3001 – 0x3099 | P2 (floor 2 relay) | 0x30FE |
| Hub radio | listens on P1, SF9 | 0100 | | | |

Button ID = `0x` + floor + `0` + bed number: floor 2, bed 5 = `0x2005`; floor 3, bed 12 = `0x3012`.

**Boards needed:** 2 floors: hub radio + 2 relays + the buttons. 3 floors: hub radio + 3 relays
+ the buttons. All Heltec WiFi LoRa 32 V3.

## Airtime (1 % = 36 s an hour per board)

20 beds a floor, every call marked handled on the dashboard.

| Calls per bed per hour | Hub radio, 2 floors | Hub radio, 3 floors | Each floor relay |
|---|---|---|---|
| 0.5 | 29 % | 43 % | 67 % |
| 1 | 48 % | 72 % | 78 % |
| 1.5 | 70 % | **105 %** | 88 % |
| 2 | 92 % | 138 % | 99 % |

- The hub radio carries about 87 calls an hour in total: about 2.2 calls per bed per hour on
  2 floors, 1.4 on 3 floors.
- A relay with 20 beds carries about 40 handled calls an hour. A confirmed call counts as the
  relay's check-in (Update 8), so on a busy floor most heartbeats are not needed. Above about
  40 handled calls an hour its heartbeats pause (the dashboard may then show it offline
  although calls still work). Fewer beds per floor leave more room.
- The relay screen and the dashboard show `Air x.x%` so you can watch the real numbers.

## The build script

`cc_build.ps1` (project folder) builds one board at a time. Each board gets its own build
folder (`build-relay2`, ...) and its own settings, made fresh every time from the project's
`sdkconfig` plus `common.cfg`, the board's file, and `bench.cfg` with `-Bench`. After the build
it reads the settings back and **does not flash** if any of them is wrong.

Run it from the ESP-IDF PowerShell, in the project folder. If Windows refuses to run scripts:
`Set-ExecutionPolicy -Scope Process Bypass` (this window only).

| Board | Command |
|---|---|
| Hub radio | `.\cc_build.ps1 hub -Port COM7` |
| Floor relays | `.\cc_build.ps1 relay1 -Port COM3 -Monitor` (same for `relay2`, `relay3`) |
| Patient button | `.\cc_build.ps1 patient2 -Id 0x2005 -Port COM4` |
| Bench relay with PRG test calls | add `-Bench` |
| See what it would do | add `-DryRun` |

## Steps

1. **Network key, once:** `.\cc_build.ps1 -NewKey`. It writes `boards\network_key.txt`. Every
   board must be flashed with the same file. Never put this file in a chat, email or shared
   folder. (With `-Bench` and no key file, the public bench key is used.)
2. **Hub radio:** unplug it from the Pi, `.\cc_build.ps1 hub -Port COMx`, plug it back.
3. **Each relay**, with `-Monitor`: the log shows `Relay 0xF201 on 865.5325 MHz SF7 -> hub 0x0100
   at SF9 on the hub's channel`, and the OLED shows `HUB OK` within a few seconds.
4. **Each button** with its own ID. Write each ID on the button's case.
5. **Names on the dashboard:** add the buttons to `hub\devices.json`
   (`"2005": "Room 205 · Bed A"`), copy it to the Pi and restart the hub service:
   ```
   scp hub\devices.json shiva@Shiva6902.local:~/careconnect-hub/
   ```
   then on the Pi `sudo systemctl restart careconnect-hub`.

## First checks

| # | Do this | Pass when |
|---|---|---|
| 33 | Power all relays | The dashboard shows every relay (F101, F201, F301) online |
| 34 | Press a button on each floor | Each call shows on the dashboard with its room, via its own floor's relay |
| 35 | Mark each call handled | The row leaves that floor's relay screen within about 50 s |
| 36 | Unplug floor 2's relay, press a floor 2 button | The call arrives via F101, marked **backup**; the dashboard shows F201 offline after about 2 minutes |
| 37 | Leave everything running for an hour | Each relay's `Air` stays under about 0.6 % when idle; the hub radio under about 0.3 % |

## Changing the plan

- **Hub on another floor:** put its channel in `hub.cfg`, and the same value as
  `CONFIG_CC_RELAY_UPSTREAM_FREQ_HZ` in every `relayN.cfg` (0 for the relay on the hub's own channel).
- **More beds:** the airtime table above scales with calls per hour, not beds. Keep each floor
  under about 23 handled calls an hour, and the building under about 85.
- **Bench settings** (short check-ins, NO SIGNAL after 2 minutes) are not in these files: use
  `idf.py menuconfig` and the old commands for those tests, as in the Phase 1 guide.
