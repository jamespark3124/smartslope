# BLE sensor receiver and phone bring-up

The main board uses BTSTACK over BLESS IPC with the BSP's CM0+ controller
image. `task_ble_init()` creates a startup task before the scheduler starts;
that task initializes the platform and Bluetooth stack. The porting layer
owns subsequent Bluetooth processing.

Stack settings come from `design.cybt`, edited with Bluetooth Configurator.
Save the design to regenerate `GeneratedSource/cycfg_bt_settings.*`,
`GeneratedSource/cycfg_gap.*`, and `GeneratedSource/cycfg_gatt_db.*` before
building. The Main Board service includes a read-only Status characteristic and
a three-byte write-with-response Command characteristic. The BLE module passes the
generated `wiced_bt_cfg_settings` directly to the stack. The design selects
Central and Peripheral, one remote GATT server (sensor), one remote GATT client
(phone), and a local GATT database. The existing central scan/connection,
privacy, MTU, and PDU settings remain unchanged.

The generated `CY_BT_CLIENT_MAX_LINKS` and `CY_BT_SERVER_MAX_LINKS` are both 1.
BTSTACK 5 uses their sum for `ble_max_simultaneous_links`; its GATT configuration
has no separate link-count setting. The BLESS IPC integration passes that same
count to controller `maxConnCount` and allocates `2 * 1532 + 3496 = 6560` bytes
for the controller heap. No BSP, controller image, or sensor firmware change is
required. Compile-time guards catch stale one-link generated configuration.

`GeneratedSource/` is ignored by Git, so a fresh checkout must regenerate
these files from `design.cybt` using Bluetooth Configurator before building.

## Hardware check

1. Build and program the application using the normal ModusToolbox workflow.
2. Open the serial console at 115200 baud and reset the board.
3. Look for `Starting BLE stack over BLESS IPC.`, `BLE stack enabled.`, then
   `BLE scanning for motion sensor.`
4. Power the sensor board with its BLE peripheral firmware. It must advertise
   the service UUID below, register its GATT database, and handle CCCD writes.
5. Expect `BLE sensor found; connecting.`,
   `BLE sensor connected; discovering service.`, and
   `BLE sensor subscribed; waiting for motion.`
6. Enter `ble_status`. Expect `BLE: enabled; sensor=ready` and
   `connected=yes subscribed=yes`. Packet counters appear on a separate line.
7. Run `ble_motion_test` in the SENSOR board's console (if its firmware exposes
   that command), or trigger its motion sensor. Expect
   `Motion detected: sequence=<number>` on this main board and an incremented
   received count.
8. Power off the sensor: expect a disconnect after the link supervision
   timeout, then scanning. Power it back on: expect discovery and subscription
   again without resetting the main board.

`starting` means the stack has not yet reported enable completion. `failed`
means initialization or enable failed; check the boot log for its status code.
`disabled` means the stack subsequently reported that it was disabled. These
states describe the local stack. The sensor phase and connected/subscribed
flags describe the remote connection. `enabled` alone does not mean connected.

## Shared sensor protocol

See `source/app_hw/ble_protocol.h` for the constants and UUID byte order.

| Item | UUID |
| --- | --- |
| Advertised primary service | `55E75452-E2E1-498A-B8C8-314B46610001` |
| Notify motion characteristic | `D897B1AB-7DF8-4443-A8AF-0CA58286DA86` |
| Client Characteristic Configuration descriptor | `0x2902` |
| Write dispense-ready characteristic (optional) | `A457DCCC-CAC8-4E30-A88B-2007A493A70D` |

When a putt is made, the main board writes (write request, with response)
four bytes to the dispense-ready characteristic: version `01`, event `02`,
putt sequence low byte, high byte. The sensor/dispenser should allow a new
ball to be released when it receives this. The characteristic must be in the
same service as motion and have the Write property. If it is missing, the
main board logs a warning at subscription and keeps the request pending; it
is sent as soon as a sensor exposing it subscribes. Failed writes retry
every second. `ble_status` reports it on its last line.

The receiver matches complete or partial 128-bit service lists in legacy
advertisements/scan responses, discovers service/characteristic/descriptor
handles at runtime, and writes `01 00` to the motion CCCD. Descriptor discovery
stops before the next characteristic, so it cannot subscribe to a neighbor's
CCCD. It waits for the successful write response before reporting subscribed.

Motion notifications must have exactly four bytes: version `01`, event `01`,
sequence low byte, sequence high byte. For example, `01 01 2A 00` is event 42.
The receiver rejects invalid length/version/event and ignores consecutive
duplicate sequence numbers. Sequence wraparound is valid; duplicate tracking
resets on reconnect. Counters accumulate until reset/stack re-enable.
Notification callback statuses reporting the link as unencrypted (`0x878f`)
or encrypted without MITM (`0x878e`) are accepted alongside success. These
describe link security, not payload errors; this bring-up protocol does not
require pairing/encryption. Other unexpected statuses are rejected and logged.

Scan sessions follow the generated durations. A stack-owned timer retries
after scan completion/start failure and disconnection with a two-second
minimum wait. Connection attempts time out after 30 seconds and are canceled;
discovery/subscription stages time out after 15 seconds and disconnect. The
receiver waits for the terminal disconnect/cancel callback before retrying.

The configuration reserves two LE connections and uses legacy GATT bearers.
The main board advertises for a phone after establishing the sensor connection.
Identity and bonding keys are not persisted across resets. The service UUID
identifies compatible devices, not an authenticated peer. With multiple
sensors advertising that UUID, the first matching device is selected.

Notifications carry no application acknowledgment and can be lost while
disconnected. Sensor-side firmware is required for the end-to-end hardware test.

## Phone interface

The main board remains central to the sensor while acting as peripheral to one
phone. It tracks connection IDs, addresses, address types, and local roles
separately. Sensor discovery, CCCD subscription, motion reception, and
dispense-ready writes continue to use only the sensor connection ID.

Advertising contains flags and the phone service UUID. The scan response carries
the complete name `ECE453 Main`, keeping each legacy packet within 31 bytes.
Advertising starts after sensor connection and retries from the recovery timer
on failure. It stops automatically on phone connection. A phone disconnect
restarts advertising while retaining the sensor link. A sensor disconnect clears
only the sensor link; before rescanning, advertising is stopped and its stop event
is awaited. An established phone connection stays active during sensor recovery.
When no sensor is connected, a disconnected phone must wait for sensor recovery
before the main board advertises again. Scanning and advertising are serialized;
two established connections run simultaneously. Unexpected extra connections are
disconnected without replacing either tracked link.

The main board exposes a phone service with read-only status and a
write-with-response command value. The command characteristic is intentionally
unauthenticated for this lab prototype; any nearby BLE central that connects
can request actuator movement or putt reset.

| Item | UUID |
| --- | --- |
| Main Board service | `55E75452-E2E1-498A-B8C8-314B46610002` |
| Read-only Status characteristic | `55E75452-E2E1-498A-B8C8-314B46610003` |
| Writable Command characteristic | `55E75452-E2E1-498A-B8C8-314B46610004` |

Discover handles rather than hard-coding them. Status reads return sixteen bytes:

| Bytes | Meaning |
| --- | --- |
| 0 | Phone status format version, `01` |
| 1 | Flags: bit 0 sensor connected, bit 1 sensor subscribed/ready, bit 2 dispense pending, bit 3 actuators locked / putt in progress, bit 4 putt totals loaded from the EEPROM, bit 5 speaker muted, bits 6-7 latest putt's result (0 none yet or reset, 1 made, 2 missed) |
| 2-3 | Last accepted motion sequence, unsigned little-endian 16-bit |
| 4-7 | Accepted motion count, unsigned little-endian 32-bit |
| 8-11 | Putts made (EEPROM), unsigned little-endian 32-bit |
| 12-15 | Putts missed (EEPROM), unsigned little-endian 32-bit; total putts is made + missed |

Bytes 8-15 read as zero until flag bit 4 is set at startup. The phone polls
Status once a second, so a make, miss or `putt reset` shows up within a second.

Command writes are exactly three bytes: version, opcode, argument. Version is
`1`; opcodes are start extend `1`, start retract `2`, stop `3`, reset/cancel
putt `4`, manual miss `5`, reset stats `6`, putt ended `7`, and mute `8`. Actuator IDs are A1=`1`, A2=`2`,
A3=`3`; mute uses `1` to mute and `0` to unmute; the others use `0`. Reset stats zeroes the
EEPROM make/miss totals (like `putt reset`) and leaves the game state alone. Manual miss does everything `putt_miss` does (EEPROM
miss, miss sound, unlock, Putt Missed screen, dispenser released) but is rejected
unless a putt is in play and has not already been scored.

Putt ended is the camera's report that the ball stopped or left the mat. The
board scores a miss unless the load cell sees one ball's added weight within 0.4
seconds. It is rejected unless an unscored putt is in play and the load cell is
responding. A ball in the cup scores a make immediately, without waiting for
putt ended. Each putt gets one result. Mute holds the DAC at its
midpoint; it does not power down the amplifier and is not kept across resets.

Invalid
lengths, versions, opcodes, and IDs are rejected. Start commands are rejected
while the actuator lock is active. A lock event brakes outputs and discards
pending commands.

The sequence is meaningful after at least one accepted motion event; the count
and last sequence follow the existing sensor diagnostics. Reads work while the
sensor is disconnected. The service also supports GAP name/appearance reads,
read-by-type, read offsets, and MTU exchange (local MTU remains 23). Each response
owns a snapshot until the stack returns its buffer.

`ble_status` now prints a fifth line with phone connection ID and advertising
state. The first four sensor/dispense diagnostic lines retain their format.

### Dual-connection hardware regression checks

Build validation alone cannot establish radio/controller behavior. Perform these
checks on hardware before adopting this branch as the working firmware:

1. Run the existing sensor-only checks above first, including motion and a
   successful dispense-ready write. Confirm the same sensor UUIDs and packets.
2. With the sensor subscribed, scan from a BLE phone utility. Find `ECE453 Main`
   by the Main Board service UUID, connect, discover services, and read Status.
   Expect version `01` and flags bits 0/1 set. `ble_status` must show two distinct,
   nonzero connection IDs and advertising off.
3. Trigger sensor motion while the phone repeatedly reads Status. Verify motion
   counts increase and the existing actuator lock/Ready behavior still works.
   Exercise the application's putt/dispense path and verify the sensor receives
   its existing four-byte dispense-ready request with the phone connected.
4. Disconnect the phone. Verify sensor subscription and dispense still work,
   advertising resumes, and the phone reconnects without sensor rediscovery.
5. Keep the phone connected and power off the sensor. Verify phone reads continue
   and report sensor flags clear after supervision timeout. Restore sensor power;
   verify scanning, discovery, subscription, motion, and dispense recover while
   the phone retains its connection ID.
6. Disconnect both peers, restore the sensor, then reconnect the phone. Repeat
   disconnect/reconnect cycles and confirm neither link overwrites the other.
   With both connected, try a second phone; it must not replace either link.
7. Read GAP name/appearance and Status by handle and UUID, request a larger MTU,
   read Status with valid/invalid offsets, and try writing Status. Expect MTU 23,
   valid reads, an invalid-offset error beyond byte 8, and writes rejected.
8. Leave the sensor absent at boot: verify normal scan retries. Restore it and
   verify phone advertising starts only after sensor connection. Check both
   connection orders during recovery, and reset the main board to repeat startup.

## Motion, actuator lock, and Ready

The first accepted motion notification posts a copied event (sequence and
reception tick) to the application's one-element motion queue. The BLE callback
does not wait for I2C or perform OLED work. Later motion events are still counted
by BLE but do not repeat this sequence or restart the delay.

The motion worker requests an actuator lock. The actuator task drains pending
movement commands, brakes all three outputs, and clears movement timers. The
I/O expander also latches a guard
that clamps queued/future writes to brake on P0-P5 and keeps these pins
configured as outputs. Console and BLE movement requests are rejected while
locked.

The expander acknowledges successful output/config I2C writes. Failures retry;
Ready is withheld until those writes succeed. After at least one second from
motion reception AND brake acknowledgment, the motion worker queues the existing
centered Ready screen. OLED initialization/bus-lock failures retry. Actual screen
appearance can be later due to I2C contention or failures. I2C success confirms
the writes, not the actuator's mechanical position or holding force.

Putt-made unlocks the actuators and releases the next ball. The phone Reset
command cancels the current putt: it unlocks after brake processing, clears the
motion latch, and neither increments the putt count nor dispenses a ball. BLE
disconnection alone does not unlock the game.

Console `control <1-3> <extend/retract>` retains its timed endpoint movement.
Phone start commands energize an actuator until its stop command is processed.
The actuator task imposes a 5.5-second maximum run time as a disconnect/lost-stop
failsafe. Phone STOP brakes that actuator. No actuator position is measured or
estimated; the user chooses whether to extend or retract based on the green.
Normal motor output changes wait for the expander's I2C result; failed
stop/brake writes are retried before the actuator task reports stopped.

Hardware checks after flashing this main board:

1. With the sensor subscribed, run sensor `ble_motion_test`. Expect a lock
   request log, `Actuators locked; brake write confirmed`, and Ready after about
   one second (or later if hardware initialization fails).
2. Try `control 1 extend` and commands for actuators 2/3: expect the locked
   response and no movement.
3. Reset the main board, start an actuator move before motion, then trigger
   motion: verify the active motor stops before its normal 5.5-second travel
   deadline. Check all three actuators, including concurrent movement.
4. Connect the phone app with the actuator lock clear. Hold EXT, then release:
   verify immediate braking. Repeat with RET and each actuator. Drop the BLE
   connection while moving and verify the 5.5-second firmware cutoff brakes it.
5. Trigger motion and verify phone movement commands are rejected while locked.
   Use Reset and verify actuators unlock without incrementing the putt count or
   sending another dispense-ready request. Verify the next motion locks again.
6. Send repeated motion events: verify they do not restart the countdown.
   Restart the sensor after locking: the lock must remain active.
7. If the expander is unavailable, expect brake-write retries and no Ready.
   Restore it: expect a confirmed brake and then Ready. If the OLED is unavailable,
   the actuator lock remains active while the OLED worker retries.
