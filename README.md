# HudTach — rpm bar and gear on the head-up display ("HUD Tachometer")

![The HUD Tachometer screen](main-screen.png)
![The sample frame on the head-up display: gear 3, 5.7 thousand rpm, the comb](hud-frame.png)
![Position on the HUD](screenshot.png)

Status: **0.2.0, works in the emulator** (a real head-unit image). Not yet run on a car.

Українською: [README.uk.md](README.uk.md).

## What's on the HUD

- An F80-style comb tachometer: white teeth up to the redline, red after it; teeth not reached yet are short stubs.
  From `shift` rpm the whole comb turns red — the shift cue. Same look on the 6WB HUD and on the 6WA (text-mode
  cluster), where it was first tried on a car (2026-12-10).
- Above the comb: the gear (P R N D or 1..8) and the rpm in thousands ("5.7"), seven-segment digits. Their sizes
  (50..200 %) and the position of the comb, the gear and the rpm are set on the HudTach screen (sliders) and kept in
  `/var/opt/hudtach/layout.conf`, which survives updates. While the screen is open a sample frame is shown.
- "Look: bar only" on the position screen: the comb alone, no gear and no rpm digits (`strip=1` in `layout.conf`).
- No blink on the 6WB HUD (0.6.0): each frame is drawn whole into the hidden one of the two HUD pictures, which is
  then shown before the other is hidden; at most ~4 frames a second, the rpm digits change at most twice a second.
  The gear: a number shows at once, P R N D (or no gear) only after ~0.6 s, so a short N between gears does not blink.
  D, S and manual all show the gearbox's gear 1..8.
- `style=bar` in `hudtach.conf` brings back the older 6WB look: a solid bar with an orange band and a large gear.
- Speed is drawn by the HUD itself, as always.
- Engine idle for 3 s — everything hides. Nothing is shown until the first revolution.

## How it works

```
head-unit CDS (Car Data Service) --plugin subscribes--> /dev/shmem/hudtach/cds "rpm kph gear shift" --> hudtach-qnx
   (no CDS rpm: engine ECU 0x12 over HSFZ through the gateway, read-only 01 0C / 01 0D, fallback 22 F4 0C / 0D)
   --> gear: driving.gear from the gearbox (5..12 = D1..D8); without it — rpm / kph against a table, 2 matches
   --> hudsend -s 2 (one session, an stdin line = a packet) --> HUDTerminal inst 2: plane 0x20, twin 0x1F
```

- CDS: `engine.RPMSpeed`, `driving.speedActual`, `driving.gear` (1 N, 2 R, 3 P, 4 D, 5..12 = D1..D8; on the car 2026-12-10: P/R/N confirmed, S and manual send the same 5..12 as D, shiftIndicator stayed 0;
  on a 6WA HudTach shows P R N D),
  `driving.shiftIndicator` (logged only, values not yet known). The CDS `driving.gear` values come from the open
  MGD4096/IDRIVE_GAUGE_APP description (verified there on an F40). In the emulator CDS gives speed and gear 0 but no
  rpm, so the fallback path through the ECU is used there. The subscription and first values — in
  `/dev/shmem/hudtach-app.log`.

- `hudtach-qnx` — a daemon, 120 ms tick, sends only what changed. The plugin starts it as the HMI loads.
- `libHudTach.so` (file `HudTach`) — the screen, opened from My Vehicle > Apps: two status lines, "Tachometer on / off", "How it
  works".
- Navigation has priority: while `/dev/shmem/playnav/hud` exists and PlayNav runs (a claim left by a PlayNav that is
  gone is ignored), the hint has the HUD. If PlayNav writes `share` there (6WB HUD, its own digits off), a thin comb
  stays along the top of the picture, right of the distance text, and the arrow is drawn smaller below it; otherwise
  the tachometer hides. Before PlayNav draws it waits (up to 2 s) for `/dev/shmem/hudtach/yielded` (rows kept, `10`
  or `0`): written once everything the tachometer sent has reached the HUD. After the hint the whole frame comes back.
- Each hide ends the hudsend session, so the next frame starts a fresh one (a HUD that restarted gets everything).
- Nothing is written to the car except HUDTerminal messages; the coding is not touched.

`hudtach.conf` next to the plugin (optional):

| key | default | what it is |
|---|---|---|
| `display` | `hud` (or `6wa` when PlayNav found a 6WA) | `hud` 6WB HUD, `6wa` text-mode cluster, `cluster` |
| `style` | `comb` | `bar`: the solid 6WB bar instead of the comb (HUD only) |
| `show` | `always` | `sport`: on the display only in SPORT, SPORT+ and DSC OFF (driving experience switch). While the car has sent no mode it stays on (also read from `/var/opt/hudtach/layout.conf`, which survives updates) |
| `max_rpm` | 7000 | end of the bar |
| `redline` | 6500 | start of the redline |
| `shift` | 6000 | the bar turns orange from this rpm |
| `gears` | `55.8,37.2,24.9,19.7,15.2,11.8,9.9,7.9` | fallback when CDS gives no gear: rpm per 1 km/h, descending |
| `tolerance` | 7 | match tolerance, % |
| `gateway`, `gw_port`, `tester` | from `Plugins/*/gateway-ip.txt` | gateway address |
| `samples=FILE`, `sink=FILE` | — | tests: data from a file, packets to a file |

State in `/dev/shmem/hudtach/` (RAM): `cds` (written by the plugin), `screen.txt`, `hudtach.log`, `hudtach.pid`,
and the `off` switch.

## Open

- A "Sport only" mode: it needs a drive-mode signal from the car; until that is found the tachometer runs whenever
  it is on.
- On a car: whether CDS gives `engine.RPMSpeed` and `driving.gear` (the plugin log) and what `shiftIndicator` means.
  If so, the `gears` table is not needed.

## Build and tests

```bash
./build.sh                       # host + QNX, the package into ../../packages/HudTach
python3 ../../tools/test.py HudTach
python3 ../../tools/dev.py HudTach   # into the emulator
```
