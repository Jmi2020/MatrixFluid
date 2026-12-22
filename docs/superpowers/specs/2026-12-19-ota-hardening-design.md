# MatrixFluid: fix the restarts and lost settings, and make it updatable over Wi-Fi before it is sealed

## Context

The ESP32 is out of the Jeep to get a printed case and soldered wiring. After that, USB access is awkward, so it must be maintainable over Wi-Fi. Two faults were seen in the Jeep: **it restarts by itself** and **settings reset** after ignition-off. OTA was believed to work, but cannot.

The unit on the bench runs an older two-sensor build (matches `a242aff`/`1ebba87`). Everything later, including the four-sensor work, has probably never run on this board.

**Decisions made by the user**
- Two sensors: GPIO2 = half, GPIO3 = reserve.
- OTA by browser upload and Mac script, plus pull from GitHub releases.
- Portal stays open (no password). The device's own Wi-Fi password becomes changeable.
- Alerts: send when low, not on a schedule.

## What is wrong today

| # | Problem | Evidence |
|---|---|---|
| 1 | **Likely cause of the restarts.** The caption task has a 1,024-**byte** stack (`display_controller.c:20`, the name says words). Its first log line needs about 1,630 bytes. Auto-demo on USB hides this on the bench. | Frame sizes measured in the built ELF. To be reproduced on hardware first |
| 2 | **Settings reset.** `/api/config` only changes RAM but replies "saved"; `main.c:475` reapplies defaults at boot | No NVS write exists for display settings |
| 3 | **OTA cannot work.** No OTA slots in `partitions.csv`, no upload form in the portal, flash set to 2 MB on a 4 MB chip | Code, boot log |
| 4 | A bad update would be permanent: rollback is off, and a hung task never reboots (watchdog only logs, nothing of ours is registered) | `sdkconfig:420,1191` |
| 5 | If the LED self-test fails, Wi-Fi never starts and it reboot-loops, so it could not be repaired by OTA | `main.c:511-533,619` |
| 6 | LEDs can stay lit: the off-timer can clear the matrix while the caption task is mid-frame, which then redraws it. Tasks are also deleted mid-draw | `display_controller.c:226,279,329`, `demo_mode.c:188` |
| 7 | With two sensors wired, HEAD shows SENSOR_ERROR whenever the tank is above half | `fluid_sensors.c:59-67` |
| 8 | Away from home it retries Wi-Fi nonstop on the radio shared with its own network | `wifi_config.c:1351` |
| 9 | Saving Wi-Fi drops the connection before replying, so success looks like failure. Disabling Wi-Fi loses the saved password after a reboot | `wifi_config.c:2017,181` |
| 10 | Log streaming closes a socket inside a critical section, which can crash on Wi-Fi loss | `wifi_config.c:493,564,693` |
| 11 | Alerts never work: clock never set, HTTPS always rejected, wait time overflows past 11.9 h. The auth header is readable by anyone via `/api/status` | `alerts.c:249,348,443`, `wifi_config.c:1510` |
| 12 | USB data connection starts demo mode and shows **fake levels**, including in the Jeep | `demo_mode.c:50` |
| 13 | Slosh: a level change is accepted after only 100 ms | `main.c:419` |
| 14 | A saved Wi-Fi setting the driver rejects stops the device's own network from starting, and it is saved before it is checked | `wifi_config.c:870,2016` |
| 15 | The portal shows "saved" or "triggered" even when the device returned an error. "Show now" is silently dropped in demo mode and does not extend an active display | `wifi_config.c:1082`, `main.c:566`, `display_controller.c:211` |
| 16 | The IP address banner runs 20 s on every reconnect, ignoring the configured auto-off time | `main.c:343` |
| 17 | Sensor and Wi-Fi event tasks are also close to their stack limits when they log. A slow log can make a good reading look like SENSOR_ERROR | `fluid_sensors.c:122,223,283` |
| 18 | The log is flooded by a brightness line on every animation frame. Icons do not look like a check, triangle or octagon, and the error icon never blinks | Device log; rendered bitmaps |

## Approach

Phases 0 to 3 use the cable: flash layout, bootloader, the safety and reliability fixes, and OTA itself. Phases 4 and 5 are then delivered over OTA, which exercises the update path before the case is closed.

An independent review of the code confirmed the main findings in the table above and added rows 14 to 17. It also recommended a portal login; that is left out because you chose to keep the portal open.

Work on a new branch `feat/ota-hardening` from `feat/four-sensor-support`, one commit per phase, with `code-reviewer` run on each phase as `CLAUDE.md` requires. First step after approval: save this design to `docs/superpowers/specs/`.

### Phase 0: back up and reproduce (USB)
1. `esptool flash_id` to confirm 4 MB, then `read_flash` the full chip to a folder **outside the repo**. The dump contains the Wi-Fi password, so it is never committed.
2. Build HEAD with auto-demo off, flash it, trigger the display, and capture the crash. If it does not crash, stop and find the real cause of the restarts before continuing.

### Phase 1: foundation (USB, one time)
- `partitions.csv`: keep `nvs` at `0x9000/0x6000` so saved Wi-Fi survives. Add `otadata 0x10000/0x2000`, `ota_0 0x20000/0x1E0000`, `ota_1 0x200000/0x1E0000`, `coredump 0x3E0000/0x10000`. The current image fills 53% of a slot.
- New `sdkconfig.defaults`: 4 MB flash, app rollback, watchdog panic, core dump to flash, HTTP server stack 8192. Diff the generated config against today's so nothing is lost.
- **Rollback gate:** a new image is confirmed only once the AP, web server, sensor task and display task are all running. If not within 60 s, it rolls back. Home Wi-Fi is not required.
- The device's own network and OTA start first, regardless of LED, sensor, self-test or home Wi-Fi configuration failures.
- Register the display, sensor and main tasks with the watchdog, so a hang reboots the unit. Give every task that logs enough stack, and measure the headroom.

### Phase 2: the two reported faults, then the rest
- **Display** (`display_controller.c`, `demo_mode.c`, `led_matrix_neopixel.c`): one permanent task owns the LEDs and takes commands from a queue. Timers only post to the queue, and nothing deletes tasks. Auto-off is a deadline inside that task, with an independent hard-cutoff timer behind it, and "off" always clears the LEDs whatever the recorded state. Every message, including the IP banner, obeys the configured duration. "Show now" restarts the timer. Brightness cap of 5 is unchanged.
- **Settings**: new `components/settings` storing display, demo and AP settings in NVS, loaded before the display starts. The portal reports "saved" only when the write succeeded.
- **Restart visibility**: show the last reset reason and crash summary in the portal, so a power problem can be told apart from a software crash.
- **Sensors**: two-sensor layout as a compile-time set (four remains possible). Both wet = OK, reserve only = below half, both dry = low. A change must hold for 5 s; the first reading after start is immediate. Callbacks run outside the lock.
- **Wi-Fi**: retry from 5 s up to 5 min, paused while someone is on the device's own network. Check settings before saving them, and reply before reconfiguring. Keep the saved password when Wi-Fi is switched off, and make "Forget" also clear the driver's own copy. Allow open networks, as the page already claims. Changeable AP password (8+ characters). Add `matrixfluid.local` (managed component `espressif/mdns` 1.16, supports IDF 5.0 and later).
- **Demo mode**: off unless enabled in the portal.
- **HTTP**: one shared helper that reads whole request bodies and rejects oversized ones. The page reports an error whenever the device does. Reserve sockets so the portal cannot starve alerts. Lock the shared status data and refresh it on request, not every 10 s. Move the page out of the C string into `components/wifi_config/www/index.html`.
- **Display content**: show the level right after start and when it drops, redraw the icons, blink on error, and use captions that finish scrolling within 7 s.
- Fix the log-stream crash and remove the per-frame log line.

### Phase 3: OTA by browser and Mac
- Rewrite `/api/ota` in a new `components/ota_update`: check chip and project name **before** erasing, write sequentially, give up on stalled uploads.
- Require a custom request header. This is not a password; it stops other websites from posting firmware to the device through your browser.
- Portal firmware card: version, active slot, upload with progress, result after restart.
- `tools/ota.sh`: build, upload, then wait until the device reports the new version as confirmed.

### Phase 4: low-level alert (delivered by OTA)
- Send when the level becomes low, or when home Wi-Fi connects while low. Once per low episode, then at most one reminder a day.
- Set the clock by SNTP, validate HTTPS with the built-in certificate bundle, and raise the task stack to 8192. Add a "send test" button. Stop returning the auth header.

### Phase 5: update from GitHub (delivered by OTA)
- "Check for updates" reads `releases/latest/download/MatrixFluid.bin`, compares the version in the image header, and installs only when you press the button. No token is needed because the repo is public. Buffers are sized for GitHub's redirect (measured: 964-byte URL, 4.2 KB longest header).
- A GitHub Action builds the `.bin` when a `v*` tag is pushed; versions come from the tag. **Pushing, tagging and publishing are public, so I will ask before each first use.**

### Phase 6: clean-up
- Stop tracking `build/` (930 files; they stay on disk). Delete `sdkconfig 2/3/4`, `led_matrix.c`, `tap_detection/`, `qmi8658_accel.c`, `hello_world_main.c` and the two loose test mains.
- Correct `README.md` and `CLAUDE.md`, which describe endpoints and sensors that do not exist.

**Your input:** I will leave one small function for you, the rule for how long a level must hold before it counts. You know how the tank sloshes. A working 5 s default is in place either way.

## Before you solder or print
- **Sensor output voltage:** your notes say the right DIP switch *up* outputs 5 V, which can damage the ESP32. Set it to 3.3 V and measure the green wire on both sensors first.
- **Case:** leave openings for USB-C and the BOOT button as a last-resort recovery path, and keep metal away from the antenna.
- Please do not seal it until the checks below pass.

## Verification

Host tests cover level logic, the slosh filter, alert rules and version comparison. They are built with `/usr/bin/clang`, because `cc` on this Mac launches Claude Code. On the device, all of these must pass before sealing:

1. 50 consecutive display cycles with no restart, LEDs off after every one, and stack headroom reported by `/api/health`.
2. Settings and Wi-Fi survive a power cycle.
3. Every GPIO2/GPIO3 combination shows the right icon and caption (jumper to 3V3).
4. OTA over home Wi-Fi, and over the device's own network with the saved network **unreachable**.
5. Rejected or recovered: wrong-project `.bin`, truncated file, power pulled mid-upload, an image that crashes at start, and an image that hangs.
6. With LED start-up forced to fail, the portal and OTA still work.
7. Low alert reaches a test HTTPS endpoint once, not repeatedly.
8. GitHub update from one test release to the next.
9. An overnight soak on a plain USB charger (no data, as in the Jeep), checked through the portal for restarts.

I need you for the jumper wires, pulling power, and confirming what the LEDs show.

## Not included
Portal password (your choice), signed firmware images, battery-saving sleep, four-sensor wiring.

## Changes during implementation
- A new image is confirmed after 60 healthy seconds (limit 120 s), not as soon as the portal is up: crashes in the home Wi-Fi code came later than that.
- Added safe mode: after four software crashes in a row, only the device's own network, the portal and updates start.
- Home Wi-Fi retries are at most 60 s apart and are not paused while someone uses the device's own network: a phone that joins by itself would otherwise block home Wi-Fi. They stop only during an update.
- Requests under another site's host name are refused (DNS rebinding).
- The device also has a local IPv6 address: without one, looking up `matrixfluid.local` took 5 s on macOS.
- The crash-dump partition is 0x20000, using the rest of the flash.
