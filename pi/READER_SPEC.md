# CAPITI reader spec (Pi-side decoder)

Handoff doc for the agent writing `pi/capiti_decoder.py`. The decoder reads
GPIO lines coming from the Uno (running `emusynth.ino` v0.4) and reconstructs
the synthesized nucleotide sequence in real time.

## Hardware setup

Uno digital pins drive each line. Each line goes through a 1 k + 2 k voltage
divider before reaching the Pi GPIO (5 V Uno output -> 3.33 V at the Pi).
Pi 4 GPIO inputs treat 3.33 V cleanly as HIGH (threshold ~2.0 V).

| Signal | Uno pin | Pi BCM GPIO | Pi physical pin | Wired now? |
|--------|---------|-------------|-----------------|------------|
| A      | D2      | 5           | 29              | YES        |
| G      | D3      | 6           | 31              | YES        |
| C      | D4      | 13          | 33              | YES        |
| T      | D5      | 19          | 35              | YES        |
| TET    | D6      | 26          | 37              | YES        |
| COL1   | D7      | 12          | 32              | not yet    |
| COL2   | D8      | 16          | 36              | not yet    |
| COL3   | D9      | 20          | 38              | not yet    |
| COL4   | D10     | 21          | 40              | not yet    |
| DONE   | D11     | 22          | 15              | not yet    |

Already wired (do not touch):
- STOP (Pi -> Uno output): BCM 17, physical pin 11. Used by `capiti_interrupt.py`.
- Common ground between Pi and Uno (mandatory).

## Cycle structure (what the decoder will see on the wires)

Per base synthesized, the Uno runs 5 procedures in order: Detritylate, Couple,
Cap, Oxidize, Wash. Only the **Couple** procedure activates the base/TET
lines. Cap/Ox/Wash/Detrit all leave A/G/C/T/TET LOW.

The Couple procedure has 4 steps. Times listed are at DIL=1.0 (realtime);
they scale linearly with DIL. **The decoder must NOT hardcode any timing.**

| Step       | A/G/C/T line | TET line | COLn line | Duration @1.0x |
|------------|--------------|----------|-----------|----------------|
| PRESS_AMID | active base HIGH | LOW  | active HIGH | 3 s          |
| TET_PUSH   | active base HIGH | HIGH | active HIGH | 2 s          |
| COUPLE     | active base HIGH | HIGH | active HIGH | 20 s         |
| FLUSH      | LOW              | LOW  | active HIGH | 6 s          |

So the timeline of one base looks like (where `_` = LOW, `#` = HIGH):

```
Detritylate (~143s)   |Couple (~31s)         |Cap+Ox+Wash (~53s)|...
base line: __________________###############_______________________
TET line:  _______________________############_____________________
COL line:  __________________######################################
```

## Decoding rule

**On every rising edge of the TET line, sample A/G/C/T. Exactly one of those
four lines is HIGH; that is the base for this cycle.**

This rule is dilation-invariant -- it works identically at DIL=1.0 (5 min/base)
and at DIL=0.0001 (~15 ms/base). The TET rising edge fires exactly once per
base regardless of speed.

Why TET rising edge specifically:
- Base line goes HIGH 3 s (at 1.0x) before TET, during PRESS_AMID -- not a
  reliable trigger because PRESS_AMID could in principle fire without a
  successful coupling in future cycle scripts.
- TET goes HIGH at the start of TET_PUSH and stays HIGH through COUPLE.
- TET fires once per coupling. One coupling = one base.

When TET fires, the base line is guaranteed already stable (it's been HIGH
since PRESS_AMID started). No need for sampling delay.

## End-of-synthesis

Once the DONE line is wired (currently not), edge-trigger on its rising edge:
the Uno pulses DONE HIGH for 100 ms when the synthesis finishes. On that
event, dump the reconstructed sequence and exit (or whatever the consumer
wants).

Until DONE is wired, the decoder should accept either a known expected length
(`--expected-bases N`) or run until the user Ctrl-C's it.

## Dilation robustness checklist

- **Use GPIO interrupts, not polling.** `gpiozero.DigitalInputDevice` with
  `when_activated` callbacks is the right primitive on Pi 4. Polling at any
  fixed rate will miss events at high speedups.
- **No software debounce above ~1 ms.** At DIL=0.0001 a step can be 1-2 ms,
  so a 5 ms debounce would swallow real events. The 1k+2k divider + Pi
  Schmitt input gives clean enough edges that no debounce is needed.
- **Don't infer timing.** The decoder should not assume "couple takes ~20 s"
  or anything similar. Treat the TET edge as the only timing signal.
- **Race between TET rising and base sample.** In theory, if the Pi processes
  the TET callback before the base line settles, the read could be wrong. In
  practice the base line has been HIGH for the full PRESS_AMID step (>= 1 ms
  at any DIL we use), so it's always settled. If you want belt-and-braces:
  read base lines, wait 100 us, read again, only commit if they agree.

## Pi-side library

Use `gpiozero` (already installed on the Pi after the PEP-668 fix). Backend
is `lgpio` on Pi 4/5. Reference snippet:

```python
from gpiozero import DigitalInputDevice
from signal import pause

base_lines = {
    'A': DigitalInputDevice(5),
    'G': DigitalInputDevice(6),
    'C': DigitalInputDevice(13),
    'T': DigitalInputDevice(19),
}
tet = DigitalInputDevice(26)

sequence = []

def on_tet_rising():
    active = [b for b, line in base_lines.items() if line.value]
    if len(active) == 1:
        sequence.append(active[0])
        print(f"  base #{len(sequence)}: {active[0]}")
    else:
        print(f"  ANOMALY at base #{len(sequence)+1}: active={active}")

tet.when_activated = on_tet_rising
print("listening; ctrl-c to dump")
try:
    pause()
except KeyboardInterrupt:
    print("\nsequence:", "".join(sequence))
```

This is the minimum viable decoder. Add column tracking and DONE-edge handling
once those lines are wired.

## Test plan

1. **Pi-only sanity check** (Uno powered off / disconnected):
   All 10 GPIO inputs should read 0. If anything reads HIGH, divider isn't
   actually pulling that line down -- check the 2 k to GND.

2. **Slow run, known short sequence:**
   ```
   On the Uno (Serial Monitor):
       LOAD ACGT
       DIL 0.05      # ~15 s/base, easy to follow
       RUN
   On the Pi:
       python3 capiti_decoder.py
   Expected: decoder prints "A", "C", "G", "T" as they happen.
   ```

3. **Same sequence, faster:**
   ```
   DIL 0.001
   RUN
   ```
   Should still decode "ACGT" cleanly. If it fails, debounce or sampling
   timing is too generous.

4. **Long random sequence via stream:**
   ```
   On the Mac:
       python3 host/stream_seq.py --seq <50-mer> --dil 0.01
   On the Pi:
       python3 capiti_decoder.py --expected-bases 50
   ```
   Decoder should reconstruct the same sequence the Mac sent. Compare
   character-by-character.

## Files in this repo

- `emusynth.ino` -- Uno firmware (v0.4). Read it for ground truth on cycle
  structure if anything in this spec is ambiguous.
- `WIRING.md` -- physical wiring of everything.
- `host/stream_seq.py` -- Mac-side sequence streamer for long inputs.
- `pi/capiti_interrupt.py` -- already-written Pi -> Uno abort line. Pattern
  to imitate for the new decoder.
