# Speaker bench setup

The TAS5441-Q1 I2C connections are SDA=P10_1,
SCL=P10_0, and 7-bit address 0x6C. The DAC output is P9_6, which the carrier
board routes to IO_1. On the earlier tested assembly, P9_6 did not have
continuity to IO_1 and a jumper supplied the signal. Verify routing before
powering up. Keep the coupling capacitor between IO_1
and IN_P, and connect the speaker between SP_OUT_P and SP_OUT_N.

The bench test produced a continuous tone at DAC amplitude 9000, but amplitude
10000 caused clicking with the undervoltage fault bit set. Subsequent CLI testing
with an 8000 limit failed at 90% and 100%, but worked at 80% and below. CLI volume
now scales 0..100% to DAC amplitude 0..6400 around midpoint 32768, so the new 100%
matches the previous working 80%. This limit is based on the tested setup, not
a guarantee for every frequency, speaker, or supply.
More output requires fixing power delivery, not disabling protection.

After `make program`, open the console at 115200 baud and enter:

```text
speaker_buzz 188 5000 50
speaker_buzz 188 5000 100
```

These play five-second tones at half and full configured volume. The timer is
explicitly set to 1 MHz with 22 ticks per DAC update; DDS sets the requested pitch.

The temporary amplifier diagnostics task and its serial logging have been removed.
During testing it confirmed undervoltage at higher output levels. Further testing
at 150 Hz failed at amplitude 6400 but worked at 3200 (50% CLI volume); the current
maximum is therefore not reliable across all frequencies. The normal serial
console remains available for speaker commands.

Register reference: https://www.ti.com/lit/gpn/TAS5441-Q1, section 7.5.
No reliable FAULT-pin measurement was established because the schematic did not
show a pull-up on that open-drain output. STANDBY_N was verified steadily high.
