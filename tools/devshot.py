#!/usr/bin/env python3
"""Drive a unidex running the test build (pio run -e dev) and save screenshots.

  ~/.platformio/penv/bin/python tools/devshot.py run tools/walkthroughs/home.txt [--out shots/x] [--compare shots/y]
  ~/.platformio/penv/bin/python tools/devshot.py shot NAME [--out DIR]
  ~/.platformio/penv/bin/python tools/devshot.py press a b B ...   (a/b = short, A/B = long)
  ... run tools/walkthroughs/home.txt --emu     the same, against the browser emulator (emu/build.sh first)

Walkthrough lines: home | welcome | select <app> | pick <game> | waitjob <s> | job | seed <n> | manual <0|1> | frames <n> | play <0/1...> | press <keys...> | hold B <ms> | shot <name> | expect screen=<name> | sleep <ms>
                   | dry|fake|netfail|nocard|nopush|nosave|demo <0|1> | keep|same <setting> | keep pet | pet <look> [<name>] | clock unset | clock today <HH:MM:SS>
                   | # comment
Pause the Mac agent first (it shares the port). Each run ends with the switches off, and puts the clock back
if the run unset it.
"""
import argparse
import atexit
import html
import os
import struct
import sys
import time
import zlib

import queue
import subprocess
import threading

import serial
from serial.tools import list_ports

SCALE = 3


class EmuSerial:
    """The browser emulator (emu/) behind the same few calls pyserial has, through emu/test/bridge.cjs."""

    def __init__(self):
        here = os.path.dirname(os.path.abspath(__file__))
        self.p = subprocess.Popen(["node", os.path.join(here, "..", "emu", "test", "bridge.cjs")],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        atexit.register(self.close)
        self.q = queue.Queue()
        threading.Thread(target=lambda: [self.q.put(l) for l in self.p.stdout], daemon=True).start()
        self.timeout = 0.2

    def write(self, b):
        self.p.stdin.write(b)
        self.p.stdin.flush()

    def readline(self):
        try:
            return self.q.get(timeout=self.timeout)
        except queue.Empty:
            return b""

    def reset_input_buffer(self):
        while not self.q.empty():
            self.q.get_nowait()

    def close(self):
        self.p.kill()


def find_port():
    for p in list_ports.comports():
        if p.vid == 0x303A:
            return p.device
    sys.exit("No unidex found on USB.")


class Device:
    def __init__(self, port):
        if port == "emu":
            self.s = EmuSerial()
            time.sleep(1.5)  # the emulator starts up
            self.s.reset_input_buffer()
            self.log = []
            return
        self.s = serial.Serial()
        self.s.port, self.s.baudrate, self.s.timeout = port, 115200, 0.2
        self.s.rts = False  # leave DTR alone: pyserial sets DTR before RTS, and DTR low with RTS high resets the chip
        self.s.open()
        time.sleep(0.3)
        self.s.reset_input_buffer()
        self.log = []  # anything that isn't a reply (boot messages, crash reports)

    def cmd(self, line, timeout=60):
        """Sends a line; returns all reply lines up to and including the OK/ERR line."""
        self.s.write((line + "\n").encode())
        out, end = [], time.time() + timeout
        while time.time() < end:
            l = self.s.readline().decode("ascii", "replace").strip()
            if not l:
                continue
            out.append(l)
            if l.startswith("OK X") or l.startswith("ERR"):  # "ERR busy": in the middle of an animation
                return out
            if not l.startswith(("XS ", "XD ")):
                self.log.append(l)
        raise TimeoutError(f"no reply to {line!r}")

    def reply(self, line, prefix, timeout=5):
        """Sends a line that isn't an X command; returns the reply line starting with prefix."""
        if line:  # (an empty line: just wait for the reply to something already sent)
            self.s.write((line + "\n").encode())
        end = time.time() + timeout
        while time.time() < end:
            l = self.s.readline().decode("ascii", "replace").strip()
            if l.startswith(prefix) or l == "ERR":
                return l
        raise TimeoutError(f"no reply to {line!r}")

    def state(self):
        r = self.cmd("X STATE")[-1]
        if r == "ERR busy":  # (only from older test builds: X STATE is answered during animations)
            time.sleep(0.5)
            return self.state()
        if not r.startswith("OK X STATE"):
            raise RuntimeError(f"not a test build? {r!r}")
        kv = dict(p.split("=", 1) for p in r.split()[3:])
        kv["screen"] = bytes.fromhex(kv["screen"]).decode()
        kv["sel"] = bytes.fromhex(kv["sel"]).decode()
        kv["detail"] = bytes.fromhex(kv.get("detail", "")).decode()
        return kv

    def press(self, key):
        end = time.time() + 90
        while True:
            r = self.cmd(f"X BTN {key}")[-1]
            if r != "ERR busy" or time.time() > end:
                break
            time.sleep(0.5)  # it's playing an animation: press when it's done
        r = r.split()
        return r[3], int(r[4])  # refresh kind, ms

    def hold_b(self, ms):
        r = self.cmd(f"X HOLD B {ms}", timeout=ms / 1000 + 90)[-1].split()
        return r[3], int(r[4])

    def shot(self):
        lines = self.cmd("X SHOT")
        head = next(l for l in lines if l.startswith("XS "))
        rows = [l[3:] for l in lines if l.startswith("XD ")]
        data = bytes.fromhex("".join(rows))
        crc = int(lines[-1].split()[-1])
        if len(data) != 5000 or zlib.crc32(data) != crc:
            raise RuntimeError("screenshot damaged in transfer")
        _, _, _, kind, ms, name = head.split()
        return data, {"kind": kind, "ms": int(ms), "screen": bytes.fromhex(name).decode()}


def pixel(data, x, y):
    return data[(y * 200 + x) >> 3] >> (7 - (x & 7)) & 1


def write_png(path, data):
    raw = bytearray()
    for y in range(200 * SCALE):
        raw.append(0)
        for x in range(200 * SCALE):
            raw.append(0 if pixel(data, x // SCALE, y // SCALE) else 255)
    def chunk(t, b):
        return struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 200 * SCALE, 200 * SCALE, 8, 0, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b""))


def margin_ink(data):
    return sum(pixel(data, x, y) for y in range(200) for x in range(200) if x < 2 or y < 2 or x > 197 or y > 197)


class Run:
    def __init__(self, dev, out, compare):
        self.dev, self.out, self.compare = dev, out, compare
        self.tiles, self.problems, self.clock_touched, self.last = [], [], False, ("-", 0)
        self.kept = {}  # saved settings to put back at the end (keep <key>)
        self.same = set()  # of those, the ones that must not have changed (same <key>)
        os.makedirs(out, exist_ok=True)

    def shot(self, name):
        data, meta = self.dev.shot()
        write_png(os.path.join(self.out, name + ".png"), data)
        open(os.path.join(self.out, name + ".bin"), "wb").write(data)
        notes = []
        ink = margin_ink(data)
        if ink and meta["screen"] != "Badge":
            notes.append(f"{ink} px in the 2 px margin")
        if self.compare:
            old = os.path.join(self.compare, name + ".bin")
            if os.path.exists(old):
                prev = open(old, "rb").read()
                diff = sum(bin(a ^ b).count("1") for a, b in zip(prev, data))
                notes.append(f"{diff} px differ from before" if diff else "same as before")
        kind, ms = self.last
        self.tiles.append((name, meta["screen"], kind, ms, notes))
        print(f"  shot {name:28} {meta['screen']:10} last press: {kind} {ms} ms  {'; '.join(notes)}")

    def home(self):
        for _ in range(6):
            if self.dev.state()["screen"] == "Home":
                return
            self.last = self.dev.press("A")
        self.problems.append("couldn't get back to Home")

    def job(self):
        """(busy, step, gen, result, note id) from N JOB."""
        self.dev.s.write(b"N JOB\n")
        end = time.time() + 5
        while time.time() < end:
            l = self.dev.s.readline().decode("ascii", "replace").strip()
            if l.startswith("OK N JOB"):
                p = l.split(" ")
                return p[3], p[4], p[5], bytes.fromhex(p[6]).decode(), bytes.fromhex(p[7]).decode() if len(p) > 7 else ""
        raise TimeoutError("no reply to N JOB")

    def note_ids(self):
        """The ids of the notes on the card (N LIST), newest first."""
        self.dev.s.write(b"N LIST\n")
        ids = []
        while not (r := self.dev.reply("", ("NF ", "OK N LIST"))).startswith("OK"):
            ids.append(r.split()[1])
        return ids

    def select(self, name):
        """Home, then A until `name` is highlighted."""
        self.home()
        for _ in range(10):
            if self.dev.state()["sel"] == name:
                return
            self.last = self.dev.press("a")
        self.problems.append(f"couldn't find {name} on the home screen")

    def pick(self, name):
        """In the Games list: A until `name` is highlighted."""
        for _ in range(8):
            if self.dev.state()["detail"] == "list:" + name:
                return
            self.last = self.dev.press("a")
        self.problems.append(f"couldn't highlight {name} in the Games list")

    def step(self, line):
        w = line.split()
        if not w or w[0].startswith("#"):
            return
        if w[0] == "home":
            self.home()
        elif w[0] == "select":
            self.select(" ".join(w[1:]))
        elif w[0] == "pick":
            self.pick(" ".join(w[1:]))
        elif w[0] == "press":
            for k in w[1:]:
                self.last = self.dev.press(k)
        elif w[0] == "hold" and w[1] == "B":
            self.last = self.dev.hold_b(int(w[2]))
        elif w[0] == "shotduring":  # shotduring <ms> <name> <X command>: a shot <ms> into a press that blocks the
            # loop while it lasts (recording, playing), which answers X SHOT meanwhile
            self.dev.s.write((" ".join(w[3:]) + "\n").encode())
            time.sleep(int(w[1]) / 1000)
            self.shot(w[2])
            self.dev.reply("", "OK X BTN", timeout=200)
        elif w[0] == "shot":
            self.shot(w[1])
        elif w[0] == "expect":
            k, v = " ".join(w[1:]).split("=", 1)
            got = self.dev.state().get(k)
            if got != v:
                self.problems.append(f"expected {k}={v}, got {got} (before shot {len(self.tiles)})")
        elif w[0] == "waitjob":  # until the Notes background job is idle (or the seconds run out)
            end = time.time() + int(w[1])
            while time.time() < end:
                r = self.job()
                if r[0] == "0":
                    break
                time.sleep(1)
            else:
                self.problems.append("the Notes job didn't finish in time")
        elif w[0] == "job":  # print the job state (step, result)
            print("  job:", self.job())
        elif w[0] == "seed":  # games: a fixed random seed, so a round plays the same every time
            self.dev.cmd(f"X SEED {w[1]}")
        elif w[0] == "manual":  # games: move on only with "frames" (1), or with time again (0)
            self.dev.cmd(f"X MANUAL {w[1]}")
        elif w[0] == "frames":  # games: run n frames at once
            self.dev.cmd(f"X FRAMES {w[1]}", timeout=120)
        elif w[0] == "play":  # games: run a frame per 0/1, with B up/down
            self.dev.cmd(f"X PLAY {w[1]}", timeout=120)
        elif w[0] == "sleep":
            time.sleep(int(w[1]) / 1000)
        elif w[0] == "x":  # x <command>: a test-build command (X AGENTREPLY ...); a problem if it isn't OK
            r = self.dev.cmd("X " + " ".join(w[1:]), timeout=120)[-1]
            if not r.startswith("OK X"):
                self.problems.append(f"X {w[1]}: {r} (before shot {len(self.tiles)})")
        elif w[0] == "welcome":  # the first-start screens (X WELCOME)
            self.dev.cmd("X WELCOME")
        elif w[0] in ("dry", "fake", "netfail", "nocard", "nopush", "nosave", "demo"):
            self.dev.cmd(f"X {w[0].upper()} {w[1]}")
        elif w[0] == "notes" and w[1] == "mark":  # remember which notes are on the card now (for "sweeponly new")
            self.marked = set(self.note_ids())
        elif w[0] == "notes" and w[1] == "removenew":  # "notes removenew <n>": exactly n notes made since "notes
            # mark" (a problem if not), and they're removed (never a note this run didn't make)
            new = [i for i in self.note_ids() if i not in self.marked]
            if len(new) != int(w[2]):
                self.problems.append(f"expected {w[2]} new notes, found {len(new)}")
            for i in new:
                for ext in (".md", ".gh", ".wav"):
                    self.dev.cmd(f"X RMFILE /notes/{i}{ext}")
        elif w[0] == "sweeponly":  # fake syncs touch only these notes; "new" = the ones made since "notes mark"
            prefix = w[1] if len(w) > 1 else ""
            if prefix == "new":
                new = [i for i in self.note_ids() if i not in self.marked]
                if len(new) != 1:
                    self.problems.append(f"expected one new note, found {len(new)}")
                prefix = new[0] if len(new) == 1 else "none"  # never a note this run didn't make
            self.dev.cmd(f"X SWEEPONLY {prefix}".strip())
            self.swept = True
        elif w[0] == "autosync":  # Notes tries sending by itself every n seconds (0 = the usual 10 min)
            self.dev.cmd(f"X AUTOSYNC {w[1]}")
            self.swept = True
        elif w[0] == "keep" and w[1] == "pet":  # the Pet's look and name, put back at the end (P GET / P SET)
            if "pet" not in self.kept:
                self.kept["pet"] = self.dev.reply("P GET", "OK P ").split()[2:]
        elif w[0] == "pet":  # pet <look hex> [<name hex>]: a known Pet to start from (keep pet first)
            self.dev.reply("P SET " + " ".join(w[1:]), "OK P SET")
        elif w[0] in ("keep", "same"):  # put this saved setting back as it was when the run ends; "same" also
            # says it must end as it started (a PROBLEM if not: the presses went somewhere else)
            if w[1] not in self.kept:
                self.kept[w[1]] = self.dev.cmd(f"X KEY {w[1]}")[-1].split()[-1]
            if w[0] == "same":
                self.same.add(w[1])
        elif w[0] == "clock" and w[1] == "unset":
            self.dev.cmd("X CLOCK UNSET")
            self.clock_touched = True
        elif w[0] == "clock" and w[1] == "today":  # the clock to HH:MM:SS today, London time (a reminder falling due)
            import datetime, zoneinfo
            zone = zoneinfo.ZoneInfo("Europe/London")
            h, m, sec = (int(x) for x in w[2].split(":"))
            at = datetime.datetime.combine(datetime.datetime.now(zone).date(), datetime.time(h, m, sec), zone)
            self.dev.reply(f"T {int(at.timestamp())}", "OK T")
            self.clock_touched = True
        else:
            raise ValueError(f"unknown step: {line}")

    def finish(self):
        for key, value in self.kept.items():
            if key == "pet":
                self.dev.reply("P SET " + " ".join(value), "OK P SET")
            else:
                if key in self.same:
                    now = self.dev.cmd(f"X KEY {key}")[-1].split()[-1]
                    if now != value:
                        self.problems.append(f"{key} went from {value} to {now}: put back (restart to use it)")
                self.dev.cmd(f"X KEY {key} {value}")
        self.dev.cmd("X SEED 0")
        self.dev.cmd("X MANUAL 0")
        for sw in ("DRY", "FAKE", "NETFAIL", "NOCARD", "NOPUSH", "NOSAVE", "DEMO"):
            self.dev.cmd(f"X {sw} 0")
        if getattr(self, "swept", False):
            self.dev.cmd("X SWEEPONLY")
            self.dev.cmd("X AUTOSYNC 0")
        if self.clock_touched:
            self.dev.s.write(f"T {int(time.time())}\n".encode())
            time.sleep(0.3)
        rows = "".join(
            f'<figure><img src="{html.escape(n)}.png" width="300"><figcaption><b>{html.escape(n)}</b><br>'
            f'{html.escape(s)} · {k} {ms} ms<br>{html.escape("; ".join(notes))}</figcaption></figure>'
            for n, s, k, ms, notes in self.tiles)
        page = ("<!doctype html><meta charset=utf-8><title>unidex shots</title><style>body{font:13px system-ui;"
                "margin:16px;background:#eee}figure{display:inline-block;margin:8px;vertical-align:top}"
                "img{border:1px solid #999;image-rendering:pixelated}</style>" + rows)
        open(os.path.join(self.out, "index.html"), "w").write(page)
        if self.dev.log:
            open(os.path.join(self.out, "device.log"), "w").write("\n".join(self.dev.log) + "\n")
            self.problems.append(f"{len(self.dev.log)} unexpected lines from the device (device.log)")
        for p in self.problems:
            print("PROBLEM:", p)
        print(f"{len(self.tiles)} shots in {self.out}/index.html")
        return not self.problems


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("what", choices=["run", "shot", "press"])
    ap.add_argument("args", nargs="*")
    ap.add_argument("--out", default="shots/latest")
    ap.add_argument("--compare")
    ap.add_argument("--port")
    ap.add_argument("--emu", action="store_true", help="run against the browser emulator (emu/build.sh first)")
    a = ap.parse_args()
    dev = Device("emu" if a.emu else a.port or find_port())
    run = Run(dev, a.out, a.compare)
    try:
        if a.what == "run":
            for line in open(a.args[0]):
                run.step(line.strip())
        elif a.what == "shot":
            run.shot(a.args[0] if a.args else "shot")
        else:
            for k in a.args:
                print(k, dev.press(k))
    except Exception:
        if dev.log:
            print("device said:\n  " + "\n  ".join(dev.log[-30:]))
        raise
    finally:
        ok = run.finish() if a.what != "press" else True
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
