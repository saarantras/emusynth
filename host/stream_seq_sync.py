#!/usr/bin/env python3
"""Stream a DNA sequence to the emusynth Uno over USB serial.

Sends one base at a time, waiting for the Uno's `NEXT N` reply before sending
the next. Synchronous by design: the Uno's per-base wall-clock (~75 ms from
LCD + serial overhead) dominates, so pipelining buys ~1% at most and risks
desync between the host's expected and the Uno's actual queue depth.

A pipelined version is preserved as `stream_seq_async.py` for reference.

Usage:
    python3 stream_seq.py [--port /dev/cu.usbmodemXXXX] [--col 1] [--dil 0.01] \\
                         [--seq ACGT...] [--file plasmid.fasta]
"""
import argparse
import re
import sys
import time
from pathlib import Path

import serial
from serial.tools import list_ports


def autodetect_port():
    cands = [p.device for p in list_ports.comports()
             if "usbmodem" in p.device or "usbserial" in p.device or "ACM" in p.device]
    if not cands:
        sys.exit("ERROR: no Arduino-like serial port found.")
    return cands[0]


def load_sequence(args):
    if args.seq:
        raw = args.seq
    elif args.file:
        raw = Path(args.file).read_text()
        raw = "\n".join(l for l in raw.splitlines() if not l.startswith(">"))
    else:
        raw = sys.stdin.read()
    return re.sub(r"[^ACGTacgt]", "", raw).upper()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default=None)
    ap.add_argument("--col", type=int, default=1, choices=[1, 2, 3, 4])
    ap.add_argument("--dil", type=float, default=0.01)
    ap.add_argument("--seq", default=None)
    ap.add_argument("--file", default=None)
    ap.add_argument("--baud", type=int, default=115200)
    args = ap.parse_args()

    seq = load_sequence(args)
    port = args.port or autodetect_port()
    print(f"port={port}  baud={args.baud}  col={args.col}  dil={args.dil}  len={len(seq)}")

    with serial.Serial(port, args.baud, timeout=2.0) as ser:
        time.sleep(2.0)
        ser.reset_input_buffer()

        ser.write(f"DIL {args.dil}\n".encode())
        ser.write(f"STREAM {len(seq)} {args.col}\n".encode())

        # drain the OK / READY noise
        ready = False
        deadline = time.time() + 5
        while time.time() < deadline and not ready:
            line = ser.readline().decode(errors="replace").rstrip()
            if not line:
                continue
            print(f"  uno: {line}")
            if line == "READY":
                ready = True
        if not ready:
            sys.exit("never saw READY")

        t0 = time.time()
        for i, b in enumerate(seq, start=1):
            ser.write((b + "\n").encode())
            # drain trace + NEXT
            seen_next = False
            stall_deadline = time.time() + 5
            while not seen_next and time.time() < stall_deadline:
                line = ser.readline().decode(errors="replace").rstrip()
                if not line:
                    continue
                if line.startswith("NEXT "):
                    n = int(line.split()[1])
                    if n != i:
                        print(f"  WARN: expected NEXT {i}, got NEXT {n}")
                    seen_next = True
                elif line.startswith("CAPITI INTERRUPT"):
                    print(f"  uno: {line}")
                    sys.exit("aborted by CAPITI")
                elif line.startswith("ERR"):
                    sys.exit(f"  uno error: {line}")
                # trace lines: ignore (uncomment to debug)
                # else: print(f"  trace: {line}")
            if not seen_next:
                sys.exit(f"STALL: sent base #{i} ({b}) but no NEXT in 5 s")
            if i % 50 == 0:
                rate = i / max(time.time() - t0, 1e-6)
                print(f"  [{i}/{len(seq)}]  {rate:.1f} bases/s")

        # final DONE
        deadline = time.time() + 5
        while time.time() < deadline:
            line = ser.readline().decode(errors="replace").rstrip()
            if line.startswith("DONE"):
                print(f"  uno: {line}")
                break
        elapsed = time.time() - t0
        print(f"OK. {len(seq)} bases in {elapsed:.1f}s ({len(seq)/elapsed:.1f} bases/s)")


if __name__ == "__main__":
    main()
