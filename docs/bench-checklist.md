# Checks before sealing the case

These need hands and eyes, so they cannot be automated. Allow about 10 minutes, plus one night for
the last step. Open <http://matrixfluid.local/> on a phone or computer first.

## 1. Sensor voltage

Do this before any sensor wire touches the board. A 5 V signal can damage the ESP32.

- [ ] Right DIP switch on both sensors set to 3.3 V
- [ ] Green wire of the half sensor, measured while wet: no more than 3.3 V
- [ ] Green wire of the reserve sensor, measured while wet: no more than 3.3 V
- [ ] Both green wires close to 0 V while dry

## 2. Icons and text

Disconnect the sensors. Use a jumper wire from the **3V3** pin, never from 5V. After each change wait
6 seconds, then press "Show on display" in the portal.

| GPIO2 | GPIO3 | Expected icon | Expected text | OK |
|-------|-------|---------------|---------------|----|
| open | open | Red stop sign | `LOW` | [ ] |
| open | 3V3 | Yellow triangle | `<50%` | [ ] |
| 3V3 | 3V3 | Green check | `>50%` | [ ] |
| 3V3 | open | Red X, blinking | `SENSOR` | [ ] |

- [ ] The icons are the right way up, as seen from the driver's seat
- [ ] The text finishes scrolling before the display turns off
- [ ] All LEDs are dark after about 7 seconds, every time
- [ ] Going from both connected to none shows `LOW` by itself after about 5 seconds

## 3. Pulling the power during an update

Portal, Firmware, choose a `MatrixFluid.bin`, Install.

- [ ] Pull the power while the progress bar is moving. After reconnecting, the same version runs
- [ ] Install again and pull the power while the portal says the new version is being checked. After
      reconnecting, the previous version runs
- [ ] Install once more and leave the power on until the portal says "Confirmed"

## 4. One night on a USB charger

Use a plain charger, not a computer: in the Jeep there is no USB data connection either.

- [ ] In the morning, "Running for" covers the whole night
- [ ] "Last restart" says "Power on"
- [ ] Diagnostics shows no crash record

## 5. Case and wiring

- [ ] USB-C port and BOOT button can be reached, as a last-resort way back in
- [ ] No metal or metallic filament near the antenna
- [ ] The password of the device's own network is no longer the original one
- [ ] The new password is written down somewhere outside the Jeep

## First drive

- [ ] The level appears shortly after the ignition is switched on
- [ ] "Last restart" does not say "Supply voltage dropped" after starting the engine. If it does, the
      converter or its wiring needs attention
- [ ] The level does not flicker while driving. If it does, or if it reacts too slowly, adjust
      `fluid_logic_hold_ms()` in `components/fluid_logic/fluid_logic.c`
