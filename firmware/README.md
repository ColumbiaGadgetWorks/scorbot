# Scorbot ER-4u controller firmware

ESP-IDF firmware and web UI for the ESP32 replacement controller in `hardware/scorbot-controller/`.

It runs on an ESP32-DevKitC with either the WROOM-32D or the WROOM-32E module. Both use the same chip, the same GPIOs and the same 38-pin layout, so no pin changes are needed.

## What it does

The `control` task runs on core 1 at 1 kHz. It does the following:
- Reads the six quadrature encoders (PCNT, x4 counting).
- Runs PID with synchronized trapezoid moves.
- Drives six DRV8874 carriers with 20 kHz PWM. The default build is for the
  carrier in `hardware/drv8874-carrier` (CS 1.08 V/A, about 3.1 A driver
  limit, 2.9 A software trip, settable in the UI). For Pololu carriers, pick
  "Motor driver carriers" in `idf.py menuconfig` (Scorbot menu): #4035
  DRV8874 (1.12 V/A, about 2.9 A) or #4036 DRV8876 (2.49 V/A, 1.33 A limit,
  1.2 A trip).
- Handles the wrist as a bevel-gear differential: pitch = (m4-m5)/2, roll = (m4+m5)/2
  (motors 4 and 5 turning opposite ways pitch the wrist, the same way roll it).

The `io` task runs on core 0 at 500 Hz. It reads these over I2C:
- TCA9555 (0x20): home switches, DRV nFAULT, VM sense, PH lines.
- 2× ADS1115 (0x48 and 0x49): motor currents and VM voltage.

Safety checks:
- The E-stop removes VM. The firmware latches an `estop` mode until you clear it.
- It also faults on DRV nFAULT (5 ms), over-current with the motor not moving (`trip_ms`, 1 s by default) and following error.
- If the I/O expander stops answering, the E-stop can't be read any more: the firmware treats that as lost motor power.
- The motor test gives no drive to the other motors, and switches everything off if a motor turned against its encoder. Changing a direction, a limit or a scale switches the motors off too.
- Following error: a motor that is behind and not moving faults after 400 ms at high current (a jam, or a hand holding the arm) or 750 ms at low current (encoder or wiring), and a runaway (3× the limit) after 200 ms. The timer is leaky, so a hold that gives a little now and then still adds up. A motor that is slow but moving only slows the move down.

Networking:
- WiFi station mode. If it can't connect within 60 s, it also opens the AP `Scorbot-XXXX` (password `scorbot1`) with a captive portal at 192.168.4.1.
- The device answers at `http://scorbot.local` (mDNS).

The web UI is one file, `web/index.html`, embedded in the firmware. It has four tabs:
- **Control:** live 3D view, hold-to-jog, typed targets, home all, gripper.
- **Test:** self-test, home-switch lamps, motor direction/current test with Flip, encoder activity.
- **Calibrate:** homing, a measure-travel routine (drives into both hard stops and computes counts/deg, home offset and soft limits), invert, set zero, roll one-turn method.
- **Settings:** WiFi, API key, 3D geometry, joint/motor tuning, import/export.

## Build and flash

The easy way: open https://columbiagadgetworks.github.io/scorbot/ in Chrome
or Edge, plug in the DevKit, and follow the steps (see `flasher/README.md`).

To build and flash it yourself, you need ESP-IDF 5.3 or newer.

```
cd firmware
idf.py set-target esp32
idf.py build flash monitor
```

On first boot there are no WiFi settings, so join `Scorbot-XXXX` and set WiFi under Settings. Then:
1. Run **Test → Self-test**. Fix any motor reported as "disagree" with **Flip**.
2. Check each home switch with the switch lamps.
3. Run **Calibrate → Measure travel** per joint and **Apply**.
4. Run **Home all**.

## Updating over WiFi

**Settings → Firmware** shows the installed version, the driver build and
the active app slot. It offers:

- **Check for update / Install update:** downloads this driver type's latest
  build from the project's GitHub Pages site
  (`https://columbiagadgetworks.github.io/scorbot/firmware/<variant>/scorbot_controller.bin`).
  The controller must be on a WiFi network with internet; its own access
  point isn't enough.
- **Upload .bin file:** installs a `scorbot_controller.bin` from your
  computer, with no internet needed. Use the one for your driver type from
  `scorbot-firmware.zip` on the `firmware-latest` release.

The motors are switched off during an update. The flash has two app slots:
an update is written to the spare one and only switched to after it checks
out. If the new firmware crashes before it has run for 20 s, the bootloader
rolls back to the previous one. Settings (NVS) are kept.

**One-time step:** firmware from before this feature used a single-slot flash
layout. Install once over USB from the web installer, **without erase**: the
installer writes the new layout, and WiFi updates work from then on. Your
settings survive, because NVS stays where it was.

API: `GET /api/ota` (status), `POST /api/ota/check`, `POST /api/ota/install`,
`POST /api/ota/upload` (raw `.bin` body).

## HTTP / WebSocket API

| Endpoint | |
|---|---|
| `GET /api/state` | Full state as JSON (for scripts; the web UI uses `/ws`). |
| `/ws` | WebSocket. Pushes the live state as a binary frame when something happens and every 500 ms (200 ms during tests), plus `{"t":"info"}` JSON (test and calibration results, hardware) when it changes. Takes commands as JSON text. |
| `POST /api/cmd` | `{"cmd": ...}` (see below). WebSocket messages take the same form, plus an optional `id`. |
| `GET/POST /api/config` | Joint/motor configuration. A POST may be a partial update and is saved to NVS. |
| `GET/POST /api/wifi` | WiFi, hostname and API key. A POST saves and reboots. |
| `POST /api/reboot` | Reboots the controller. |

Without an API key everyone on the network can move the arm, so set one. The controller refuses commands that a page from another site sends. Send the key as the `X-API-Key` header, or as `"key"` in WebSocket messages.

The binary live frame is `wire::Live` in `main/api.h`: 288 bytes, little-endian,
every array 4-byte aligned, so the page reads it in place with typed-array views
(`decodeLive()` in `web/index.html`). It starts with the magic `0x5342` and a
version byte; the page ignores frames with another version and asks for a
reload. If you change the layout, bump `wire::kVersion` and update
`decodeLive()` and `test/check_wire.py`.

The page sends at most one message per command and joint (or motor) every
50 ms and keeps only the newest. `stop`, `disable` and a jog at speed 0 go out
immediately and cancel any queued motion.

Commands for `POST /api/cmd`:
- `enable`, `disable`, `stop`, `reset`
- `jog {joint, speed}`: `speed` is -1..1 of vmax; resend it within 600 ms (`jog_timeout_ms`) to keep moving.
- `move {pos:[deg|null ×6], speed 0..1}`
- `home {joint}`: -1 = all.
- `calibrate {joint}`, `apply_calibration {joint}`: -1 = all.
- `test_motor {motor}`, `self_test`, `flip_motor {motor}`
- `invert_joint {joint}`, `zero_here {joint}`, `set_cpu {joint, value}`
- `reset_switch_test`, `reset_encoder_test`, `defaults`

Joint order is base, shoulder, elbow, pitch, roll, gripper. Angles are in degrees; the gripper is in mm.

## Testing without hardware

The robot core (`main/core/`), `api.cpp` and `settings.cpp` are portable C++. They are tested on a PC against a physics simulation of the arm (`test/sim_hal.h`). The sim models friction, hard stops, switches, the differential wrist, reversed wiring, jams and loss of VM.

```
make -C test run                                  # core unit tests
git clone https://github.com/DaveGamble/cJSON /tmp/cJSON
make -C test sim_server CJSON=/tmp/cJSON
pip install aiohttp playwright
python3 test/sim_bridge.py 8080                   # real UI + real core on the sim -> http://localhost:8080
python3 test/ui_test.py                           # end-to-end browser test
python3 test/check_wire.py                        # binary /ws frame: C++ layout and page decoder vs JSON
node test/check_throttle.js                       # the page's outgoing-command throttle
```

To try the UI on its own, open `web/index.html?demo`. It also opens directly from disk, and in that case runs a built-in mock arm.

## Caveats

- CI builds the firmware with ESP-IDF 5.3.2. The complete board has not been run with the robot yet.
- The defaults for counts per degree, gear ratios and the 3D geometry are estimates from the ER-4u manual. Run the calibration routine and adjust the geometry in Settings.
- PID gains and minimum duty are starting points. The Scorbot motors need a fairly high minimum PWM.
