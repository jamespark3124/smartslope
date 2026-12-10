# SmartSlope

**A putting green that reshapes itself.** Three motorized actuators tilt the surface to create uphill, downhill and breaking putts. Waving your putter over the dispenser releases a ball, a load cell in the cup scores the putt, computer vision traces the ball's path, and a phone app controls the green and tracks your stats.

Senior capstone project, ECE 453, University of Wisconsin–Madison (Fall 2026), Team 04.

<p align="center">
  <img src="docs/main.jpeg" width="32%" alt="Main carrier board">
  <img src="docs/dispenser.jpeg" width="32%" alt="Ball dispenser">
  <img src="docs/power.jpeg" width="32%" alt="Power board">
</p>

📄 [Project poster](docs/SmartSlope-Poster.pdf)

## System overview

```mermaid
flowchart LR
    App["Phone App<br/>(Flutter + OpenCV)"]
    subgraph Dispenser["Ball Dispenser"]
        DMCU["PSoC 6<br/>FreeRTOS"]
        Prox["VCNL4040<br/>IR proximity"]
        Step["DRV8428<br/>stepper"]
        DMCU -- I2C + INT --> Prox
        DMCU -- STEP/DIR --> Step
    end
    subgraph Main["Main Carrier Board"]
        MMCU["PSoC 6<br/>FreeRTOS"]
        IOX["TCA9534 → 3× DRV8251<br/>actuators"]
        EE["M95512 EEPROM"]
        Amp["TAS5441 amp<br/>+ speaker"]
        PCA["PCA9615<br/>differential I2C"]
        MMCU -- I2C --> IOX
        MMCU -- SPI --> EE
        MMCU -- DAC --> Amp
        MMCU -- I2C --> PCA
    end
    PCA --> LC["NAU7802<br/>load cell (cup)"]
    PCA --> OLED["SSD1306 OLED"]
    App <-- "BLE: commands / status" --> MMCU
    DMCU <-- "BLE: motion / dispense-ready" --> MMCU
```

**A putt, end to end**

1. A putter wave is detected by the dispenser's IR proximity sensor, and the stepper releases exactly one ball.
2. The dispenser notifies the main board over BLE. The actuators lock and the OLED shows "Ready".
3. The load cell detects a made putt. Otherwise, the camera reports that the putt ended, and if no ball reaches the cup within 400 ms it counts as a miss.
4. The result is saved to the EEPROM, a sound plays, the actuators unlock, and the main board re-arms the dispenser over BLE.

## PCB layouts

<!--
  Export each layout from Altium (File > Smart PDF, or a 3D-view screenshot), save it in
  docs/layouts/ with the filenames below, then delete this comment and the two arrows below.

<p align="center">
  <img src="docs/layouts/main-carrier-board.png" width="49%" alt="Main carrier board layout">
  <img src="docs/layouts/power-board.png" width="49%" alt="Power board layout">
</p>
<p align="center">
  <img src="docs/layouts/motion-sensor-board.png" width="49%" alt="Motion sensor board layout">
</p>
-->

## Repository layout

| Path | Contents |
| --- | --- |
| [`firmware/main-board`](firmware/main-board) | FreeRTOS firmware for the main carrier board (all peripherals in one image) |
| [`firmware/ball-dispenser`](firmware/ball-dispenser) | FreeRTOS firmware for the ball dispenser |
| [`mobile-app`](mobile-app) | Flutter iPhone app: actuator control, stats, putt replay |
| [`computer-vision`](computer-vision) | OpenCV putt tracker and projector mode |
| [`hardware/main-carrier-board`](hardware/main-carrier-board) | Altium schematics for the integrated main carrier board |
| [`hardware/power-board`](hardware/power-board) | Altium schematics for the 12 V / 5 V / 3.3 V power board |
| [`hardware/schematics-pdf`](hardware/schematics-pdf) | PDF schematics, including my motion sensor board |
| [`docs`](docs) | Poster, photos and PCB layout images |

## My contributions (James Park)

- **Ball dispenser, end to end:** designed the motion sensor board (VCNL4040 IR proximity sensor with a transistor-driven READY LED) and wrote the dispenser firmware: an interrupt-driven sensor driver, a state machine with timeouts and a backswing lockout so each wave releases exactly one ball, stepper control, and the BLE link to the main board.
- **Main board firmware integration:** combined every peripheral's firmware into one FreeRTOS image, and added the phone-app commands (manual miss, reset stats), the make/miss scoring that combines the camera with the load cell, and PWM control of the actuators.
- **EEPROM:** added the SPI EEPROM to the carrier board so make/miss totals survive power cycles.
- **Calibration and testing:** calibrated the load cell to detect a single ball and tuned the stepper to dispense one ball per wave; brought up each peripheral with CLI commands and verified I2C/SPI traffic with oscilloscope protocol decoding.
- **Phone app:** added a putt prediction simulation based on the actuator heights.

## Team

| Member | Contributions |
| --- | --- |
| **Nick Mast** | Main carrier board layout, bus expander hardware, OLED software, audio amplifier hardware and software, initial BLE link and protocol |
| **Jackson Fields** | Actuator controller hardware and software, power board, initial phone app, phone-to-main-board BLE link |
| **Mason Kren** | Stepper motor hardware and software, load cell hardware and software, computer vision and projector mode |
| **James Park** | Ball dispenser hardware and firmware, main board firmware integration, EEPROM, system calibration and testing |

## Tech stack

PSoC 6 (CY8CPROTO-063-BLE) · FreeRTOS · C · ModusToolbox · Bluetooth LE · I2C / SPI / differential I2C · Altium Designer · Flutter / Dart · Python / OpenCV
