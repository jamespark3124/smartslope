# Main Board Firmware (PSoC 6, FreeRTOS)

The hub of SmartSlope. One FreeRTOS image runs a task per peripheral, linked by queues, with a mutex guarding the shared I2C bus.

| Task (`source/app_hw/`) | Role |
| --- | --- |
| `task_actuator_control.c`, `task_io_expander.c` | Hold-to-move actuator control through the TCA9534, PWM, 5.5 s auto-stop, lock during a putt |
| `task_loadcell.c` | NAU7802 load cell over differential I2C; detects a ball dropping into the cup |
| `task_motion.c` | Putt sequencing: lock, Ready screen, scoring, unlock, re-arm the dispenser |
| `task_eeprom.c` | M95512 SPI EEPROM; make/miss totals in two CRC-checked slots |
| `task_oled.c` | SSD1306 OLED status and result screens |
| `task_speaker.c` | Sine-table synthesis through the DAC to the TAS5441 amplifier |
| `task_ble.c`, `ble_protocol.h` | Dual-role BLE: central to the ball dispenser, peripheral to the phone app |
| `task_console.c` | FreeRTOS+CLI test commands for every peripheral |

See [`docs/ble-bringup.md`](docs/ble-bringup.md) for the BLE protocol.

## Building

Open in ModusToolbox 3.x, run `make getlibs` to fetch the Infineon libraries listed in `deps/`, then `make build` / `make program` for `TARGET=APP_ECE453_FREERTOS`.
