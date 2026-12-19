# CareConnect Phase 1: LoRa-only link to the hub

Phase 1 replaces the relay's USB cable to the Pi with a LoRa link. After this,
the only wire in the system is the Pi's own network connection.

```
Patient button --LoRa--> Floor relay --LoRa--> Hub radio --USB--> Raspberry Pi --> Dashboard
                         (OLED, queue)          (new role)        (stores, then confirms)
```

## What changed

| Part | Change |
|---|---|
| All boards | **SF7** and the new floor channel **865.2325 MHz** (menuconfig: *Nurse Call System - LoRa Radio*). The old 866.0 MHz sat 15 kHz from a LoRaWAN default channel. **Every board must be reflashed**, or old and new boards will not hear each other. |
| Floor relay | Forwards every call to the hub over LoRa and keeps it queued until the hub confirms it was stored. Keeps listening to patients while it waits. Fast retries, then every 5 s, then every 30 s, slowing to every 2 minutes in a long outage (Update 10), forever. Checks in every 45 seconds (reply wanted every second time); shows **HUB LOST** on the OLED (and sounds a buzzer, if fitted) when the hub stops answering. Emergencies jump the queue. No USB link to the Pi any more. |
| Hub radio (new role) | The board on the Pi's USB port. Passes LoRa frames to the Pi and sends the Pi's replies. It never confirms a call on its own. |
| Pi hub | Saves each call in SQLite first (WAL, `synchronous=FULL`), then tells the hub radio to confirm it. Drops duplicate copies. Answers relay check-ins. "Mark handled" clears the call from the relay's OLED over LoRa. Every serial line carries a CRC. |
| Dashboard | Shows the hub radio and each floor relay, with a warning when a relay stops checking in. |
| IDs | Patient, relay and stress-board IDs are now in menuconfig: `CC_PATIENT_ID`, `CC_RELAY_ID`, `CC_STRESS_BOARD_ID`. |

Checked before delivery: all four roles (patient, relay, stress, hub radio)
compile with ESP-IDF 5.5.6 and zero warnings; the Pi hub passes 15 unit tests;
the firmware and Pi checksums were compared on sample lines and match.
**Not yet tested on real boards.** That is what the steps below are for.

## Boards

**With two boards** (your setup now):

| Board | Role | Plugged into |
|---|---|---|
| The board now on the Pi | **Hub radio** | Pi USB |
| The COM3 board | **Floor relay**, with test calls | PC USB (or any USB power) |

The relay's own **PRG button** creates a test call, exactly as if a patient had
pressed: it is queued, shown on the OLED, forwarded, confirmed by the hub, and
cleared from the dashboard. Each press cycles EMERGENCY, NURSE, FOOD, CLEANER.
Test calls come from ID **02FE** ("Relay test button" on the dashboard).
Press PRG only after the relay has started: holding it while plugging the board
in puts it into flashing mode instead.

The one thing two boards cannot test is a patient button talking to the relay
on the new channel. That code is unchanged from Run 1 (175 of 175 delivered,
at SF9), so test it again when a third board arrives (test 2b).

**With three boards** add a patient or stress board. Production needs one
relay per floor plus the hub radio, so a third Heltec (about ₹2,100) is worth
ordering now.

## Step 1: update the Pi

From the PC (PowerShell), copy the new hub folder:

```
scp -r C:\Users\ShivaHazari\Desktop\testing\hub shiva@10.199.13.54:~/careconnect-hub-new
```

On the Pi:

```
sudo systemctl stop careconnect-hub
cp ~/careconnect-hub/careconnect.db ~/careconnect-hub-new/        # keep your history
mv ~/careconnect-hub ~/careconnect-hub-old && mv ~/careconnect-hub-new ~/careconnect-hub
cd ~/careconnect-hub && python3 -m unittest test_careconnect_hub   # expect: Ran 29 tests ... OK
```

Leave the service stopped until the hub radio is flashed (Step 2).

## Step 2: flash the hub radio

Unplug the board from the Pi and plug it into the PC. In the ESP-IDF command
prompt:

```
cd C:\Users\ShivaHazari\Desktop\testing
idf.py -B build_hub -DCC_ROLE_HUB=1 -p COMx flash monitor
```

Expect `Role: Hub Radio` and `SX1262 initialized (865.2325 MHz ... SF7 ...)`.
The OLED shows **HUB RADIO 0100** and **Pi: NOT CONNECTED** (normal for now).
Close the monitor (Ctrl+]), plug the board back into the Pi, then on the Pi:

```
sudo systemctl start careconnect-hub
journalctl -u careconnect-hub -f
```

Expect `Connected to hub radio on /dev/serial/by-id/...` and `Hub radio 0100 started`.
Within 10 s the hub radio's OLED changes to **Pi: OK**.

## Step 3: flash the floor relay (the COM3 board)

```
idf.py -B build_relay -DCC_ROLE_RELAY=1 -p COM3 flash monitor
```

Expect `Relay 0xF201 on 865.2325 MHz SF7 -> hub 0x0100`, then within about
5 seconds `Heartbeat #1 -> 0x0100` and `HUB link OK`. The OLED footer shows
**Q0 HUB OK**. On the Pi log: no errors; the dashboard shows a green **F201** chip.

## Step 4 (third board only): flash the patient or stress board

Patient button:
```
idf.py -p COMz flash monitor
```
Stress board instead:
```
idf.py -B build_stress -DCC_ROLE_STRESS=1 -p COMz flash monitor
```

The `sdkconfig` is shared by all build folders. If you flash a second patient
or stress board later, change its ID first with `idf.py menuconfig`
(Nurse Call System → Patient / Stress Test → ID), and add the ID to `hub/devices.json`.

## Step 5: tests

Run them in order. Write down pass or fail for each.

| # | Test | How | Pass when |
|---|---|---|---|
| 1 | Check-in | Power the relay | Relay footer **Q0 HUB OK** within 10 s; dashboard chip **F201** green |
| 2 | One call | Press the relay's **PRG** button once | Relay popup **EMERGENCY**; relay log `HUB confirmed [0x02FE] #... after 1 tries`; dashboard card **Relay test button** within 2 s, showing **via F201** |
| 2b | Patient button (third board only) | Press NURSE on the patient | Patient shows ACK; relay popup; dashboard card within 2 s |
| 3 | Handled | Click **Mark handled** | Card moves to history; the row leaves the relay OLED within 2 s; Pi log `Relay F201 confirmed clear` |
| 4 | Hub down | `sudo systemctl stop careconnect-hub`, then press PRG 3 times | Relay shows **HUB LOST** within 5 s of the first call; footer **Q3**; all 3 calls on the relay OLED |
| 5 | Hub back | `sudo systemctl start careconnect-hub` | Within 30 s footer back to **Q0 HUB OK**; dashboard shows exactly those 3 calls, each once |
| 6 | Hub radio unplugged | Unplug the hub radio's USB for 1 minute, press PRG twice, plug it back | Same as tests 4 and 5 |
| 7 | Reliability | Automatic test calls (below), at least 500 calls | Relay `TEST SUMMARY` shows made = confirmed (apart from calls still waiting) **and** the Pi stored the same number |

**Automatic test calls for test 7.** On the PC:

```
idf.py menuconfig
```
Nurse Call System - Floor Relay Configuration → **Automatic test call every ... ms** → `10000`.
Save, then reflash the relay (`idf.py -B build_relay -DCC_ROLE_RELAY=1 -p COM3 flash monitor`).
About 360 calls an hour; leave it running for 90 minutes. Every 50 calls the
relay prints `TEST SUMMARY made=... confirmed=... waiting=...`.

Count what the Pi stored (on the Pi):

```
python3 -c "import sqlite3;print(sqlite3.connect('/home/shiva/careconnect-hub/careconnect.db').execute(\"select count(*) from alerts where src='02FE'\").fetchone()[0])"
```

Pass: the Pi's count equals the relay's `made` (minus any still `waiting`). If it
is lower, save the relay log and the Pi log
(`journalctl -u careconnect-hub --since "2 hours ago" > hub.log`) and send them to me.
When finished, set the interval back to `0`. Before installing a relay in a ward,
switch test calls off (**Test calls from the relay's PRG button** → off).

## Update 1: backup channel and faster relay alarm

**Why.** If a floor relay is dead (power, fault), a button on that floor used to
give up after 5 tries and the call was lost; the dashboard noticed the dead relay
only after 5 minutes.

**What changed.**

| Part | Change |
|---|---|
| Patient button | After 5 unanswered tries on its own floor channel, it sends the same call (same message number) on a neighbouring floor's channel, up to 4 tries, marked **backup**. Settings: *Patient Role* → *Own floor channel*, *Backup channel*, *Tries*. Backup is off (0) until you set it. |
| Floor relay | Accepts backup calls like any other (ACK, screen, queue, forward), logs `BACKUP: its own floor relay did not answer`, and passes the flag to the hub. Checks in every 45 s instead of 2 min, asking for a reply every second time, so hub airtime stays about the same. |
| Hub radio | Passes `"backup"` and `"ack"` to the Pi. |
| Pi hub | Shows backup calls as **via F301 (backup)** and logs a warning. Answers only check-ins that ask for a reply. A relay shows offline after **110 s** without a check-in (was 300 s). 24 unit tests. |

Channel plan for the backup setting: floor 1 and 4 use P1 865232500, floors 2
and 5 use P2 865532500, floors 3 and 6 use P3 866125000. Floor 4's backup is
floor 3 (P3) or floor 5 (P2), whichever relay it reaches better.

**Bench test (needs the third board as the patient button).** One relay is
enough: give the patient an "own floor" channel no relay listens on, which is
exactly what a dead relay looks like.

1. Patient: `idf.py menuconfig` → *Nurse Call System - Patient Role Configuration* →
   *Own floor channel* `865532500`, *Backup channel* `865232500`. Save, flash
   `idf.py -p COMz flash monitor`.
2. Press NURSE. Expect 5 `Own floor attempt ... no ACK` lines (about 3 s), then
   `trying backup channel 865.2325 MHz` and `ACKNOWLEDGED by relay F201 on the
   BACKUP channel`. Patient OLED: **ACK from F201 BACKUP**.
3. Relay log: `... BACKUP: its own floor relay did not answer`. Dashboard card:
   **via F201 (backup)**. Pi log: `... reached the hub through F201 on the BACKUP channel`.
4. Mark handled: the call leaves F201's screen as usual.
5. Set *Own floor channel* back to `0` before the board goes on a ward.

**Faster alarm test.** Unplug the relay's power. Pass: the dashboard banner shows
F201 has not checked in within 2 minutes (110 s plus up to 45 s since its last
check-in). Plug it back: green again within a few seconds.

## Update 2: SF9 between relays and the hub, fewer hub replies

**Why.** The walk test showed SF7 does not reach the ground floor well. SF9 hears
signals about 5 dB weaker, but each frame takes 165 ms instead of 46 ms, so the
hub radio must transmit less to stay under 1%.

**What changed.**

| Part | Change |
|---|---|
| All boards | New setting *LoRa Radio* → *Relay-to-hub link spreading factor*, default **9**. Buttons and the floor stay at SF7. |
| Floor relay | Switches to SF9 for every message to the hub and its reply window, then back to SF7. Asks the hub for a check-in reply only when it has heard nothing from the hub for **5 minutes** (*Floor Relay* → *Ask the hub for a reply at least every ... seconds*, 60–600). A confirmed call or a clear counts as hearing from the hub. After a check-in it listens about 1 s for clears when its screen has calls. |
| Hub radio | Listens only at SF9 (no longer hears buttons directly). Sends clears one at a time, each after the relay confirmed the previous one. |
| Pi hub | Holds "Mark handled" for SF9 relays and sends it right after the relay's next check-in (at most 3 per check-in; one "clear all" when nothing is left open for that relay). The clear replaces the check-in reply. 29 unit tests. |

**What you will notice.** "Mark handled" now leaves the relay's screen within
about 50 s, at its next check-in, instead of 2 s. The dashboard is still instant.
The relay is deaf to its floor for under a second around each message to the hub;
the button's retries (and the backup channel) cover that.

**Airtime (hub radio, 1% limit).** At SF9 about 80 calls an hour across the
building; at SF8 about 180. Each relay uses about 0.5% at SF9. If the building is
busier than that, set the link to 8.

**Flash.** Both the relay and the hub radio must be reflashed: a relay at SF9 and
a hub radio at SF7 cannot hear each other. Patient buttons do not change.

**Tests (two boards).** Repeat tests 1–6 from Step 5 with these changes:

| # | Pass when |
|---|---|
| 1 | Relay log `-> hub 0x0100 at SF9`; hub radio OLED line 2 `... SF9`; footer **HUB OK** within 10 s |
| 2 | As before: dashboard card within 2 s, relay log `HUB confirmed ... after 1 tries` |
| 3 | Card leaves the dashboard at once; the row leaves the relay OLED **within about 50 s**; relay log `Hub marked [0x02FE] ... handled`; Pi log `Relay F201 confirmed clear` |
| 4–6 | As before |
| 8 | Leave the relay idle (no calls) for 6 minutes: relay log shows `reply wanted` about every 5 minutes and **no** HUB LOST; the other check-ins have no reply |
| 9 | Walk test again with the relay on each floor: dashboard chip signal strength and **HUB OK**. Note the dBm per floor and send it to me |

## Update 3: waiting calls survive a relay power cut

**Why.** The relay kept its queue only in RAM. If it lost power while the hub was
down, every call it had already ACKed to a patient was lost, and the patient had
been told the call was safe.

**What changed.**

| Part | Change |
|---|---|
| Floor relay | Saves its forward queue and its screen list to flash (NVS) after every change, and always **before** it ACKs a patient or a child relay. On start-up it restores both, retries the calls from the start, and logs `Restored N call(s) ...`. New files `components/role_relay/relay_store.cpp` and `relay_store.h`. New setting *Floor Relay* → *Save waiting calls to flash*, default on. |
| Hub radio, Pi hub, buttons | No change. A restored call the hub already stored is dropped as a duplicate, as before. |

**What you will notice.** Nothing in normal use. A save takes a few milliseconds;
the log warns `Flash save took ... ms` if one ever takes over 100 ms. Screen rows
restored after a restart show their age from 0 s, because the relay cannot know how
long it was off. If the hub handled a call while the relay was off, the row is
removed at the relay's next check-in, as in Update 2.

**Flash.** Only the relay:

```
idf.py -B build_relay -DCC_ROLE_RELAY=1 -p COM3 flash monitor
```

The first start after flashing logs `No saved calls (first start or empty flash)`.
Normal flashing keeps saved calls. To wipe them, run
`idf.py -B build_relay -p COM3 erase-flash` before flashing.

**Tests (two boards).**

| # | Do this | Pass when |
|---|---|---|
| 10 | `sudo systemctl stop careconnect-hub`. Press PRG 3 times. Wait for **Q3 HUB LOST**. Unplug the relay's USB for 10 s, plug it back in. | Relay log `Restored 3 call(s) waiting for the hub and 3 screen row(s)`; OLED footer **Q3**; all 3 rows on screen |
| 11 | `sudo systemctl start careconnect-hub` | Within about 30 s: relay `HUB confirmed` for all 3; footer **Q0 HUB OK**; 3 cards on the dashboard, `count 1` each (no duplicates) |
| 12 | With the hub running, press PRG once, wait for the card, unplug the relay for 10 s, plug back in | Relay log `Restored 0 call(s) ... and 1 screen row(s)`; nothing sent twice. Mark the card handled: the row leaves the relay screen at its next check-in |
| 13 | Power cut **during** a call: stop the hub, press PRG and unplug the relay within 1 s of the press | After replug the call is restored (log `Restored [0x02FE] #...`) and delivered once the hub is started |

Send me the relay log and the Pi log from tests 10 and 11.

## Update 4: button check-ins (dead buttons are no longer invisible)

**Why.** A button only transmitted when pressed. A flat battery, a broken button or
one carried out of the room was invisible until a patient pressed it and nothing
happened.

**What changed.**

| Part | Change |
|---|---|
| Patient button | Wakes every **15 minutes** (*Patient Role* → *Check-in every ... minutes*) and once at power-on, sends a CHECKIN frame with its battery level, and waits for the relay's ACK (3 tries). A call counts as a check-in. Optional battery measurement through an ADC pin (*Battery measurement ADC GPIO*, off by default for USB-powered boards; Heltec V3: GPIO 1, divider 4900, switch GPIO 37). Below *Low battery below ... mV* (3500) the check-in is marked low. Calls now carry the measured battery instead of a fixed 3910. |
| Floor relay | ACKs check-ins and keeps a list of up to 48 buttons it hears (saved to flash, so it survives a restart). Reports to the hub only when something changes: **BTN OK** (first heard, back again, battery changed by 100 mV), **NO SIGNAL** (silent for *Button missing after ... minutes*, default 50), **LOW BATT**. Reports go through the forward queue with FWD_ACK, behind any calls. The OLED shows `BTN!n` in the header when buttons need attention and lists them when there are no calls. The PRG test button: a **long press (2 s)** is a check-in from 02FE, alternating low and normal battery. |
| Hub radio | **Bug fix from Update 2:** it now passes the relay's `listen` and `poll` flags to the Pi. Before, the Pi never knew a relay was on the SF9 link, so "Mark handled" reached the relay's screen only at its 5-minute reply check-in instead of within about 50 s. |
| Pi hub + dashboard | Stores button reports (`buttons`, `button_events` tables), confirms them like calls, never shows them as calls. New **Patient buttons** section: problem cards, a table of every button with status, battery and relay, an amber banner for a button with no signal, and a low tone when one goes silent. Buttons named in `devices.json` that no relay has reported show **NOT HEARD YET**. **Remove from service** on a NO SIGNAL button tells its relay to stop expecting it. 39 unit tests. |

**Airtime.** A check-in and its ACK take about 90 ms at SF7 every 15 minutes per
button: about 0.25% of the floor channel for 25 beds. Button reports to the hub
happen only on changes.

**Flash and update.** Everything changes this time:

1. Copy the hub files to the Pi and restart it, as in Step 1:
   ```
   cd C:\Users\ShivaHazari\Desktop\testing\hub
   scp careconnect_hub.py test_careconnect_hub.py README.md shiva@10.87.187.54:~/careconnect-hub/
   scp static\index.html shiva@10.87.187.54:~/careconnect-hub/static/
   ```
   On the Pi: `cd ~/careconnect-hub && python3 -m unittest test_careconnect_hub` (39 tests, OK), then
   `sudo systemctl restart careconnect-hub`.
2. For a quick bench test, set *Floor Relay* → *Button missing after ... minutes* to **2** in
   `idf.py menuconfig` (set it back to 50 afterwards).
3. Flash the hub radio, then the relay:
   ```
   idf.py -B build_hub -DCC_ROLE_HUB=1 -p COMx flash
   idf.py -B build_relay -DCC_ROLE_RELAY=1 -p COM3 flash monitor
   ```

**Tests (two boards).** The relay's PRG button plays the patient button 02FE.

| # | Do this | Pass when |
|---|---|---|
| 14 | Hold PRG for 2 s, release | Relay log `TEST check-in from 0x02FE, battery 3400 mV LOW`, then `Button 0x02FE: LOW BATT (3400 mV) queued for the hub` and `HUB confirmed [0x02FE]`. Dashboard → Patient buttons: **Relay test button, LOW BATTERY, 3.40 V**. No call card. |
| 15 | Hold PRG for 2 s again | Status **OK, 3.95 V**; the low-battery card goes |
| 16 | Do nothing for 2 minutes | Relay log `Button 0x02FE silent for 2 min: NO SIGNAL`; relay OLED `NO SIGNAL 02FE`; dashboard amber banner and a **NO SIGNAL** card |
| 17 | Short-press PRG once | A call card appears and the button is back to **OK** (a call proves it is alive) |
| 18 | Unplug the relay for 10 s, plug it back | Relay log `Restored 1 known button(s); each must check in within 2 min`. Nothing new on the dashboard until it goes NO SIGNAL again after 2 minutes |
| 19 | On the NO SIGNAL card click **Remove from service** | Card and table row go at once; within about 50 s relay log `Hub removed button 0x02FE from service`, and the relay OLED no longer lists it |
| 20 | Mark a call handled | The row leaves the relay OLED **within about 50 s** (the Update 2 fix) |

**With a third board as the patient button:** set *Check-in every ... minutes* to 1
and the relay's missing time to 4. Power the button on: its OLED shows
`Check-in OK F201` and the dashboard lists it as OK. Unplug it: NO SIGNAL after 4
minutes. Plug it back: OK again within a minute.

Send me the relay log and a screenshot of the dashboard after tests 14–17.

## Update 5: security (signed LoRa frames and a dashboard login)

**Why.** Anyone with a ₹2,000 LoRa board could send fake calls, fake "handled"
messages, or record a real call and play it back later. The dashboard was open to
anyone on the network.

**What changed.**

| Part | Change |
|---|---|
| All boards | Every frame now carries the sender's ID, a counter that only goes up, and a 4-byte signature (SipHash-2-4 with a 128-bit network key). A board drops frames with a wrong signature and frames whose counter is not newer than the last one it accepted from that sender. Frames grow from 14 to 24 bytes: about 62 ms at SF7, 206 ms at SF9. New settings *LoRa Radio* → *Sign every LoRa frame* (on) and *Network key*. New files `components/proto/cc_secure.cpp` and `include/cc_secure.h`. |
| Hub radio | Counts dropped frames, shows `Fake/replay n/m` on its OLED, and reports them to the Pi. |
| Pi hub | Logs a `SECURITY:` warning when the hub radio drops frames. Dashboard login (user name and password, 12-hour sessions, lock-out after 5 wrong passwords). Records who marked each call handled. 48 unit tests. |

**Airtime.** Longer frames cost about 25% more airtime. At SF9 the hub radio
now stays under 1% for about 65 calls an hour across the building (was 80).

**Every board must be flashed with the same setting and key.** A board with the
old firmware or another key can no longer talk to the others.

1. **Choose a network key** (32 hex characters). The default works for the bench but is
   in the source code, so it is no secret. To make your own, in PowerShell:
   ```
   -join ((1..16) | ForEach-Object { '{0:x2}' -f (Get-Random -Max 256) })
   ```
   Put it in `idf.py menuconfig` → *Nurse Call System - LoRa Radio* → *Network key*. Keep it
   out of chats and shared documents.
2. **Flash every board**, hub radio first:
   ```
   idf.py -B build_hub -DCC_ROLE_HUB=1 -p COMx flash
   idf.py -B build_relay -DCC_ROLE_RELAY=1 -p COM3 flash monitor
   ```
   (and any patient or stress board).
3. **Update the Pi** (note the new `login.html`):
   ```
   cd C:\Users\ShivaHazari\Desktop\testing\hub
   scp careconnect_hub.py test_careconnect_hub.py README.md shiva@10.87.187.54:~/careconnect-hub/
   scp static\index.html static\login.html shiva@10.87.187.54:~/careconnect-hub/static/
   ```
   On the Pi:
   ```
   cd ~/careconnect-hub && python3 -m unittest test_careconnect_hub
   python3 careconnect_hub.py --add-user nurse
   sudo systemctl restart careconnect-hub
   ```
   The tests should end with `Ran 48 tests ... OK`.

**After erasing a board's flash** (`erase-flash`), restart the boards that listen to
it (its relay or the hub radio). Erasing resets that board's counter, and until
they restart the listeners treat its new frames as played-back old ones.

**Tests.**

| # | Do this | Pass when |
|---|---|---|
| 21 | Start the relay | Log `... ms per frame, signed)`, then `Frame counter epoch N` and `HUB link OK` |
| 22 | Short-press PRG | Call on the dashboard as before; `HUB confirmed` in about 450–550 ms |
| 23 | Flash the relay with a **different** network key, press PRG | Relay shows **HUB LOST** (nothing is confirmed); hub radio OLED `Fake/replay n/0`; Pi log `SECURITY: hub radio dropped ... wrong signature`. Flash the right key back: **HUB OK** again |
| 24 | Open the dashboard | Login page. A wrong password says so; after 5 wrong ones it locks for 5 minutes |
| 25 | Log in, mark a call handled | Your name top right with **Log out**; *Recently handled* shows your name under **By** |
| 26 | Unplug and replug the relay, then the hub radio | Each logs a higher `Frame counter epoch`; calls still work with no HUB LOST afterwards |

Replay protection is checked by the automated tests (a played-back frame needs a
radio that records and resends, which these boards cannot do on their own).

## Update 6: hourly airtime limit (duty cycle)

**Why.** India's licence-exempt rules for 865–868 MHz (G.S.R. 853(E), 10 December
2021) allow a non-specific short range device 25 mW e.r.p. at a **1 % duty cycle**.
EN 300 220, which the rules refer to, measures it over one hour: at most **36 s on air
in any 60 minutes**. Our 14 dBm is right at 25 mW, so this is the category to meet.
Until now nothing in the firmware counted airtime. In normal use the boards stay well
under the limit, but during a hub outage a relay sent a forward retry *and* a
heartbeat every 30 s: about 1.4 %, over the limit.

**What changed.**

| Part | Change |
|---|---|
| All boards | The radio counts its own time on air per minute and keeps the last 60 minutes. A frame that would go over the limit is **not sent** (`radio_send()` returns `RADIO_TX_NO_AIRTIME`). The count is kept in RTC memory, so it survives deep sleep and software resets. New files `components/proto/cc_airtime.cpp` and `include/cc_airtime.h`, with a host test in `components/proto/test_host/`. |
| All boards | Two shares: **calls** (patient alerts, their ACKs, forwards and FWD_ACKs of calls) may use the whole limit; **routine** frames (heartbeats, check-in ACKs, button status, clears) stop at **70 %** of it. Calls always have room. |
| Floor relay | Checks airtime before it switches to SF9, so a held frame costs no retune. A held call stays first in the queue (and in flash) and goes out as soon as it fits; the log says `Airtime limit: holding [....] for N s`. A held button report never blocks a call behind it. **No heartbeats while the hub is lost and calls are queued**: the forward retries already ask the hub. That halves the airtime of an outage (0.7 % instead of 1.4 %). Heartbeat log lines show `airtime 0.4%`; the idle OLED shows `Air 0.4%`, or **AIR LIMIT** (inverted) once routine frames have stopped. |
| Hub radio | Same limit. A CLEAR it cannot send is handed back to the Pi at once (`"why":"airtime"`), and the Pi sends it again at the relay's next check-in. OLED line 2 shows `Air0.4%`. Status to the Pi includes `air_ms`, `air_limit_ms`, `air_held`. |
| Pi hub | Logs `AIRTIME:` warnings when the hub radio passes 70 % of its limit or holds replies back. The dashboard shows `airtime 0.42%` next to *Hub radio online* (red from 70 %). 52 unit tests. |

**New settings** (*LoRa Radio*): *Keep to an hourly airtime limit* (on), *Airtime limit
per hour* (10 = 1 %), *Share of the limit routine frames may use* (70 %), *Let calls go
out even when the hourly limit is used up* (off).

**How much traffic fits** (24-byte frames: SF7 62 ms, SF9 206 ms; 1 % = 36 s an hour).

| Board | Airtime per hour | Of the 1 % limit |
|---|---|---|
| Floor relay, 20 buttons | Heartbeats every 45 s at SF9: 15.6 s. Check-in ACKs at SF7: 5 s. Each call: forward + patient ACK + CLEAR_ACK, about 0.47 s | 57 % before any call; **84 % at 20 calls an hour** |
| Floor relay, hub lost | One forward retry every 30 s at SF9 (no heartbeats now): 24.7 s, plus check-in ACKs | 82 % |
| Hub radio | HB_ACK to each relay every 5 min: 2.5 s per relay. Each call: FWD_ACK + CLEAR, about 0.41 s | 4 relays and 60 calls an hour: 96 % |
| Patient button | A call is at most 9 tries of 62 ms; 4 check-ins | far below |

So a floor relay with 20 buttons handles about **30 calls an hour**, and the hub radio
about **60 calls an hour with 4 relays (50 with 6)**. The relay's routine frames reach
their 70 % share at about 22 handled calls an hour on that floor. After that its
heartbeats pause until airtime frees up: calls still work, but the dashboard can show
the relay as offline.

Ways to get more room, each with a cost:
- **Relay heartbeat 45 s → 90 s** (*Floor Relay* → *Heartbeat interval*): saves 7.8 s an
  hour per relay. A dead relay then shows on the dashboard after about 4 minutes instead
  of 2, and "Mark handled" can take up to 90 s to reach the relay screen.
- **SF8 for the hub link**, if the walk test allows it: 113 ms instead of 206 ms per
  frame, almost twice the traffic on both the relay's hub side and the hub radio.
- **HB_ACK less often** (*Ask the hub for a reply at least every ... seconds*, 300 → 600):
  frees hub radio airtime; an idle relay then notices a dead hub after about 10 minutes.
- **The "tracking, tracing and data acquisition" category** (2.5 % for devices, 10 % for
  a network access point, up to 500 mW) needs adaptive power control and the test lab's
  agreement. Do not raise *Airtime limit per hour* without that.

**Flash every board** (the radio code changed on all of them), hub radio first, then
the relay and any patient or stress board, as in Update 5. **Update the Pi**:
```
cd C:\Users\ShivaHazari\Desktop\testing\hub
scp careconnect_hub.py test_careconnect_hub.py README.md shiva@Shiva6902.local:~/careconnect-hub/
scp static\index.html shiva@Shiva6902.local:~/careconnect-hub/static/
```
On the Pi: `cd ~/careconnect-hub && python3 -m unittest test_careconnect_hub` (should
end `Ran 52 tests ... OK`), then `sudo systemctl restart careconnect-hub`.

**Tests.** 27 uses the normal setting. For 28–30, in `idf.py menuconfig` set *LoRa
Radio* → *Airtime limit per hour* to **1** (0.1 % = 3.6 s an hour, so the limit is
reached in minutes) and flash **only the relay**. Test 31 sets it back to **10** (the
setting is shared by every board you build).

| # | Do this | Pass when |
|---|---|---|
| 27 | Start the hub radio and the relay (limit 10) | Both logs: `Airtime limit 1.0% an hour (36000 ms; routine frames up to 25200 ms)`. Relay heartbeat lines end `airtime 0.x%`; hub OLED `Air0.x%`; dashboard `airtime 0.xx%` |
| 28 | Relay at limit 1: leave it running about 10 minutes | Relay log `Held back a routine frame ... hourly airtime limit`; idle OLED **AIR LIMIT**. The dashboard may then show the relay offline (its heartbeats stopped): expected at this bench setting |
| 29 | Short-press PRG once | The call still reaches the dashboard (calls have their own share) |
| 30 | Short-press PRG 5 more times, a few seconds apart | After 4 or 5 calls: log `Airtime limit: holding [02FE] #n NURSE for N s` (N is long at this setting). The held calls stay on the relay OLED, and no more `FWD` lines appear |
| 31 | Set the limit back to **10** and flash the relay | Start-up log `Restored n call(s)`; they reach the dashboard within a few seconds. None lost, none twice |
| 32 | Stop the hub service (`sudo systemctl stop careconnect-hub`), short-press PRG, wait 3 minutes | After `HUB LOST`, the log shows `FWD ... (try n)` every 5 s for the first minute, then every 30 s, and **no** `Heartbeat` lines while the call waits. Start the hub again: the call arrives on the next retry |

## Update 7: building for 2 or 3 floors

**Why.** With more than one relay, every board needs its own ID and channel, and the
relays on floors 2 and 3 must reach the hub on P1. Doing that by hand in one shared
`sdkconfig` is how a board ends up with another board's settings.

**What changed.**

| Part | Change |
|---|---|
| `cc_build.ps1` (new) | Builds and flashes one board: `hub`, `relay1`–`relay3`, `patient1`–`patient3`. Each gets its own build folder and settings, made fresh from `sdkconfig` + `boards\common.cfg` + the board's file (+ `bench.cfg` with `-Bench`). It checks the built settings and does not flash if one is wrong. `-NewKey` makes the building's network key in `boards\network_key.txt`. |
| `boards\*.cfg` (new) | The plan: floor 1 on P1 (F101), floor 2 on P2 (F201), floor 3 on P3 (F301); relays on floors 2 and 3 talk to the hub on P1. Buttons `0x<floor>0<bed>`, backup on the neighbouring floor. |
| Floor relay | The start-up log says `on the hub's channel` for a relay whose floor is on another channel than the hub. Help text of *Upstream channel* updated. No change in behaviour. |
| `hub\devices.json` | Names for F101, F201, F301 and their test buttons. |

**How to use it, airtime for 2 and 3 floors, and first checks (tests 33–37):** see
`boards\README.md`.

## Update 8: a confirmed call counts as a check-in

**Why.** A relay's heartbeat at SF9 costs 206 ms. Every ~47 s that is 15.6 s an hour,
43 % of its airtime. With 20 buttons, routine frames reached their 70 % share at about
23 handled calls an hour, and then the heartbeats paused: calls still worked, but the
dashboard could show the relay offline. On a busy floor the heartbeat adds nothing,
because every call the hub stores already proves the relay is alive.

**What changed.**

| Part | Change |
|---|---|
| Floor relay | When the hub confirms one of the relay's own calls, the next heartbeat moves to a full interval after it. With calls on its screen (poll mode) the forward carries the "listening" flag and the relay keeps listening after the FWD_ACK, so the hub can send its clears then, as it does after a heartbeat. The next heartbeat log line says `after N call(s)`. Calls carried for a child relay do not count (the Pi records the child relay, not this one). |
| Hub radio | The `fwd` event to the Pi includes `"listen"`. |
| Pi hub | After confirming a forward with `"listen"`, it sends that relay's pending clears (up to 3), as after a check-in. 57 unit tests. |

**Result** (20 buttons, simulated over 200 hours of random calls):

| Handled calls an hour | Heartbeats an hour, before → now | Relay airtime, before → now |
|---|---|---|
| 10 | 76 → 71 | 70 % → 67 % |
| 20 | 76 → 66 | 84 % → 78 % |
| 30 | 76 → 62 | 97 % → 88 % |
| 40 | 76 → 58 | 110 % → 99 % |

Routine frames now fill their share at about **40** handled calls an hour (was 23), and
the relay's whole limit at about 40 (was 32).

**Flash all three:** hub radio, relays, and update the Pi (`careconnect_hub.py`,
`test_careconnect_hub.py`; tests end `Ran 57 tests ... OK`). An old Pi or hub radio with a
new relay delays clears until the relay's next heartbeat, which can now be later.

**Tests** (bench relay with test calls, `-Bench` or the old commands).

| # | Do this | Pass when |
|---|---|---|
| 38 | Short-press PRG once, then wait 2 minutes | No `Heartbeat` line for about 45–50 s after `HUB confirmed`; the next one ends `after 1 call(s)`. The dashboard keeps the relay online |
| 39 | With a call on the relay screen, mark it handled on the dashboard, then within 30 s short-press PRG | Right after the new call's `HUB confirmed`, the log shows `Hub marked [....] handled`: the clear came with the call, not at the next heartbeat |
| 40 | menuconfig *Automatic test call every ... ms* = 30000, flash the relay, run 30 minutes | The relay stays online on the dashboard; almost no `Heartbeat` lines; relay `Air` about 0.7 %. (Before this update the same run needed about 1.1 % and would hit the limit.) Set it back to 0 afterwards |

## Update 9: the hub kept stopping call confirmations (test 40 finding)

**What happened.** In test 40 (a call every 30 s, about 120 an hour) the hub stopped
confirming calls at 19:50, 31 minutes into the run. The Pi had stored the call and sent
its `ACK`, but the hub radio logged `Airtime limit: held back a reply ... 25132 of 36000 ms
used` and the relay never got its FWD_ACK.

**Cause.** The Pi's `ACK` command names the patient, message and relay, not the call's
kind. The hub radio therefore built every FWD_ACK with kind 0, and kind 0 is not a call,
so every confirmation counted as a *routine* frame. Routine frames stop at 70 % of the
limit (25.2 s an hour). Once the hub had used 25.2 s, it stopped confirming even
emergencies, which should be allowed the whole 36 s.

Two things filled the hub's routine share quickly:
- After the 19:18 Pi restart the relay sent no heartbeat (confirmed calls count as
  check-ins since Update 8), so the Pi never learned that F101 is in poll mode. Each
  *Mark handled* then went out as a CLEAR at once, 4 tries x 206 ms, while the relay was
  not listening.
- The hub radio restarts when the Pi opens its port. Its airtime count survives the
  restart but cannot tell how long it was off, so it keeps the old hour's total until an
  hour after the restart (safe, but it over-counts).

**What changed.**

| Part | Change |
|---|---|
| Hub radio | Remembers the kind of the last 16 forwards it heard and puts it in the FWD_ACK. A call's confirmation uses the call share (the whole limit); a button status report's uses the routine share; one it cannot place is treated as a call. `acks` and `HBA` in the status count only replies really sent. |
| Pi hub | A forward with `"listen"` marks the relay as poll mode, so after a restart a dashboard clear waits for the relay's next check-in instead of being sent where it cannot be heard. A clear held for airtime is logged once per relay every 10 minutes, not at every check-in. 62 unit tests. |

**Flash the hub radio** and update the Pi (`careconnect_hub.py`, `test_careconnect_hub.py`;
tests end `Ran 62 tests ... OK`). The relays do not change.

After flashing, **unplug the hub radio's USB for 10 seconds**: only a real power cut clears
its airtime count, so the test starts from 0.

**Tests**

| # | Do this | Pass when |
|---|---|---|
| 41 | Repeat test 40 for 45 minutes (`bench.cfg` test call 30000). Every 5 minutes mark the open calls handled | No `No HUB reply` after the first minute; the relay's `TEST SUMMARY` has nothing waiting; the hub chip stays below 1 %. `AIRTIME ... held back` lines for clears are allowed |
| 42 | During test 41, restart the Pi service once (`sudo systemctl restart careconnect-hub`), wait 1 minute, then mark a call handled | The Pi logs `Clear for 10FE will go to relay F101 at its next check-in`, not a CLEAR sent straight away |

Set `CONFIG_CC_RELAY_SELFTEST_INTERVAL_MS` in `boards\bench.cfg` back to 0 when done.

## Update 10: clears and hub outages no longer use up the airtime (test 41 finding)

**What happened.** In test 41 (5 Nov, a call every 30 s) the relay used its routine share
and could not answer clears. The hub radio heard no reply and kept trying: the same clear
again, then the next two, each up to 4 times, after the relay had stopped listening. That
was 10 sends (2.1 s) after every call, so the hub's own airtime ran out and it held back
call confirmations at 35.8 of 36 s. Separately, during the 37-minute outage before it, the
relay's retry every 30 s used most of its hour, so the waiting calls trickled out afterwards.

**What changed.**

| Fix | Part | Change |
|---|---|---|
| A | Hub radio | A clear gets one quick retry (0.4-0.6 s, inside the relay's listening window). If that is not answered either, every pending clear for that relay goes back to the Pi unsent (`"why":"no_answer"`). Worst case 2 sends, 0.4 s, instead of up to 12. |
| B | Pi hub | After a failed or held round, that relay's clears wait for its next heartbeat, or 5 minutes, instead of going out after every call. One log line per round: `Relay F101 did not answer clears; N kept for its next heartbeat or 5 min`. The dashboard shows the call handled at once either way. 66 unit tests. |
| C | Floor relay | The reply to a clear of a call (CLEAR_ACK) uses the call share, so it is not held when calls fill the routine share. It still counts toward the 36 s, and there is at most one per clear. A reply to *remove button* stays routine. |
| D | Floor relay | Slow retries while the hub is silent: every 5 s for 1 minute, every 30 s up to 5 minutes, every 60 s up to 15 minutes, then every 2 minutes. Check-ins while the hub is lost follow the same steps (never more often than every 30 s). A long outage now costs about 6 s an hour instead of 25 s; the first call can take up to 2 minutes to get through once the hub is back. |

**Flash all boards** (hub radio and every relay) and update the Pi (`careconnect_hub.py`,
`test_careconnect_hub.py`; tests end `Ran 66 tests ... OK`). After flashing the hub radio,
unplug its USB for 10 seconds so its airtime count starts from 0 (see Update 9).

**Capacity is unchanged:** at SF9 the hub can confirm and clear about 87 calls an hour for
the whole building. A test faster than that fills the hub's hour by design.

**Tests** (bench relay; set `CONFIG_CC_RELAY_SELFTEST_INTERVAL_MS=60000` in `boards\bench.cfg`
and flash it with `-Bench`; set it back to 0 afterwards).

| # | Do this | Pass when |
|---|---|---|
| 43 | Run 45 minutes (one call a minute). Every 5 minutes mark all open calls handled | Every `HUB confirmed` is on try 1 or 2; the relay log shows `Hub marked ... handled` within a minute of each round of marking; the hub chip stays under 0.8 %; at most one `did not answer clears` line on the Pi in any 5 minutes |
| 44 | Stop the Pi service for 20 minutes (`sudo systemctl stop careconnect-hub`), then start it | Relay log: `try n` every 5 s for 1 minute, every 30 s to 5 minutes, every 60 s to 15 minutes, then every 2 minutes. Within 2 minutes of the restart `HUB link OK`, and the queue is back to 0 within 5 minutes |
| 45 | After test 44, look at the relay's `Air` on its screen | Under 0.7 %: the outage left room for calls (at 30 s retries a long outage alone used 69 % of the hour) |

## Update 11: staff key configuration (6 keys, labels over LoRa)

**What it does.** Each patient button now has six keys. Key 1 is always EMERGENCY. Staff
choose what keys 2 to 6 mean for each floor on the dashboard: a name (up to 12 letters),
an icon, whether the key is in use, and whether it is urgent. The change travels over
LoRa (Pi → hub radio → floor relay → buttons) and shows on the relay's and the buttons'
OLED screens. For this test phase the Heltec boards' own 0.96" OLED is the button screen.

```
Dashboard "Save and send to floor"
  Pi: new version (one counter for all floors), logged with the user name
  → at the relay's next listen window: 6 x LABEL (38-byte signed frames, SF9)
  → relay collects all 6, then uses the set and saves it in flash, answers LABEL_ACK
  → dashboard: "v7 in use on the relay"
Patient presses a key or checks in, reporting its version (v6)
  → relay's ACK says "6 labels follow", then sends them on the floor SF (about 0.5 s)
  → button saves the set in flash and shows it
```

| Part | Change |
|---|---|
| Frames | New `LABEL` (10) and `LABEL_ACK` (11). A LABEL carries 14 extra bytes (icon, flags, 12-letter name) inside the signature, so it is 38 bytes instead of 24. Calls and check-ins carry the button's label version in a field that was unused. Kinds 5 and 6 are calls (they use the call share of the airtime). |
| Pi hub | One label set per floor relay (`label_sets` table) and an audit log of every change (`label_changes`: floor, key, before, after, user, time). New dashboard section **Key settings** with a preview of the button screen, and a change log. A call stores the name its key had when it was pressed, so a later rename does not change old calls. Urgent keys are shown and sorted like emergencies and play the emergency sound. Labels use the same listen windows and wait rules as clears; clears go first. 81 unit tests. |
| Hub radio | `LABEL` command from the Pi; labels share the clear queue (one at a time, one retry, `"why":"no_answer"` on silence) and are reported as `labeled` events with the version the relay now uses. |
| Floor relay | Keeps the floor's set in flash. Its screen lists calls by their label (first 9 letters), and the new-call screen shows the icon and name. Urgent keys use the long buzzer. Sends the set to any button whose version differs, straight after its ACK. A button heard on the backup channel (another floor) is not sent this floor's labels. |
| Patient button | Keys 5 and 6 on GPIO 2 and 3 (`CC_BTN_KEY5`/`CC_BTN_KEY6`, -1 = not fitted). Shows the key's icon and name when pressed, the six keys on the power-on screen, and "(key not set up)" for a key staff have not set. An unset key still sends its call: a press is never lost. **Keys 2 + 3 held together for 3 s** = staff gesture: the button checks in asking for the whole set and shows UPDATED or NO CHANGE. Screen brightness is a setting (`CC_PATIENT_OLED_CONTRAST`, default full). |

**Wiring the two new keys (bench).** Same as keys 1 to 4: one side of the push button to
3.3 V, the other to the GPIO. The firmware uses the chip's internal pull-downs.

| Key | GPIO (Heltec V3 header) |
|---|---|
| 5 | GPIO 2 |
| 6 | GPIO 3 |

**Flash every board** (hub radio, relays, patients; `.\cc_build.ps1 <board> -Port COMx`) and
update the Pi (`careconnect_hub.py`, `static\index.html`, `test_careconnect_hub.py`; tests end
`Ran 81 tests ... OK`). Older buttons and relays do not understand LABEL frames: flash them all.

**How long a change takes.** The relay hears the hub only right after its own check-in
(poll mode, SF9). It listens after every heartbeat when it has calls on its screen, and at
least every `CC_RELAY_HUB_CHECK_S` (300 s) otherwise. So a change reaches the relay within
about 5 minutes, and a button at its next press or its next check-in (15 minutes). For the
home test you can set `CONFIG_CC_RELAY_HUB_CHECK_S=60` in `boards\common.cfg`, and use the
keys 2 + 3 gesture on a button instead of waiting.

**Airtime.** Sending a set to one button costs the relay about 0.5 s of its routine share.
After a change on a floor of 30 buttons that is about 15 s, spread over the 15 minutes
in which the buttons check in. If the routine share is used up, the relay ACKs without
labels and the button gets them next time.

**Tests**

| # | Do this | Pass when |
|---|---|---|
| 46 | Flash everything. Power on a patient button with no labels saved | Its screen lists keys 1-6: EMERGENCY, NURSE, FOOD, CLEANER, KEY 5 -, KEY 6 - (the dash = not set up); the header shows `v0` |
| 47 | Press key 5 before any change | The button shows `KEY 5 (key not set up)`, the call still reaches the dashboard as **KEY 5**, and the relay lists `KEY 5` |
| 48 | Dashboard → Key settings → your floor: key 5 = WATER, icon Water, In use. Save | The floor shows `v1 waiting for the relay (0 of 6 keys confirmed)`, the change log has your user name. Within 5 minutes (or 1 with `HUB_CHECK_S=60`) the Pi logs `Sending 6 key label(s)` then `Relay F101 is using key labels v1`; the dashboard shows `v1 in use on the relay`; the relay log has `Label set v1 in use and saved` |
| 49 | Press key 5 on the button | The button shows the water icon and WATER, then `Labels updated v1` under it; the dashboard card says 💧 WATER; the relay's new-call screen shows WATER |
| 50 | Rename key 5 to TEA and save. On the button hold keys 2 + 3 for 3 s | After the relay has v2, the button shows UPDATING then UPDATED, `Labels v2`. The earlier WATER call stays WATER in the dashboard history |
| 51 | Hold 2 + 3 again | NO CHANGE (the relay sends the set again; the button already had it) |
| 52 | Key 6 = PAIN, icon Pain, In use and **Urgent**. Press key 6 | The dashboard card is red and pulsing like an emergency, sorted first after emergencies, with the emergency sound; the relay shows the row inverted, like EMERGENCY (and, while the hub is lost, gives the long buzzer beep if one is fitted) |
| 53 | Power the relay off and on | The relay log says `Key labels v3 restored from flash`; it still shows PAIN for key 6. Pull the button's battery or USB and power it again: it still shows the set (flash) |
| 54 | Try to save a name with an accent (WÄSSER) or 13 letters | The dashboard refuses with a message; nothing is sent |
| 55 | Change a key while the relay is off; switch it on after 10 minutes | The set is delivered at the relay's first listen window after it is back (the dashboard changes from waiting to in use) |

**Limits of Update 11**
- The dashboard cannot yet show which buttons have the newest set: a button reports its
  version to the relay, but there is no room in the forward frame to pass it to the Pi.
- A floor that never had a set saved keeps the factory names, and a button moved to it
  from another floor keeps that floor's names until this floor gets a set.
- Relays behind another relay (one hop) do not get labels yet.
- Any logged-in dashboard user can change keys (every change is logged with the name).
  Separate admin accounts come with HTTPS in a later phase.

## Home test: automatic calls and data-loss check

For the home prototype (1 hub radio, relay F101, three buttons) the buttons can press
themselves, so a long run shows whether any call is lost.

**Flash** (all three buttons on floor 1, the relay's channel):

```powershell
.\cc_build.ps1 hub      -Port COM7
.\cc_build.ps1 relay1   -Port COM3
.\cc_build.ps1 patient1 -Id 0x1001 -Port COM5 -AutoTest 180
.\cc_build.ps1 patient1 -Id 0x1002 -Port COM5 -AutoTest 180
.\cc_build.ps1 patient1 -Id 0x1003 -Port COM5 -AutoTest 180
```

The build summary shows `AUTOMATIC TEST CALLS: every 180 s` in yellow. Each button then
sends a call every 3 minutes (+-10 % random, so the three do not collide every time) in place
of its check-in, cycling keys 2, 3, 4, 5, 6 (no EMERGENCY alarms). Real key presses still work.

**Why 180 s.** Three buttons every 3 minutes is 60 calls an hour. Each call costs the relay
about 0.26 s of airtime and the hub radio about 0.21 s, so this uses under half of the 1 %
limit and leaves room for retries, heartbeats and clears. Faster settings run into the
airtime limit, and held-back calls would look like losses that are not real.

**What each button shows** (bottom line of the OLED, after each call):
`ok 57 bk 0 fail 1 /58` = confirmed by F101 / confirmed only on the backup channel / not
confirmed / sent. Its serial log has one line per call, easy to save and compare:
`AUTOTEST,1001,msg=40213,key=4,result=OK,try=1,rssi=-58,sent=58,ok=57,...`. A `try` above 1
means the first attempt was lost (collision or interference) and a retry got through.

**Loss report on the Pi** (any time during or after the run):

```bash
cd ~/careconnect-hub
python3 loss_report.py --hours 3 --src 1001 1002 1003
python3 loss_report.py --since "2026-11-11 15:00" --csv calls.csv   # also every call as CSV
```

It lists, per button, calls stored, calls expected from the message numbers, the missing ones
and when the gaps happened. Compare **Missing** with the button's **fail** count:

| Report says | Button says | Meaning |
|---|---|---|
| 0 missing | fail 0 | Every call reached the Pi. Pass |
| N missing | fail N | The button knew: no relay confirmed those calls (range or interference) |
| N missing | fail 0 | **Silent loss**: the relay confirmed but the Pi never stored them. Must be 0; send me the relay and hub radio logs |

**Suggested pass for the home test:** a run of at least 3 hours (about 180 calls) with 0 silent losses,
and fewer than 1 % of calls needing more than 2 tries.

The dashboard fills with test calls (one card per button and key, with a count). Mark them
handled now and then; that also tests the clears.

**After the test** flash the buttons again without `-AutoTest` (automatic calls off).

## Phase 1 limits (fixed in later phases)

- ~~The relay's queue is in RAM.~~ Fixed in Update 3: the queue and screen list are
  saved to flash. A relay without a UPS still cannot *receive* calls while it is
  off; the patient's backup channel covers that.
- ~~No message authentication.~~ Fixed in Update 5. One network key for the whole
  building: anyone who gets the key from one board can sign frames. Per-device keys
  and an encrypted dashboard (HTTPS) are later steps. Frames are signed, not
  encrypted: someone listening can still see which bed called.
- **The patient still gives up** after its own floor tries plus the backup tries, and
  there is no bedside cancel yet. Both come in Phase 2.
- **One-hop relays** (a floor that cannot reach the hub, `CC_RELAY_UPSTREAM_ID`) work
  for calls, but the hub cannot clear that relay's screen, and it sees the child
  relay only through the calls it carries.
- ~~No duty-cycle ledger.~~ Fixed in Update 6. The airtime count starts again after a
  power cut (it survives deep sleep and resets, not a power-off), so a board that loses
  power can use up to one more hour's limit in the hour after it comes back.
- **Check-ins use the button's own floor channel only.** If its relay is down, the
  hub already shows that relay offline, so the backup channel is kept for calls.
- **Floors that share a channel** (1 and 4, 2 and 5, 3 and 6) are far enough apart
  that their relays should not hear each other's buttons. If one does, the button
  can be listed under the wrong relay; the hub ignores NO SIGNAL from a relay that
  is not the button's latest one.
- `components/role_relay/hub_link.cpp` and `hub_link.h` are no longer used and can be deleted.

## Settings you may want to change (`idf.py menuconfig`)

| Setting | Default | When to change |
|---|---|---|
| LoRa Radio → Floor channel | 865232500 | Each floor gets its own channel once you have more than one relay. P2 = 865532500, P3 = 866125000. The hub radio must be on the same channel as the relays it serves (Phase 4 replaces it with a multi-channel receiver). |
| LoRa Radio → Spreading factor | 7 | Only for a range test; every board must match |
| Floor Relay → Relay ID | 0xF201 | Each relay needs its own |
| Floor Relay → Buzzer GPIO | -1 (none) | Wire an active buzzer to GPIO 47 or 48 and set it |
| Floor Relay → Test calls / automatic interval | on / 0 | Bench testing only; switch off for installed relays |
| Floor Relay → Upstream ID / channel | 0x0100 / 0 | Only for a floor that must hop through another relay |
| Patient Role → Check-in every ... minutes | 15 | 1 for bench tests |
| Patient Role → Battery measurement ADC GPIO | -1 (off) | Battery-powered button: Heltec V3 GPIO 1, divider 4900, switch GPIO 37 (if it reads near 0 mV, change the switch level) |
| Patient Role → Low battery below ... mV | 3500 | Set for the final battery |
| Patient Role → Key 5 / Key 6 GPIO | 2 / 3 | -1 when the button has only four keys |
| Patient Role → Keys 2 + 3 fetch the labels | on | Off if patients press 2 and 3 together by accident |
| Patient Role → OLED brightness | 255 | Lower it if the screen is too bright at night |
| Floor Relay → Button missing after ... minutes | 50 | A little over three check-in periods; 2–4 for bench tests |
| LoRa Radio → Network key | bench default | Your own 32-hex-character key on every board before any real installation |
| LoRa Radio → Airtime limit per hour | 10 (1 %) | 1 only for the bench tests in Update 6. Do not raise it without checking your ETA category |
| LoRa Radio → Let calls go out over the limit | off | Only if your test lab agrees (see Update 6) |
