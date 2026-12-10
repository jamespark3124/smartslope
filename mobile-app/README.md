# Actuator Controller (Flutter)

Flutter iPhone app for the putting-green project. It connects to the PSoC 6 main board, displays board/sensor status, and sends hold-to-move actuator commands. The PSoC 6 enforces the game lock and a maximum motor run time.

## Phone BLE contract

The app filters its scan by the service UUID, discovers the GATT table, polls Status once per second (four times during a putt), and sends Command writes with response.

| Item | Value |
| --- | --- |
| Advertised board name | `ECE453 Main` (scan response) |
| Main Board service UUID | `55E75452-E2E1-498A-B8C8-314B46610002` |
| Read-only Status characteristic UUID | `55E75452-E2E1-498A-B8C8-314B46610003` |
| Writable Command characteristic UUID | `55E75452-E2E1-498A-B8C8-314B46610004` |
| Status packet | 16 bytes, format version 1 (8-byte packets from older firmware still parse, without stats) |
| Command packet | 3 bytes: `[version, opcode, argument]` |

Status packet layout:

| Byte(s) | Meaning |
| --- | --- |
| 0 | Format version (`1`) |
| 1 | Flags: bit 0 sensor connected, bit 1 sensor ready/subscribed, bit 2 ball dispense pending, bit 3 actuators locked / putt in progress, bit 4 putt totals loaded, bit 5 speaker muted, bits 6-7 latest putt's result (0 none yet or reset, 1 made, 2 missed) |
| 2-3 | Sensor-motion diagnostic sequence, unsigned 16-bit little-endian |
| 4-7 | Sensor-motion diagnostic count, unsigned 32-bit little-endian |
| 8-11 | Putts made (main-board EEPROM), unsigned 32-bit little-endian |
| 12-15 | Putts missed (main-board EEPROM), unsigned 32-bit little-endian |

The app ignores bytes 2-7; they are firmware diagnostics. Bytes 8-15 are the EEPROM putt totals shown on the Stats page as putts (made + missed), makes, misses and make percentage. They are shown only when flag bit 4 is set, and refresh with the once-per-second status poll.

Command version is `1`. Opcodes are start extend `1`, start retract `2`, stop `3`, and reset/cancel putt `4`, manual miss `5`, reset stats `6`, putt ended `7`, and speaker mute `8`. Actuator IDs are A1=`1`, A2=`2`, A3=`3`; reset, manual miss, reset stats and putt ended use `0`; mute uses `1` to mute and `0` to unmute. Reset stats zeroes the EEPROM putt totals after a confirmation dialog on the Stats page and does not change the game state. The phone sends start while a direction button is held and stop on release, cancellation, app backgrounding, or disconnect. Firmware stops any continuous move after 5.5 seconds even if stop is lost. The app does not measure or estimate position; the user chooses whether to extend or retract. Reset cancels an in-progress putt without counting it or dispensing another ball.

The main board starts phone advertising after its sensor connection is established. If the app finds no board, confirm that the firmware is programmed and the sensor board has connected. The advertised name is `ECE453 Main`.

The command characteristic accepts unauthenticated BLE writes for this lab setup. Any nearby BLE client that discovers the service can send actuator and reset commands. The PSoC 6 enforces the game lock and 5.5-second maximum; the phone UI is not a safety interlock.

## Automatic scoring

A ball in the cup is a make as soon as the load cell feels it (about 0.25 seconds), with or without the camera. The camera is what finds misses: while the **Replay Putt** tab is open with the camera running and calibrated, the tracker reports "putt ended" (opcode `7`) once per putt, when the ball:

- comes to rest (0.5 seconds),
- rolls off the mat (as soon as it disappears near an edge),
- is lost at the cup (after 0.6 seconds), or
- is hidden anywhere else on the mat for 4 seconds.

A putt that never leaves the bottom-third start zone is not a shot: it is not reported or saved.

If the load cell has not seen a new ball within 0.4 seconds of that report, the main board scores a miss. The app reads the result from Status, shows it, and passes it to the tracker, which ends the trace. When the tracker is not open, misses need the MISS button.

Each putt gets one result. Made balls can stay in the cup. The board rejects putt ended if no putt is in play or the load cell is not responding.

`assets/tracker/index.html` is `index_proj.html` from the OpenCV repository plus the app connection (`reportEnded`, `boardResult`), the timings above, the hidden-ball wait, and the **End putt** button.

## Simulated green and Flatten

The top of the Control page is a 3D model of the green (`assets/green/index.html`, from `putting-green-v6-1.html` without its manual height controls) with the best line to the cup. It follows the actuators as you hold EXT or RET.

Nothing measures actuator position, so the app estimates it from how long each button is held (`lib/green/green_estimate.dart`): a full 2 in stroke takes 5 s at 100% duty, so 6.25 s at the board's 80%. Each press loses 0.15 s to the board's 0.3 s soft start, and the board stops any press after 6.875 s. A move counts only if the board accepted its start. The estimate is saved between launches. If the real stroke takes a different time, change `extendStrokeSeconds` and `retractStrokeSeconds`.

**Flatten** retracts each actuator all the way, one at a time so only one motor runs: 7.8 s of travel each (the 6.25 s stroke plus 25%), as two presses of 6.625 s and 1.49 s because one press cannot exceed the board's 6.875 s limit, with 0.6 s pauses. About 28 s in all. Afterwards each actuator is at a known 0 in. When the app does not know where an actuator is (first launch, or a flatten cut short by a lock, disconnect, RESET or leaving the app), it offers to flatten once per connection. Flatten again to clear drift.

## Speaker mute

The speaker button at the top left of the Control page silences all main-board sounds, including one already playing. The board starts unmuted after a reset.

## Windows UI preview

Install Flutter and Dart extensions in VS Code and ensure Chrome is installed. From this directory:

```powershell
flutter doctor -v
flutter create --platforms=web .
flutter pub get
flutter run -d chrome
```

The browser preview is for UI work. Test BLE on a real iPhone with the PSoC 6.

## Build and run on iPhone

An iPhone build requires macOS with Xcode. From this directory on the Mac:

```sh
flutter doctor
flutter create --platforms=ios .
flutter pub get
flutter devices
flutter run -d <iphone-device-id>
```

Connect and trust the iPhone over USB, enable Developer Mode, and configure signing in Xcode if prompted. Add `NSBluetoothAlwaysUsageDescription` to `ios/Runner/Info.plist`, then rebuild and relaunch the app.

## Project layout

- `lib/main.dart` — app screens and status display
- `lib/ble/actuator_ble_service.dart` — BLE scanning, command writes, and status decoding
- `pubspec.yaml` — Flutter dependencies
