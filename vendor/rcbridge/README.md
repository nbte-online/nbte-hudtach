# OBD Adapter (RCBridge)

![OBD Adapter controls](screenshot.png)

Ukrainian: [README.uk.md](README.uk.md)

RCBridge lets a phone request vehicle data over Wi-Fi. In the phone app choose
an ELM327 Wi-Fi adapter. In iDrive open OBD Adapter to start or stop the service
and see how many requests received an answer.

## Status (2026-12-20)

- Emulator (0.1.2). Six status lines pushed Start below the screen. The buttons now
  come first and the details have their own Status page.
- Package 0.1.6 (2026-12-23) is listed for administrators only.
- No car test of a phone reading data through 0.1.5 is recorded.

## How it works

1. Open OBD Adapter from Apps and press Start. The plugin starts `rcbridge-qnx`
   in a separate process. Leaving the screen keeps it running.
2. Connect the phone to the head unit's Wi-Fi. The default TCP port is 35000.
3. Open Status to check the request and reply counts and the last request.
   The plugin reads the status once a second and checks whether the process is still running.
4. Press Stop when finished.

### From the phone to the car

- `src/elm.c` handles adapter setup commands and parses requests for one or more values.
  For engine speed, for example, the phone can ask for the standard OBD value.
- `src/hsfz.c` carries diagnostic requests through the vehicle gateway.
  The bridge remembers which read method worked for each parameter.
- `elm_request_allowed` limits the commands sent to the car. Clearing fault codes is excluded.

## Owner settings

`/var/opt/rcbridge/rcbridge.conf` is optional. Use one `key=value` per line.

- `listen_port` sets the phone port. `gw_port` sets the gateway port (default 6801).
- Without `gateway` the service looks for `gateway-ip.txt` in the plugin folders.
- `listen_sock` and `gw_sock` select network stacks for the phone and gateway respectively.

The same directory holds `rcbridge.pid`, `status.txt` and `rcbridge.log`.

## Files on the head unit

`/var/opt/hmi/data/ID5/Plugins/RCBridge/`

- `RCBridge` loads the screen described in `RCBridge.xml`.
- `RCBridge.manifest` registers the plugin with the HMI.
- `nbtapp.ini` describes the app and `version.txt` gives the package version (0.1.6).
- `rcbridge-qnx` runs the service and handles the stop request.

## Build

From `apps/rcbridge/` run

```bash
./build.sh
```

The script stages the package in `../../packages/RCBridge/`.
It also builds `build/rcbridge-host`. `tests/test_elm.py` checks adapter commands.
`tests/test_bridge_e2e.py` connects a local client through the bridge to a simulated gateway.
The test skips this check if the simulator is missing.

## Used libraries and assets

- The nbte SDK in `vendor/nbte` provides the HMI interface ([MIT](vendor/nbte/c/LICENSE)).
- The adapter and transport code live in `src/`. The screen uses stock HMI controls.
