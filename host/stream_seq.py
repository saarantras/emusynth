#!/usr/bin/env python3
"""Stream a DNA sequence to the emusynth Uno over USB serial.

Usage:
    python3 stream_seq.py [--port /dev/cu.usbmodemXXXX] [--col 1] [--dil 0.01] \
                         [--seq ACGT...] [--file plasmid.fasta]

Reads a sequence from --seq, --file (raw or FASTA), or stdin if neither given.
Sends it to the Uno using the STREAM protocol, respecting the NEXT-based
backpressure so the Uno's small queue never overflows.
"""
import argparse
import re
import sys
import time
from pathlib import Path

try:
    import serial
    from serial.tools import list_ports
except ImportError:
    print("ERROR: pyserial not installed. Run: pip3 install pyserial", file=sys.stderr)
    sys.exit(1)

UNO_QUEUE_SIZE = 32   # matches STREAM_Q_SIZE in emusynth.ino
SEND_HEADROOM  = 4    # keep this many free slots so we never trigger "queue full"
CHUNK = UNO_QUEUE_SIZE - SEND_HEADROOM


def autodetect_port():
    candidates = [p.device for p in list_ports.comports()
                  if "usbmodem" in p.device or "usbserial" in p.device or "ACM" in p.device]
    if not candidates:
        sys.exit("ERROR: no Arduino-like serial port found. Pass --port explicitly.")
    if len(candidates) > 1:
        print(f"WARNING: multiple ports found, using {candidates[0]}: {candidates}", file=sys.stderr)
    return candidates[0]


def load_sequence(args):
    if args.seq:
        raw = args.seq
    elif args.file:
        raw = Path(args.file).read_text()
        # strip FASTA headers if present
        raw = "\n".join(l for l in raw.splitlines() if not l.startswith(">"))
    else:
        raw = sys.stdin.read()
    seq = re.sub(r"[^ACGTacgt]", "", raw).upper()
    if not seq:
        sys.exit("ERROR: empty sequence after filtering to A/C/G/T.")
    return seq


def readline_until(ser, predicate, timeout=10.0):
    """Read serial lines until predicate(line) is True or timeout. Print each line."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        line = ser.readline().decode(errors="replace").rstrip()
        if not line:
            continue
        print(f"  uno: {line}")
        if predicate(line):
            return line
    raise TimeoutError(f"timeout waiting for line matching predicate")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default=None)
    ap.add_argument("--col", type=int, default=1, choices=[1, 2, 3, 4])
    ap.add_argument("--dil", type=float, default=0.01)
    ap.add_argument("--seq", default=None)
    ap.add_argument("--file", default=None)
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--quiet", action="store_true",
                    help="suppress per-base trace output from the Uno")
    args = ap.parse_args()

    seq = load_sequence(args)
    port = args.port or autodetect_port()
    print(f"port={port}  baud={args.baud}  col={args.col}  dil={args.dil}  len={len(seq)}")

    with serial.Serial(port, args.baud, timeout=0.5) as ser:
        time.sleep(2.0)  # Uno auto-resets on serial open; wait for it
        ser.reset_input_buffer()

        ser.write(f"DIL {args.dil}\n".encode())
        readline_until(ser, lambda l: l.startswith("OK") or l.startswith("ERR"))

        ser.write(f"STREAM {len(seq)} {args.col}\n".encode())
        readline_until(ser, lambda l: l == "READY" or l.startswith("ERR"))

        sent = 0
        acked = 0
        t0 = time.time()
        while acked < len(seq):
            in_flight = sent - acked
            free = (UNO_QUEUE_SIZE - 1) - in_flight - SEND_HEADROOM
            if free > 0 and sent < len(seq):
                n = min(free, CHUNK, len(seq) - sent)
                ser.write((seq[sent:sent+n] + "\n").encode())
                sent += n
            # drain replies
            line = ser.readline().decode(errors="replace").rstrip()
            if not line:
                continue
            if line.startswith("NEXT "):
                acked = int(line.split()[1])
                if not args.quiet and acked % 50 == 0:
                    rate = acked / max(time.time() - t0, 1e-6)
                    print(f"  [{acked}/{len(seq)}]  {rate:.1f} bases/s")
            elif line.startswith("DONE"):
                print(f"  uno: {line}")
                break
            elif line.startswith("CAPITI INTERRUPT"):
                print(f"  uno: {line}")
                sys.exit("aborted by CAPITI")
            elif line.startswith("ERR"):
                sys.exit(f"  uno: {line}")
            elif not args.quiet:
                print(f"  uno: {line}")

        elapsed = time.time() - t0
        print(f"done. {acked} bases in {elapsed:.1f}s ({acked/max(elapsed,1e-6):.1f} bases/s)")


if __name__ == "__main__":
    main()
