# Power Board (Altium)

Takes a 12 V external supply and produces the system rails:

- **12 V** for the actuator and stepper motor drivers
- **5 V** from a TPS562201 synchronous buck converter
- **3.3 V** from a TLV1117LV33 linear regulator

Voltage supervisors monitor the 5 V and 3.3 V rails and hold the PSoC 6 in reset if either fails. Layout images are in [`docs/layouts`](../../docs/layouts). Only the schematic sheets are included; the Altium project, PCB, libraries and BOMs are not.
