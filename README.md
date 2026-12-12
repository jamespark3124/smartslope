# SmartSlope: Practice any putt on a single, repeatable green

A putting green that reshapes itself. Three motorized actuators tilt the surface to create uphill, downhill, and breaking putts. Waving your putter over the dispenser releases a ball; a load cell in the cup scores the putt; computer vision traces the ball's path; and a phone app controls the green and tracks your stats.

Senior capstone project by **SubPar Engineers** (Nick Mast, James Park, Mason Kren, Jackson Fields), ECE 453, University of Wisconsin–Madison, Fall 2026.

🏆 **Winner of Best ECE 453 Capstone Project (Fall 2026), University of Wisconsin–Madison**

## Demo

<p align="center">
  <a href="https://youtu.be/k5-I0bbWyfs">
    <img src="docs/SmartSlope-thumbnail.jpg" width="70%" alt="Watch the SmartSlope demo on YouTube">
  </a>
  <br>
  <a href="https://youtu.be/k5-I0bbWyfs"><b>▶ Watch the demo on YouTube</b></a>
</p>

## Features

- **Dynamic surface control:** three under-mat actuators adjust the slope and contour of the green to simulate uphill, downhill and breaking putts.
- **One wave, one ball:** waving the putter over the dispenser releases exactly one ball, with no buttons.
- **Automatic scoring:** a weight sensor in the cup detects makes, and computer vision detects when a putt has ended.
- **Embedded intelligence:** a PSoC 6 coordinates the actuators, ball and putt sensing, audio feedback and real-time stats on an onboard display.
- **Computer vision and projection:** a phone camera tracks the ball, and its path is projected onto the green so you can see your last putt while planning the next.
- **Mobile app control:** adjust the green and view your putting stats wirelessly from your phone.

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
3. Computer vision tracks the ball and reports when the putt ends (the ball stops rolling or leaves the mat). The main board then checks the load cell: if it senses the ball, the putt is a make; otherwise it is a miss.
4. The result is saved to the EEPROM, a sound plays, the actuators unlock, and the main board re-arms the dispenser over BLE.

## Design highlights

**Ball dispenser**
- **IR proximity sensing:** an infrared proximity sensor gives reliable, contactless detection of the putter head.
- **Two thresholds:** a wave only counts on "close, then away", so a lingering putter can't re-trigger the dispenser.
- **Event-driven:** the sensor interrupts the microcontroller only when a threshold is crossed; it is never polled.
- **Self-recovering:** the stepper driver sleeps between balls, and state timeouts reset the dispenser if the putter is left in place or the motor stalls.

**Main carrier board**
- **Integrated circuitry:** on-board circuits replaced plug-in modules, for fewer cables and a sturdier board.
- **Noise-resistant cabling:** the cup sensor and display use a differential I2C link that resists motor noise.
- **Persistent stats:** make/miss totals are stored in an EEPROM that keeps its data when unplugged.
- **One I/O expander for all actuators:** a single expander drives all three motor drivers, saving microcontroller pins.
- **Built-in safety:** the actuators are locked during a putt, and every move is time-limited.

**Computer vision**
- **Calibrated view:** the phone camera is calibrated once to a top-down view of the green, then the ball is tracked from the start zone and its path (time and position) is saved for replay.
- **Ignores non-putts:** ball movement in the bottom third of the green is not registered, and the last putt's trace stays on the projector until the next putt.

**Power**
- **Efficient, then clean:** a buck converter handles the large 12 V → 5 V drop, and a linear regulator gives the logic a quiet 3.3 V rail.
- **Protected rails:** voltage supervisors hold the PSoC 6 in reset if a rail fails, and a Schottky diode keeps a debugging laptop's USB supply from back-feeding the 5 V rail.

## Engineering challenges

| Challenge | Fix |
| --- | --- |
| **Power budget:** the motors draw a lot of current, especially when all three actuators move at once. | Sized the power board for the stepper and every actuator running together, so the electronics never run short. |
| **Two power sources:** with the debugging laptop and the external supply both plugged in, the two fought each other. | A diode on the microcontroller's 5 V input lets power flow one way, so the laptop can't push power back. |
| **Display link:** the OLED cable didn't work even though its voltages looked right. | Both pull-ups were on the data line, leaving the clock floating, and a missing bias network left both wires at 2.5 V. We fixed both. |
| **System integration:** the dispenser and phone app run independently, so the main board has to relay messages between them reliably. | Every part resets cleanly at the start and end of each putt, so nothing carries over. |
| **Current limiting:** the actuators drew enough current to trip the motor drivers' over-current protection. | Implemented software PWM with a soft-start ramp to limit the current delivered to each actuator. |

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
| [`hardware/schematics-pdf`](hardware/schematics-pdf) | PDF schematics for the main carrier board and my motion sensor board |
| [`docs`](docs) | Poster, photos and PCB layout images |

## My contributions (James Park)

- **Ball dispenser, end to end:** designed the motion sensor board (VCNL4040 IR proximity sensor with a transistor-driven READY LED) and wrote the dispenser firmware: an interrupt-driven sensor driver, a state machine with timeouts and a backswing lockout so each wave releases exactly one ball, stepper control, and the BLE link to the main board.
- **Main board firmware integration:** combined every peripheral's firmware into one FreeRTOS image, and added the phone-app commands (manual miss, reset stats), the make/miss scoring that combines the camera with the load cell, and PWM control of the actuators.
- **EEPROM:** added the SPI EEPROM to the carrier board so make/miss totals survive power cycles.
- **Calibration and testing:** calibrated the load cell to detect a single ball and tuned the stepper to dispense one ball per wave; brought up each peripheral with CLI commands and verified I2C/SPI traffic with oscilloscope protocol decoding.
- **Phone app:** added a putt prediction simulation based on the actuator heights.

## Team: SubPar Engineers

| Member | Contributions |
| --- | --- |
| **Nick Mast** | Main carrier board layout, bus expander hardware, OLED software, audio amplifier hardware and software, initial BLE link and protocol |
| **Jackson Fields** | Actuator controller hardware and software, power board, initial phone app, phone-to-main-board BLE link |
| **Mason Kren** | Stepper motor hardware and software, load cell hardware and software, computer vision and projector mode |
| **James Park** | Ball dispenser hardware and firmware, main board firmware integration, EEPROM, system calibration and testing |

## Tech stack

PSoC 6 (CY8CPROTO-063-BLE) · FreeRTOS · C · ModusToolbox · Bluetooth LE · I2C / SPI / differential I2C · Altium Designer · Flutter / Dart · Python / OpenCV
