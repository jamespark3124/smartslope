# Main Carrier Board (Altium)

Altium schematic sheets (.SchDoc) for the SmartSlope main carrier board. It hosts the CY8CPROTO-063-BLE PSoC 6 kit and integrates the circuitry that began as separate mezzanine boards:

| Sheet | Contents |
| --- | --- |
| 02-ActuatorController | TCA9534 I/O expander driving three DRV8251 brushed-motor drivers |
| 03-EEPROM | M95512 64 KB SPI EEPROM for make/miss statistics |
| 04-MCU | PSoC 6 development kit connections |
| 05-Power | Board power |
| 06-Audio-Amp | TAS5441 audio amplifier driven by the PSoC 6 DAC |
| 07 / 07a-BusExpander | PCA9615 differential I2C buffers for the load cell and OLED cable runs |

PDF exports of the schematics are in [`../schematics-pdf`](../schematics-pdf). Layout images are in [`docs/layouts`](../../docs/layouts). Only the schematic sheets are included; the Altium project, PCB, libraries and BOMs are not.
