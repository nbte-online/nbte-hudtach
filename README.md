# HudTach — rpm bar and gear on the head-up display ("HUD Tachometer")

Status: **0.2.0, works in the emulator** (a real head-unit image). Not yet run on a car.

Українською: [README.uk.md](README.uk.md).

## What's on the HUD

- A horizontal 120 px rpm bar at the top of the navigation area: white, with a thin orange band before the redline.
- From `shift` rpm the whole bar turns orange — the shift cue.
- A large gear digit under the bar (seven-segment: the HUD fills the holes in a concave polygon, so 6/8/9 cannot be
  drawn as one outline).
- Speed is drawn by the HUD itself, as always.
- Engine idle for 3 s — everything hides. Nothing is shown until the first revolution.

## How it works

```
head-unit CDS (Car Data Service) --plugin subscribes--> /dev/shmem/hudtach/cds "rpm kph gear shift" --> hudtach-qnx
   (no CDS rpm: engine ECU 0x12 over HSFZ through the gateway, read-only 01 0C / 01 0D, fallback 22 F4 0C / 0D)
   --> gear: driving.gear from the gearbox (5..12 = D1..D8); without it — rpm / kph against a table, 2 matches
   --> hudsend -s 2 (one session, an stdin line = a packet) --> HUDTerminal inst 2: plane 0x20, twin 0x1F
```

- CDS: `engine.RPMSpeed`, `driving.speedActual`, `driving.gear` (1 N, 2 R, 3 P, 4 D, 5..12 = D1..D8),
  `driving.shiftIndicator` (logged only, values not yet known). The CDS `driving.gear` values come from the open
  MGD4096/IDRIVE_GAUGE_APP description (verified there on an F40). In the emulator CDS gives speed and gear 0 but no
  rpm, so the fallback path through the ECU is used there. The subscription and first values — in
  `/dev/shmem/hudtach-app.log`.

- `hudtach-qnx` — a daemon, 120 ms tick, sends only what changed. The plugin starts it as the HMI loads.
- `libHudTach.so` (file `HudTach`) — the screen, opened from My Vehicle > Apps: two status lines, "Tachometer on / off", "How it
  works".
- Navigation has priority: while `/dev/shmem/playnav/hud` exists (PlayNav is showing a hint), the tachometer sends
  nothing and redraws everything after the hint.
- Nothing is written to the car except HUDTerminal messages; the coding is not touched.

`hudtach.conf` next to the plugin (optional):

| key | default | what it is |
|---|---|---|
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
