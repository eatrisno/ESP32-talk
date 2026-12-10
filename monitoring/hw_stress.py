#!/usr/bin/env python3
"""Two-node stress: both nodes stream voice at each other, ROUNDS times, 60 s each.

    python3 monitoring/hw_stress.py PORT_A PORT_B LABEL [ROUNDS]

Writes monitoring/bench/LABEL.log and prints one line per round. Stops at the first crash.
"""
import sys, time, os
from hw_bench import Node


def crashed(lines):
    return any("Guru Meditation" in l or "assert failed" in l or "Backtrace" in l for l in lines)


def main():
    pa, pb, label = sys.argv[1], sys.argv[2], sys.argv[3]
    rounds = int(sys.argv[4]) if len(sys.argv) > 4 else 6
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "bench", label + ".log")
    with open(path, "w") as log:
        a, b = Node("A", pa, log), Node("B", pb, log)
        time.sleep(14)
        # Optional set-up commands: PRE_A="rep off" PRE_B="rep on" (several separated by ';').
        for n, pre in ((a, os.environ.get("PRE_A", "")), (b, os.environ.get("PRE_B", ""))):
            for c in filter(None, (x.strip() for x in pre.split(";"))):
                n.cmd(c, wait=1.5)
        for n in (a, b):
            n.cmd("s", wait=2.5)
        for r in range(1, rounds + 1):
            log.write(f"\n===== round {r} =====\n")
            a.cmd("vstat reset"); b.cmd("vstat reset")
            a.cmd("vtest 60", wait=0.2); b.cmd("vtest 60")
            time.sleep(64)
            la = a.cmd("vstat", wait=2); lb = b.cmd("vstat", wait=2)
            with a.lock: bad_a = crashed(a.buf)
            with b.lock: bad_b = crashed(b.buf)
            d = lambda ls: next((l.strip() for l in ls if "delivery" in l), "no answer")
            print(f"round {r}: A {'CRASHED' if bad_a else d(la)} | B {'CRASHED' if bad_b else d(lb)}", flush=True)
            if bad_a or bad_b:
                break
        for n in (a, b):
            n.cmd("s", wait=2.5)
    print(path)


if __name__ == "__main__":
    main()
