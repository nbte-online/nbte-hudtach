# HudTach — rpm bar and gear on the head-up display ("HUD Tachometer")

![Earlier main screen, before the Show button was added](main-screen.png)
![The sample frame on the head-up display: gear 3, 5.7 thousand rpm, the comb](hud-frame.png)
![Position on the HUD](screenshot.png)

Українською: [README.uk.md](README.uk.md).

## Status (2026-12-20)

- Works on the car (2026-12-10, 0.4.x, 6WA cluster with HUD): the 10-segment rpm bar, the gear or selector and
  the rpm in thousands. In S and manual mode this car reports the same gear data as in D, so the HUD shows P R N D.
- Not yet on the car: the "bar only" position screen and the Sport-only default (0.6.x).

## What's on the HUD

- An F80-style comb tachometer: white teeth up to the redline, red after it; teeth not reached yet are short stubs.
  From `shift` rpm the whole comb turns red — the shift cue. Same look on the 6WB HUD and on the 6WA (text-mode
  cluster), where it was first tried on a car (2026-12-10).
- Above the comb: the gear (P R N D or 1..8) and the rpm in thousands ("5.7"), seven-segment digits. Their sizes
  (50..200 %) and the position of the comb, the gear and the rpm are set on the HudTach screen (sliders) and kept in
  `/var/opt/hudtach/layout.conf`, which survives updates. While the screen is open a sample frame is shown.
- "Look: bar only" on the position screen: only the bar on 6WA, cluster and both HUD styles, without gear or rpm
  digits (`strip=1` in `layout.conf`).
- No blink on the 6WB HUD (0.6.0): each frame is drawn whole into the hidden one of the two HUD pictures, which is
  then shown before the other is hidden; at most ~4 frames a second, the rpm digits change at most twice a second.
  The gear: a number shows at once, P R N D (or no gear) only after ~0.6 s, so a short N between gears does not blink.
  The gearbox's gear 1..8 shows in Sport (SPORT, SPORT+, DSC OFF); outside Sport an automatic shows "D" (a seven-segment "d" on the 6WB HUD).
- `style=bar` in `layout.conf` brings back the older 6WB look: a solid bar with an orange band and a large gear.
- Speed is drawn by the HUD itself, as always.
- Engine idle for 3 s — everything hides. Nothing is shown until the first revolution.

## How it works

```
head-unit CDS (Car Data Service) --plugin subscribes--> /dev/shmem/hudtach/cds "rpm kph gear shift" --> hudtach-qnx
   (no CDS rpm: engine ECU 0x12 over HSFZ through the gateway, read-only 01 0C / 01 0D, fallback 22 F4 0C / 0D)
   --> gear: driving.gear from the gearbox (5..12 = D1..D8); without it — rpm / kph against a table, 2 matches
   --> hudsend -s 2 (one session, an stdin line = a packet) --> HUDTerminal inst 2: plane 0x20, twin 0x1F
```

- CDS: `engine.RPMSpeed`, `driving.speedActual`, `driving.gear` (1 N, 2 R, 3 P, 4 D, 5..12 = D1..D8; on the car
  2026-12-10: P/R/N confirmed, S and manual send the same 5..12 as D, shiftIndicator stayed 0;
  on a 6WA HudTach shows P R N D),
  `driving.shiftIndicator` (logged only, values not yet known). The CDS `driving.gear` values come from the open
  MGD4096/IDRIVE_GAUGE_APP description (verified there on an F40). In the emulator CDS gives speed and gear 0 but no
  rpm, so the fallback path through the ECU is used there. The subscription and first values — in
  `/dev/shmem/hudtach-app.log`.

- `hudtach-qnx` — a daemon, 120 ms tick, sends only what changed. The plugin starts it as the HMI loads.
- `libHudTach.so` (file `HudTach`) — the screen, opened from My Vehicle > Apps: two status lines, "Tachometer on / off",
  "Show: always / Sport only", "Position on the HUD" and "How it works".
- Navigation has priority: while `/dev/shmem/playnav/hud` exists and PlayNav runs (a claim left by a PlayNav that is
  gone is ignored), the hint has the HUD. If PlayNav writes `share` there (6WB HUD, its own digits off), a thin comb
  stays along the top of the picture, right of the distance text, and the arrow is drawn smaller below it; otherwise
  the tachometer hides. Before PlayNav draws it waits (up to 2 s) for `/dev/shmem/hudtach/yielded` (rows kept, `10`
  or `0`): written once everything the tachometer sent has reached the HUD. After the hint the whole frame comes back.
  A tachometer that starts while a hint is already on the HUD (0.6.2) adds only its comb: the arrow stays.
- Each hide ends the hudsend session, so the next frame starts a fresh one (a HUD that restarted gets everything).
- Nothing is written to the car except HUDTerminal messages; the coding is not touched.

The main screen saves `enabled=0|1` and `show=always|sport` in `/var/opt/hudtach/layout.conf`.
These settings survive reboots and plugin updates. Look, sliders and position reset keep other keys.
The position preview ignores the driving mode. Sport only also applies to the shared navigation strip.

Set `display` and `style` in the same file and restart HudTach to apply them.
The optional plugin file `hudtach.conf` supplies defaults. Owner settings take priority.

| key | default | what it is |
|---|---|---|
| `display` | `hud` (or `6wa` when PlayNav found a 6WA) | `hud` 6WB HUD, `6wa` text-mode cluster, `cluster` |
| `style` | `comb` | `bar`: the solid 6WB bar instead of the comb (HUD only) |
| `show` | `sport` | `sport`: only in SPORT, SPORT+, DSC OFF; `always`: in every mode. It hides only in a mode it knows (traction, comfort, eco pro); with no mode or an unknown number it stays visible. |
| `max_rpm` | 7000 | end of the bar |
| `redline` | 6500 | start of the redline |
| `shift` | 6000 | the bar turns orange from this rpm |
| `gears` | `55.8,37.2,24.9,19.7,15.2,11.8,9.9,7.9` | fallback when CDS gives no gear: rpm per 1 km/h, descending |
| `tolerance` | 7 | match tolerance, % |
| `gateway`, `gw_port`, `tester` | from `Plugins/*/gateway-ip.txt` | gateway address |
| `samples=FILE`, `sink=FILE` | — | tests: data from a file, packets to a file |

State in `/dev/shmem/hudtach/` (RAM): `cds` (written by the plugin), `screen.txt`, `hudtach.log`, and `hudtach.pid`.

Processor (0.6.5): with nothing to do the daemon looks around every 500 ms instead of its working pace. The owner can
change or switch this off in `/var/opt/nbte/power.conf` (`hudtach.background=full`):
[background-load.md](https://github.com/nbte-online/nbte-sdk/blob/main/docs/background-load.md).

## Open

- On a car: that the tachometer comes up when the switch goes to SPORT. The app's screen shows the mode and its number
  ("mode sport (4)"), the log keeps every change.
- On a car: whether CDS gives `engine.RPMSpeed` and `driving.gear` (the plugin log) and what `shiftIndicator` means.
  If so, the `gears` table is not needed.

## Build and tests

```bash
./build.sh                       # host + QNX, the package into ../../packages/HudTach
python3 ../../tools/test.py HudTach
python3 ../../tools/dev.py HudTach   # into the emulator
```

## Contact

Questions, ideas, bug reports: info@nbte.online. Install the apps on your car: [nbte.online](https://nbte.online).
