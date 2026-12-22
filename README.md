# MatrixFluid

A fluid level indicator for a vehicle tank. A Waveshare ESP32-S3-Matrix reads two level sensors and
shows the result on its 8×8 LED matrix. Settings and firmware updates work over Wi-Fi, so the unit
can stay sealed in its case.

## What the display shows

| Icon | Text | Meaning | Half sensor | Reserve sensor |
|------|------|---------|-------------|----------------|
| Green check | `>50%` | Above half | wet | wet |
| Yellow triangle | `<50%` | Below half | dry | wet |
| Red stop sign | `LOW` | Below the reserve sensor | dry | dry |
| Blinking red X | `SENSOR` | Impossible reading: check the wiring | wet | dry |

The level appears at start-up, on a schedule (every 15 minutes by default), when it drops, and on
request from the portal. It turns off by itself after 7 seconds by default. A new level must hold for
5 seconds before it is believed, so sloshing does not change the display.

## Safety limits

- LED brightness never exceeds 5/255, enforced separately in the settings, the display controller
  and the LED driver.
- The display always turns off after its configured time (30 seconds at most). An independent timer
  switches the LEDs off if the display task ever stalls.
- Power it from a fused, ignition-switched supply through a 5 V converter.

## Wiring

| Signal | Pin | Notes |
|--------|-----|-------|
| Half sensor | GPIO2 | HIGH = wet |
| Reserve sensor | GPIO3 | HIGH = wet |
| LED matrix | GPIO14 | On the board |
| Power | 5V, GND | From the converter |

The CQRobot non-contact sensors run on 5 V, but their **output must be set to 3.3 V** with the right
DIP switch. A 5 V output can damage the ESP32. Measure the signal wire before connecting it. The left
DIP switch must be set so that the output is HIGH when wet.

Leave access to the USB-C port and the BOOT button in the case as a last-resort recovery path.

For four sensors (GPIO4 = 80 %, GPIO2 = 60 %, GPIO5 = 40 %, GPIO3 = 20 %), change
`FLUID_SENSORS_INSTALLED` in `components/sensors/include/fluid_sensors.h`.

## Portal

- On home Wi-Fi: <http://matrixfluid.local/>, or the IP address shown on the matrix after start-up.
- Anywhere else: join `MatrixFluid-Config` (first password `fluid123`) and open <http://192.168.4.1/>.

The portal has no login. Anyone on the same network can change settings and install firmware, so
change the password of the device's own network. Settings are stored in flash and survive power-off.

## Updating the firmware

On the device's own network, your phone or computer may switch to another Wi-Fi network while the
device restarts. Join `MatrixFluid-Config` again to see the result. The update continues either way.

| Method | How |
|--------|-----|
| Browser | Portal → Firmware → choose `MatrixFluid.bin` → Install |
| Mac or Linux | `tools/ota.sh` builds and installs. `tools/ota.sh --help` lists the options |
| GitHub | Portal → Firmware → Check for updates → Install |

Each update goes into the unused one of two slots. The new version is confirmed once its
Wi-Fi, portal, sensors and display task have worked for a minute. If it crashes, hangs or fails that
check, the device returns to the previous version. So does cutting the power during that minute: keep
the ignition on until the portal says "Confirmed".

If a confirmed version crashes four times in a row, the device starts in safe mode: its own network,
the portal and updates. It also switches the LEDs off, keeps the log and reads the crash record, but
leaves out any of these that crashed or hung it while starting. If safe mode crashes twice as well,
last-resort mode tries each of them only once more, so the portal stays reachable. The portal shows
the mode and what was left out. Switching the power off and on ends both modes.

### Publishing a release

Test the version on the hardware, then push a tag such as `v1.2.0`. The workflow in
`.github/workflows/release.yml` builds it and publishes the file the device looks for.

## Development

Requires ESP-IDF 5.5.

```bash
tests/host/run.sh                      # Unit tests, no hardware needed
idf.py build                           # Firmware
idf.py -p /dev/cu.usbmodem* flash      # Over USB
idf.py -p /dev/cu.usbmodem* monitor
```

`sdkconfig` is generated from `sdkconfig.defaults`. After changing the defaults, delete `sdkconfig`
and build again. The partition table and bootloader can only be changed over USB.

| Path | Purpose |
|------|---------|
| `main/` | Start-up order and health check |
| `components/fluid_logic/` | Level rules and slosh filter (plain C, tested on the host) |
| `components/sensors/` | Reads the sensor pins |
| `components/display_controller/` | The only task that draws on the matrix |
| `components/led_matrix/`, `components/adafruit_neopixel/` | Icons, text and the LED driver |
| `components/settings/` | Settings stored in flash |
| `components/ota_update/` | Updates and automatic rollback |
| `components/wifi_config/` | Wi-Fi, portal, logs and crash information |
| `components/alerts/` | Webhook message when the tank is low |

### API

`GET /api/status`, `GET /api/health` (memory and stack headroom) and `GET /api/logs` are read-only.
Requests that change something need the header `X-MatrixFluid: 1`, which stops other websites from
sending them through your browser:

```bash
curl -X POST -H 'X-MatrixFluid: 1' http://matrixfluid.local/api/trigger
```

To send the log to a computer on the home network as it is written (UDP, kept after a restart):

```bash
nc -ul 5140                                         # on that computer, to receive it (Linux: nc -ulp 5140)
curl -X POST -H 'X-MatrixFluid: 1' -d '{"enabled":true,"host":"192.168.1.20","port":5140}' \
     http://matrixfluid.local/api/log-stream        # the computer's address
curl -X POST -H 'X-MatrixFluid: 1' -d '{"enabled":false}' http://matrixfluid.local/api/log-stream
```

## Troubleshooting

| Problem | What to check |
|---------|---------------|
| It restarted by itself | Portal → "Last restart". "Supply voltage dropped" points to the converter or wiring. "Software crash" and "Software hang" store a record under Diagnostics |
| Blinking red X | The half sensor reads wet while the reserve sensor reads dry: wiring, DIP switches or sensor positions |
| Always `LOW` | A disconnected sensor reads dry. Check its power and signal wire |
| `matrixfluid.local` does not open | Use the IP address, or the device's own network |
| Shows example levels | Demo mode is on. Turn it off under Display settings |

## License

MIT License
