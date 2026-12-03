# Reflow hot plate controller (ESP32 / Zephyr)

Firmware for a reflow hot plate on an **ESP-WROVER-KIT v4.1** (ESP32, rev v3.1), built with
**Zephyr v4.5** + Zephyr SDK 1.0.1 in the dev container (`.devcontainer/`).
PID control of the plate temperature (MAX31865 + PT1000) driving a zero-cross SSR,
with a serial shell and a web page (Wi-Fi) as front ends.

## Build, flash, debug

- Build: VS Code task **build** (`west build -b esp_wrover_kit/esp32/procpu app -d build`).
- Flash: task **Flash** (OpenOCD over the kit's on-board FT2232 JTAG). Debug: launch config
  **ESP-WROVER-KIT OpenOCD** (runs Flash first, stops at `main`).
- Serial console / shell: `/dev/ttyUSB2` at 115200 (FT2232 channel B). Only one program can
  have it open; if it is silent, check for a serial monitor holding it on the host.
- Alternative flash over serial: `west flash -r esp32 -d build --esp-device /dev/ttyUSB2`.

### Gotchas already solved (do not undo)

1. **App image lives at 0x1000**, not 0: the classic ESP32 boot ROM loads from 0x1000
   (simple boot). Zephyr's `esp32.board.cmake` gives OpenOCD `CONFIG_FLASH_LOAD_OFFSET` (0),
   so the Flash task overrides `--flash-address=0x1000`, and launch.json uses
   `monitor esp appimage_offset 0x1000`. Symptom if wrong: serial loops `invalid header`.
2. **Flash task flags** (`.vscode/tasks.json`): `--no-rebuild` (west dropped `--skip-rebuild`),
   `--openocd-search /home/vscode/openocd-esp32/share/openocd/scripts` (the SDK's generic
   scripts lack `program_esp`), `--config board/esp32-wrover-kit-3.3v.cfg` (Zephyr's board cfg
   asks for the old `esp32_devkitj_v1.cfg` name).
3. **SPI2 is disabled in the overlay**: the board enables it on GPIO12-15 = the JTAG pins,
   which killed JTAG (`scan chain interrogation failed: all ones`) as soon as the app booted.
   Never use GPIO12-15.
4. After a BOOT+EN press the chip is latched in download mode; debugger resets do not clear
   it. Tap **EN** alone.
5. **Network TX buffers must hold the whole web page** (3.3 KB gzipped):
   `CONFIG_NET_BUF_TX_COUNT=80` x 128 B. With 20 the page's body never went out.

## Hardware / pins (WROVER-KIT)

| Function | Pin | Notes |
|---|---|---|
| MAX31865 SPI | SPI3: SCLK 19, MOSI 23, MISO 25, CS 27 (GPIO CS) | shares the LCD bus; LCD CS 22 |
| Heater SSR input | GPIO26, active high | needs a **pull-down** (floats during reset) |
| JTAG | GPIO12-15 | keep free |
| Console UART0 | GPIO1/3 | |

PT1000, 4-wire, Rref 4300 Ω (set `resistance-reference` to 4000 if the board's Rref is 4k).
**No sensor is connected yet**: it reads -255.88 C, treated as a sensor fault (heater cannot
start). A 1 kΩ resistor in place of the PT1000 reads ~0 C for bench tests.

## Code layout (`app/`)

- `src/reflow.c` / `reflow.h`: control loop and the **only** API front ends may use.
  1 s SSR window (time-proportional, 10 ms steps), PID with derivative on measurement and
  conditional-integration anti-windup, piecewise-linear profiles (`sac305`, `snpb`, `snbi`;
  point 0 replaced by the start temperature). Safety: sensor fault / implausible reading
  (-20..300 C), over-temperature (peak + 15 C), manual cut-off 200 C, thermal runaway
  (< 5 C rise in 60 s at full power), start only below 60 C. Hardware watchdog (TIMG0):
  heater off after 3 s without a feed, chip reset after 6 s; watchdog reset logged at boot.
- `src/reflow_shell.c`: `reflow list | start <p> | stop | status | duty <0-100> | pid [kp ki kd] |
  ff [k_ramp k_hold [ambient]] | tele <on|off>`.
  Teleplot lines `>plate:`, `>target:`, `>duty:` (and `>ff:` when feed-forward is on) on the console (on by default).
- `src/wifi.c`: station mode with credentials stored via the shell
  (`wifi cred add -s "<SSID>" -k 1 -p "<pw>"`, `wifi cred auto_connect`), kept in the flash
  `storage` partition (survives reflashing). Driver reconnects after drops.
- `src/web.c` + `src/web/index.html`: HTTP on port 80. `GET /`, `GET /api/status`,
  `GET /api/profiles`, `POST /api/start` (body = profile name), `POST /api/stop`.
  Page polls status every 1 s and draws plate/target/duty. Start asks for confirmation.
  Manual duty and PID tuning are shell-only on purpose.
- `sections-rom.ld`: linker section for the HTTP service resources.

Board IP on the user's LAN was 10.10.0.123 (DHCP, may change; printed at boot as
`Web UI: http://…/`). `reflow.local` (mDNS) does not resolve on every machine: on this LAN a
plain DNS lookup of it hits an unrelated public host, so use the IP.

## Status and next steps

Working on hardware: build, flash, JTAG debug to `main`, Wi-Fi, web page and API, serial shell.
Not yet tested on hardware: heater output, PID, watchdog trip (no SSR/sensor connected yet).

Open items, in the order discussed:
1. Connect the PT1000 (or 1 kΩ test resistor) and the SSR with a pull-down.
2. Step test (`reflow duty 50`), then tune PID gains (defaults kp 5, ki 0.05, kd 10 are guesses).
3. **Feed-forward** for ramps: implemented (`reflow ff`), untested on hardware, gains default 0.
   `duty = PID + k_ramp * setpoint_slope + k_hold * (target - ambient)` (ambient default 25 C);
   integral clamped so integ + ff stays in 0..100. Gains not persisted (lost on reset).
   Set the values from the step test.
4. Web page has **no authentication**: anyone on the LAN can start the heater. Options
   discussed: password, or a physical arm button on the board.
5. Optional later: Wi-Fi setup page (SoftAP provisioning), LVGL chart on the kit's LCD.
6. `app/README.rst` is still the text of an unrelated Zephyr BLE sample.

Commit message for the debugger fixes was given to the user; the git repo lives on the host
(the container mount has no `.git`).
