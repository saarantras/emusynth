# emusynth Wiring

## Arduino Uno pinout (v1)

```
D0  -- USB RX (reserved, don't use)
D1  -- USB TX (reserved)
D2  -- valve V31  A   amidite      ---> Pi GPIO / LED
D3  -- valve V32  G   amidite      ---> Pi GPIO / LED
D4  -- valve V33  C   amidite      ---> Pi GPIO / LED
D5  -- valve V34  T   amidite      ---> Pi GPIO / LED
D6  -- valve V35  TET activator    ---> Pi GPIO / LED
D7  -- valve V17  Column 1         ---> Pi GPIO / LED
D8  -- valve V18  Column 2         ---> Pi GPIO / LED
D9  -- valve V19  Column 3         ---> Pi GPIO / LED
D10 -- valve V20  Column 4         ---> Pi GPIO / LED
D11 -- DONE pulse (HIGH ~100ms on synthesis end; Pi edge-triggers a stop)
D12 -- INPUT from Pi: STOP request (pulse HIGH >=50ms to abort)
D13 -- heartbeat (onboard LED) + piezo buzzer (Murata, passive)

A0  -- LCD RS
A1  -- LCD E
A2  -- LCD D4
A3  -- LCD D5
A4  -- LCD D6
A5  -- LCD D7
```

## 16x2 HD44780 LCD (parallel, 4-bit mode)

The classic 1602 LCD module has 16 pins. Wire as follows:

| LCD pin | Name | Connects to                                    |
|---------|------|------------------------------------------------|
| 1       | VSS  | GND                                            |
| 2       | VDD  | +5V                                            |
| 3       | V0   | center pin of 10k pot (ends to +5V and GND)    |
| 4       | RS   | Uno A0                                         |
| 5       | RW   | GND (we only write)                            |
| 6       | E    | Uno A1                                         |
| 7-10    | D0-3 | no connect (4-bit mode)                        |
| 11      | D4   | Uno A2                                         |
| 12      | D5   | Uno A3                                         |
| 13      | D6   | Uno A4                                         |
| 14      | D7   | Uno A5                                         |
| 15      | A    | +5V through 220 ohm resistor (backlight anode) |
| 16      | K    | GND (backlight cathode)                        |

The 10k pot on V0 sets contrast; if the screen is blank or all boxes, turn it.

## v1 -> Pi GPIO (logic level)

Each valve pin drives one Pi GPIO input directly. **The Pi's GPIO pins are
3.3V tolerant -- do not feed them the Uno's 5V output directly.** Use either:

- A resistor divider: 1k in series + 2k to GND on each line (drops 5V -> 3.3V).
- Or a 74LVC245 / 74HC4050 level shifter if you prefer a clean IC.

Common ground between Uno and Pi is mandatory.

## Piezo buzzer (D13)

A passive Murata-style piezo gives an audible click on every Pi STOP pulse,
useful for verifying the hardware loop without starting a synthesis. Shares
D13 with the heartbeat LED -- they don't conflict (tone() takes over briefly,
heartbeat resumes).

```
piezo lead 1 ------ Uno D13
piezo lead 2 ------ GND rail
```

Piezo is non-polarized; either lead either side. No series resistor needed.

Test from Serial Monitor: `BEEP` -- 1.5 kHz, 80 ms tone burst.

## Pi -> Uno STOP line (D12)

The Pi can abort an in-progress synthesis by pulsing Uno D12 HIGH. Direction
is Pi 3.3V -> Uno input, which the Uno reads cleanly as HIGH (no level
shifter needed in this direction).

Wiring:

```
Pi GPIO17 (3.3V) ---------------- Uno D12
                                  |
                          [10k pulldown]
                                  |
                                Uno GND  (= Pi GND, common ground)
```

The 10k pulldown is **required**. Without it, an unconnected or powered-off
Pi leaves D12 floating, which can pick up noise and randomly abort runs.
With it, "no Pi" = D12 always LOW = always safe.

Pi-side protocol (Python, RPi.GPIO):

```python
import RPi.GPIO as GPIO, time
GPIO.setmode(GPIO.BCM)
GPIO.setup(17, GPIO.OUT, initial=GPIO.LOW)
# ... to stop:
GPIO.output(17, GPIO.HIGH)
time.sleep(0.1)            # >= 50ms so the Uno's poll catches it
GPIO.output(17, GPIO.LOW)
```

When the Uno detects the stop, it: kills all valve outputs, drains the
streaming queue, returns to IDLE, emits `CAPITI INTERRUPT` on the serial
trace, and shows `CAPITI / INTERRUPT` on the LCD. Any in-flight `STREAM` is
aborted and the host will get no further `NEXT` replies.

(CAPITI is the name of the Pi-side decoder/controller software.)

## v2 sketch -- 24V realistic drive (not yet built)

For the more realistic prototype:

```
[Uno D2..D11] -> [ULN2803A or discrete N-MOSFETs] -> [24V solenoid / dummy load] -> 24V
                                                                                     |
                                                                     [PC817 opto] ---+
                                                                          |
                                                                 [Pi GPIO 3.3V]
```

Notes:
- ULN2803A is the easy path: 8 Darlington drivers in one DIP, built-in
  flyback diodes. Needs a second chip for pins 9-10.
- 24V rail must have a fuse (500mA fast-blow is plenty for dummy loads;
  real solenoids are ~200mA each, size accordingly).
- PC817 optos give galvanic isolation between the 24V side and the Pi.
  Wire LED side in parallel with the solenoid (with current-limit resistor
  ~2.2k for 24V); collector side pulls Pi GPIO low through the opto's
  output transistor with a 10k pullup to 3.3V.
- The Pi reads the inverted signal (LOW when valve active). Easy to flip in
  software, or add an inverter if it bothers you.

## Bench test checklist

1. Wire LCD only, verify "emusynth v0.1 / IDLE" on power-up.
2. Add one LED + 220 ohm resistor on D2 (A line). Send `LOAD A`, `DIL 0.01`,
   `RUN`. You should see the LED flash briefly during the COUPLE phase of
   that single base.
3. Add LEDs on all 10 valve pins. `LOAD ACGT`, `DIL 0.01`, `RUN` and watch
   the pattern. At 0.01x a 4-base run takes ~7 seconds.
4. Bump to `DIL 1.0` and leave it running in the background to confirm
   realtime timing matches the ~4-6 min/base expectation.
