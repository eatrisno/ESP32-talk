#!/usr/bin/env python3
"""Two-node hardware bench: the same console tests every time, so firmware builds can be compared.

    python3 monitoring/hw_bench.py PORT_A PORT_B LABEL

Writes monitoring/bench/LABEL.log (everything both consoles printed). Opening the ports resets
the boards, so every run starts from a fresh boot.
"""
import sys, time, threading, os
import serial


class Node:
    def __init__(self, tag, port, log):
        self.tag, self.log, self.buf, self.lock = tag, log, [], threading.Lock()
        s = serial.Serial()
        s.port, s.baudrate, s.timeout = port, 115200, 0.1
        s.dtr = False
        s.rts = False
        s.open()
        self.ser = s
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        part = b""
        while True:
            try:
                data = self.ser.read(4096)
            except Exception:
                return
            if not data:
                continue
            part += data
            *lines, part = part.split(b"\n")
            for raw in lines:
                line = raw.decode("utf-8", "replace").rstrip("\r")
                with self.lock:
                    self.buf.append(line)
                self.log.write(f"[{time.strftime('%H:%M:%S')}] {self.tag}| {line}\n")
                self.log.flush()

    def cmd(self, text, wait=1.5, until=None, timeout=60):
        with self.lock:
            start = len(self.buf)
        self.log.write(f"[{time.strftime('%H:%M:%S')}] {self.tag}> {text}\n")
        self.ser.write((text + "\r\n").encode())
        t0 = time.time()
        if until:
            while time.time() - t0 < timeout:
                with self.lock:
                    if any(until in l for l in self.buf[start:]):
                        break
                time.sleep(0.1)
            time.sleep(0.3)
        else:
            time.sleep(wait)
        with self.lock:
            return self.buf[start:]


def stream(tx, rx, secs, note, log):
    log.write(f"\n===== {note} =====\n")
    rx.cmd("vstat reset")
    tx.cmd(f"vtest {secs}")
    time.sleep(secs + 3)
    rx.cmd("vstat", wait=2)
    rx.cmd("sig", wait=2)


def main():
    pa, pb, label = sys.argv[1], sys.argv[2], sys.argv[3]
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "bench", label + ".log")
    with open(path, "w") as log:
        log.write(f"bench {label} {time.strftime('%Y-%m-%d %H:%M:%S')}  A={pa}  B={pb}\n")
        a, b = Node("A", pa, log), Node("B", pb, log)
        time.sleep(12)  # opening the port resets these boards (the USB bridge pulses EN): let them boot and find each other
        log.write("\n===== status before =====\n")
        for n in (a, b):
            n.cmd("s", wait=2.5)
        log.write("\n===== codec bench =====\n")
        for n in (a, b):
            n.cmd("codecbench", until="codecbench done", timeout=120)
        stream(a, b, 20, "voice A -> B, 20 s", log)
        stream(b, a, 20, "voice B -> A, 20 s", log)
        for loss in (20, 30):
            b.cmd(f"simloss {loss}")
            stream(a, b, 20, f"voice A -> B, 20 s, {loss}% simulated loss at B", log)
        b.cmd("simloss 0")
        log.write("\n===== both ways at once, 60 s =====\n")
        a.cmd("vstat reset"); b.cmd("vstat reset")
        a.cmd("vtest 60", wait=0.2); b.cmd("vtest 60")
        time.sleep(64)
        for n in (a, b):
            n.cmd("vstat", wait=2)
        log.write("\n===== ping and air time =====\n")
        a.cmd("p", wait=3)
        a.cmd("airtime", wait=2)
        log.write("\n===== status after =====\n")
        for n in (a, b):
            n.cmd("s", wait=2.5)
    print(path)


if __name__ == "__main__":
    main()
