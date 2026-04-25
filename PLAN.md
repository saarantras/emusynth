# emusynth -- Phase 1 Plan (Arduino Pulse Generator)

## Goal
Build an Arduino Uno that emulates the solenoid pulse output of an Applied
Biosystems 3400 DNA Synthesizer running cycle script LV200-PO. Output is a set
of digital lines whose rising/falling edges match (at a configurable time
dilation) the real valve activation pattern for a user-supplied nucleotide
sequence. A 16x2 LCD shows live status (current base, cycle phase, column,
dilation, elapsed time). A Raspberry Pi (Phase 2) will read these lines via
GPIO and reconstruct the original sequence.

## Target behavior
Serial command interface at 115200 baud:

```
LOAD ACGTTGCA        # load sequence into memory
COL 1                # set active column (1-4)
DIL 0.1              # set time dilation (0.1 = 10x faster than real)
RUN                  # begin emulation
STOP                 # halt
STATUS               # dump current state
```

While running, the Uno walks the cycle script once per base: Detritylate ->
Couple -> Cap -> Oxidize -> Wash. Within each procedure it pulses the
corresponding valve pins per the timing table in Appendix A of the 3400 manual
(LV200-PO), scaled by the dilation factor. The LCD updates each phase
transition. Serial emits a human-readable trace.

## Valve -> pin map (v1, reduced set: 10 lines)
Full machine has 53 solenoids. v1 keeps the minimum sufficient for sequence
decoding plus cycle-phase disambiguation.

| Uno pin | Valve # | Function                           | Notes                     |
|---------|---------|------------------------------------|---------------------------|
| D2      | V31     | Base A amidite                     | base-identity line        |
| D3      | V32     | Base G amidite                     | base-identity line        |
| D4      | V33     | Base C amidite                     | base-identity line        |
| D5      | V34     | Base T amidite                     | base-identity line        |
| D6      | V35     | Tetrazole (activator)              | coupling sync marker      |
| D7      | V17     | Column 1 select                    | column-select line        |
| D8      | V18     | Column 2 select                    | column-select line        |
| D9      | V19     | Column 3 select                    | column-select line        |
| D10     | V20     | Column 4 select                    | column-select line        |
| D11     | (OR)    | "Other reagent" composite          | TCA/ACN/Cap/Ox/DCM/I2 OR'd|

Reserved:
- D0, D1 -- USB serial (host comms)
- A0-A5 -- HD44780 LCD in 4-bit mode: RS=A0, E=A1, D4=A2, D5=A3, D6=A4, D7=A5
  (RW tied to GND; contrast via pot on V0; backlight via resistor on A/K)
- D13 -- heartbeat (onboard LED)
- D12 -- spare

## Cycle timing (from LV200-PO, Appendix A)
Per base:
- Detritylate: PressureTCA 2s, PressureACN 2s, PressureDCM 2s,
  DCMToCWaste 20s, TCAToCWaste 60s (MONitor), wash cycles ~30s total
- Couple: TET push 1.8-2.3s (TTIME), amidite+TET coupling 20s (CTIME A/G/C/T)
- Cap: PressureCapAB, CapA+B ~10s, wash
- Oxidize: PressureIodine, Iodine ~15s, wash
- Wash: ACN flush ~20s

Full cycle ~4-6 minutes per base at 1.0x dilation.

Dilation factor scales all `delay()` calls. At 0.01x, a 64-base synthesis
finishes in ~2-4 seconds -- useful for Pi-side decoder iteration.

## Code structure (single .ino file)
```
emusynth.ino
  - pin definitions + valve map table
  - LiquidCrystal_I2C lcd (or LiquidCrystal for parallel fallback)
  - Cycle step struct { valve_mask; duration_ms; label; }
  - Procedure tables: DETRIT[], COUPLE[], CAP[], OXIDIZE[], WASH[]
  - state machine: IDLE, RUNNING, PAUSED
  - serial parser (line-buffered)
  - runCycle(base, col, dilation): walks the procedure tables
  - updateLCD(phase, base, pos, total)
  - heartbeat on D13
```

Procedure tables are `PROGMEM` structs so they don't eat SRAM. Duration is
stored in ms at 1.0x; scaling happens at playback.

## Deliverables for Phase 1
1. `emusynth.ino` -- Arduino sketch, compiles against Arduino IDE 2.x with
   LiquidCrystal_I2C library (or LiquidCrystal for parallel fallback).
2. `WIRING.md` -- pin table, LCD wiring (both I2C and parallel variants), and a
   forward-looking sketch of the v2 24V driver + PC817 opto level-shifter for
   when the Pi gets wired up.
3. `tests/` -- host-side Python script that reads the Uno's serial trace,
   parses the `[trace]` lines, and asserts the emitted valve-pulse sequence
   matches the expected sequence for a test input. Run with a known sequence
   at high dilation to verify cycle-script fidelity before the Pi is involved.

## Non-goals for Phase 1
- Real 24V drive (Phase 1.5)
- Pi-side decoder (Phase 2)
- Modified bases (positions 5-8, V27-30)
- RNA or phosphorothioate cycle scripts (LV200-RNA, LV200-PS)
- Multi-column parallel synthesis (COL is settable but only one column active
  per run; real machine runs up to 4 in parallel)

## Open questions before coding
1. Is the starter-kit LCD I2C (with a PCF8574 backpack, 4 pins: VCC/GND/SDA/SCL)
   or parallel HD44780 (16 pins)? Affects library choice but not valve wiring.
2. Should `RUN` without a prior `LOAD` do anything, or error? (Proposal: error.)
3. Trace format -- human-readable lines like
   `[t=12345ms] phase=COUPLE base=A col=1 valves=0x24` vs. CSV. Proposal:
   prefixed tagged lines, easy for the Python test harness to regex.
