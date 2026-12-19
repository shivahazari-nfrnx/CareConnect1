# CareConnect Hub (Raspberry Pi 5)

The nurse-station hub. A Heltec V3 flashed as the **hub radio** plugs into the
Pi over USB. Floor relays reach it over LoRa only; the Pi is the only device
with a network connection (Ethernet, for the dashboard and later Azure).

```
Patient button ──LoRa──► Floor relay ──LoRa──► Hub radio ──USB serial──► Raspberry Pi 5 ──Ethernet──► Browsers
 (ACK from relay)        (ACKs patients,        (bridge,                 (SQLite, dashboard          (http://<pi-ip>:8080)
                          queue, OLED list,      no decisions)            store then confirm)
                          buzzer if hub lost)
```

## How a call is confirmed

1. The relay ACKs the patient, shows the call on its screen, and queues it.
2. The relay sends **FWD** to the hub. It keeps listening to its floor while it waits.
3. The hub radio passes it to the Pi. The Pi **saves it in SQLite first**, then
   tells the hub radio to send **FWD_ACK**.
4. The relay removes the call from its queue. No reply: fast retries, then a
   retry every 5 s for a minute, then every 30 s, slowing to every 2 minutes after
   15 minutes of silence, until the hub answers.

Relays also check in every 45 seconds (HEARTBEAT). They ask for a reply (HB_ACK)
only when they have heard nothing from the hub for 5 minutes (a confirmed call
or a clear counts), and on every check-in while they think the hub is lost. Two
missed replies show **HUB LOST** on the relay screen, and its buzzer sounds for
every new call. A relay that stops checking in shows offline on the dashboard
after 110 seconds.

## Two spreading factors

Buttons and their floor relay use SF7 (fast, short range). Relays talk to the hub
radio at SF9 (longer range down through the floors), set by *LoRa Radio* →
*Relay-to-hub link spreading factor*. The relay switches to SF9 for each message
to the hub and its reply, then back to SF7. Consequences:

- The hub radio listens only at SF9, so it never hears buttons directly.
- The hub cannot reach a relay that is back on SF7. So "Mark handled" is held on
  the Pi and sent right after that relay's next check-in (within about 50 s),
  when the relay listens for it (or right after the hub confirms one of that relay's
  calls, see `listen` below). The relay listens after a check-in only when its
  screen shows calls, or when it wants a reply. These relays report `"poll":true`.
- At SF9 the hub radio stays under 1% airtime for about 60 calls an hour across
  the building with 4 relays (one confirmation plus one clear per call, and a
  reply to each relay every 5 minutes). Above that, use SF8. See *Airtime limit*.

## Backup channel

If a patient button's own floor relay does not answer (5 tries, about 3 s), the
button sends the same call on a neighbouring floor's channel (menuconfig:
*Patient Role* → *Backup channel*). That floor's relay acknowledges it and
forwards it with a backup flag. The dashboard shows the call **via F301 (backup)**
and the Pi log warns that the button's own relay did not answer. "Mark handled"
clears it from the relay that is showing it. The message number stays the same,
so a call that reached both relays is stored once.

## Button check-ins

Every button checks in with its floor relay every 15 minutes (and once at
power-on), sending its battery level. The relay keeps a list of the buttons it
hears and tells the hub only when something changes:

| Report (`kind` in a `fwd` line) | When |
|---|---|
| 16 `OK` | First heard, back after NO SIGNAL, or battery changed by 100 mV |
| 17 `NO SIGNAL` | No check-in and no call for 50 minutes (relay setting) |
| 18 `LOW BATTERY` | The button marked its check-in low (button setting) |

These are stored in the `buttons` and `button_events` tables and confirmed with
an `ACK` like a call, but never shown as calls. The dashboard lists every button
under *Patient buttons*, shows a banner for a button with no signal, and lists
buttons named in `devices.json` that no relay has reported yet as *NOT HEARD
YET*. **Remove from service** (on a NO SIGNAL button) hides it and sends
`CLEAR <relay> <button> 17`, so the relay stops expecting it. A removed button
comes back by itself if it checks in again.

## Key settings (Update 11)

Each floor relay has a set of six key labels. Key 1 is always EMERGENCY; staff set keys 2 to 6
on the dashboard (name up to 12 plain letters, icon, in use, urgent). Each save makes a new
version (one counter for all floors) and is written to the `label_changes` table with the
user name. The Pi sends the six labels to the relay in its listen windows (after clears),
the relay passes them to each button after its next ACK, and the dashboard shows when the
relay is using the new version. A call keeps the name its key had when it was pressed.
API: `POST /api/labels/<relay>` with JSON `{"keys":[{"key":2,"name":"NURSE","icon":2,"enabled":true,"urgent":false},...]}`
(login required, JSON only).

## Serial protocol (hub radio ⇄ Pi)

Every line starts with `@CC ` and ends with `*` plus a CRC-16/CCITT-FALSE of the
text in between (4 hex digits). Lines with a bad CRC are dropped; LoRa retries
cover the loss. Lines without `@CC ` are normal firmware logs and are ignored.

| Direction | Line | Meaning |
|---|---|---|
| Radio → Pi | `@CC {"ev":"fwd","src":"0201","msg":123,"kind":2,"hops":1,"via":"F201","batt":3910,"rssi":-60,"backup":false,"listen":true}*XXXX` | A relay forwarded a call (`backup`: it came in on that relay's channel because the button's own relay did not answer). `listen`: the relay listens right after the ACK, so its pending clears go out then; the relay counts this call as its check-in |
| Radio → Pi | `@CC {"ev":"direct","src":"0201","msg":123,"kind":2,...}*XXXX` | The hub radio heard a button itself (only when the hub link uses the floor SF; no ACK, the relay ACKs) |
| Radio → Pi | `@CC {"ev":"hb","relay":"F201","seq":17,"queue":0,"open":2,"up_min":95,"rssi":-70,"ack":true,"listen":true,"poll":true}*XXXX` | Relay check-in. `ack`: wants HBACK. `listen`: listening now. `poll`: hears the hub only after its check-ins, so clears wait for one |
| Radio → Pi | `@CC {"ev":"cleared","relay":"F201","src":"0201","kind":2,"ok":true}*XXXX` | Relay confirmed (or did not confirm) a CLEAR |
| Radio → Pi | `@CC {"ev":"status",...}*XXXX`, `{"ev":"boot",...}` | Every 10 s / after a restart |
| Pi → Radio | `@CC ACK 0201 123 F201*XXXX` | Call stored: send FWD_ACK |
| Pi → Radio | `@CC HBACK F201 17*XXXX` | Answer a relay check-in |
| Pi → Radio | `@CC CLEAR F201 0201 2*XXXX` | Handled on the dashboard: remove it from F201's screen (`CLEAR F201 0 0` clears all calls; kind 17 = stop expecting that button) |
| Radio → Pi | `@CC {"ev":"labeled","relay":"F201","key":5,"ver":7,"ok":true,"have":7}*XXXX` | Relay confirmed one key label; `have` is the label-set version it now uses (it switches only once all six keys of a version arrived). `ok:false` with `why` (`no_answer`, `airtime`): resent at its next check-in |
| Pi → Radio | `@CC LABEL F201 5 7 5 1 5741544552*XXXX` | Key 5 of F201's floor, set version 7, icon 5, flags 1 (1 = in use, 2 = urgent), name in hex ("WATER"; `-` for none). Sent like clears, in the relay's listen window |
| Pi → Radio | `@CC PING*XXXX` | Every 10 s; the hub radio screen shows `Pi: OK` |

The Pi drops repeat copies of a call (same patient and message number within
10 minutes), so relay retries and calls heard both directly and through a relay
are counted once. A repeat still gets an ACK, because the relay may have missed
the first one.

## Setup on the Pi

1. **Copy this folder to the Pi** (from the PC):
   ```
   scp -r hub pi@<pi-ip>:~/careconnect-hub
   ```
2. **Serial access** (pyserial ships with Raspberry Pi OS; the rest is standard library):
   ```
   sudo apt install -y python3-serial
   sudo usermod -aG dialout $USER     # then log out and back in
   ```
3. **Plug the hub radio into the Pi** with its USB-C cable. It should appear as:
   ```
   ls /dev/serial/by-id/              # ...Silicon_Labs_CP2102...
   ```
4. **Name your devices** in `devices.json` (patient ID → room/bed, relay ID → floor).
5. **Test, then run it**:
   ```
   cd ~/careconnect-hub
   python3 -m unittest test_careconnect_hub      # 81 tests, about 10 seconds
   python3 careconnect_hub.py
   ```
   Open `http://<pi-ip>:8080`. Click **Enable sound** once per browser.
6. **Start at boot** (edit `User=` and paths in the service file if your username isn't `shiva`):
   ```
   sudo cp careconnect-hub.service /etc/systemd/system/
   sudo systemctl daemon-reload
   sudo systemctl enable --now careconnect-hub
   journalctl -u careconnect-hub -f      # live log
   ```

## Options

| Flag | Default | |
|---|---|---|
| `--port` | auto (CP210x / ttyUSB) | Hub radio serial port |
| `--http-port` | 8080 | Dashboard port |
| `--db` | `careconnect.db` | Request history (SQLite, WAL) |
| `--devices` | `devices.json` | Device names |
| `--relay-timeout` | 110 | Seconds without a check-in before a relay shows offline |
| `--demo` | off | Simulated hub radio and two relays, no hardware needed (no login) |
| `--users` | `users.json` | Dashboard users (salted password hashes, created by `--add-user`) |
| `--add-user NAME` | | Add a user or change their password (asks twice), then exit |
| `--remove-user NAME` | | Remove a user (their sessions end), then exit |
| `--no-login` | off | Dashboard without a login. Bench tests only |

## Dashboard login

The dashboard asks for a user name and password. Add users on the Pi:

```
cd ~/careconnect-hub
python3 careconnect_hub.py --add-user nurse
```

Passwords are stored only as salted PBKDF2-SHA256 hashes in `users.json` (readable
by its owner only). A login lasts 12 hours (one shift) or until the hub restarts.
Five wrong passwords from one device within 5 minutes lock that device out for 5
minutes. **Mark handled** and **Remove from service** record who did it; the
*Recently handled* table shows it under **By**. Until a user exists the dashboard
shows a setup page, but calls are still stored and confirmed.

## Signed LoRa frames

Every LoRa frame carries the sender's ID, a counter and a 4-byte signature made
with the building's network key (menuconfig *LoRa Radio* → *Network key*). The hub
radio drops frames with a wrong signature or an old counter, counts them in its
`status` line (`bad_sig`, `replayed`) and on its OLED (`Fake/replay n/m`), and
this service logs a `SECURITY:` warning whenever either count goes up.

## Airtime limit

Every board keeps to 1% airtime an hour (India G.S.R. 853(E), 25 mW e.r.p.:
36 s on air in any 60 minutes). A frame that would go over is held back, not sent.
Calls (alerts, their ACKs, forwards and confirmations) may use the whole limit;
routine frames (check-ins, replies to check-ins, clears) stop at 70% of it.

- The hub radio's `status` line carries `air_ms` (time on air in the last hour),
  `air_limit_ms` and `air_held` (replies held back since it started). The dashboard
  shows `airtime 0.42%` next to *Hub radio online*, in red from 70% of the limit.
- The Pi logs `AIRTIME:` warnings when the hub radio passes 70% or holds replies back.
- A held-back FWD_ACK is covered by the relay's retry. A held-back clear comes back as
  `{"ev":"cleared",...,"ok":false,"why":"airtime"}` and is sent again at the relay's
  next check-in.

## Notes

- **Only one program can open the hub radio's serial port.** Close `idf.py monitor`
  before starting the hub, and stop the hub (`sudo systemctl stop careconnect-hub`)
  before reflashing the hub radio from the Pi.
- If the Pi software stops, the hub radio does **not** confirm calls on its own.
  Relays keep the calls, show **HUB LOST**, and sound their buzzers. When the hub
  comes back, relays send everything they held.
- "Mark handled" while the hub radio is unplugged is not lost: the Pi resends the
  clear when that relay next checks in and listens (within about a minute). If a relay still shows
  calls the hub has already handled, the Pi tells it to clear its list.
- The SQLite database runs with `synchronous=FULL`, so a confirmed call survives a
  power cut. An SSD instead of the SD card makes each save faster.
- The dashboard has no login. Keep it on the hospital's internal network.
