"""The compiled firmware in a simulated Arduino Nano with virtual displays.

    sudo apt install libsimavr-dev libelf-dev
    gcc -O2 -I/usr/include/simavr -o nano_sim tests/sim/nano_sim.c -lsimavr -lelf -lm
    pio run && python tests/test_firmware_sim.py ./nano_sim .pio/build/nanoatmega168/firmware.elf atmega168
"""
import subprocess
import sys
import unittest
from pathlib import Path

SIM = ELF = MCU = None
NM = Path.home() / ".platformio/packages/toolchain-atmelavr/bin/avr-nm"
DEGREE = "\x07"                    # custom character
FULL = "\x01\x03\x05"
FOUR = "27,26,25,24"


class Nano:
    def __init__(self, lcds):
        self.p = subprocess.Popen([SIM, ELF, MCU, lcds], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.boot = ""
        while not self.boot.endswith("READY|") and len(self.boot) < 5000:
            self.boot += self.ask("R 200")

    def ask(self, command):
        self.p.stdin.write(command + "\n")
        self.p.stdin.flush()
        while True:                # simavr writes notes of its own to stdout
            line = self.p.stdout.readline()
            if not line or line == "CRASH\n":
                raise AssertionError("the firmware crashed")
            if not line.startswith("Loaded"):
                return line.rstrip("\n")

    def send(self, line, ms=600):
        """Send one line, return everything the board answers within `ms`."""
        self.ask("W " + line)
        return self.ask(f"R {ms}")

    def rows(self, n=0):
        raw = bytes.fromhex(self.ask(f"L {n}")).decode("latin-1")
        return [raw[i:i + 20] for i in range(0, 80, 20)]

    def close(self):
        self.p.kill(); self.p.wait(); self.p.stdin.close(); self.p.stdout.close()


def frame(cpu=423, ram=587, gpu=735, dl=45, ul=12, ramu=9381, ramt=16384, vram=5300, vramt=12288,
          temp=565, gput=480, lspd=1000, pages="0,1,2,3", delay=60000, big=None):
    mask = sum(1 << int(p) for p in pages.split(","))
    return (f"CPU={cpu};RAM={ram};GPU={gpu};DL={dl};UL={ul};RAMU={ramu};RAMT={ramt};VRAM={vram};"
            f"VRAMT={vramt};TEMP={temp};GPUT={gput};LSPD={lspd};PG={mask};PDLY={delay};PGORD={pages}"
            + (f";LCD2004={big}" if big else ""))


def filled(bar):
    return sum(c in FULL for c in bar)


class Firmware(unittest.TestCase):
    def nano(self, lcds="27"):
        nano = Nano(lcds)
        self.addCleanup(nano.close)
        return nano

    def test_starts_with_one_to_four_screens(self):
        for lcds in ("27", "27,26", "27,26,3f", FOUR):
            with self.subTest(lcds):
                nano = self.nano(lcds)
                found = "".join(f"FOUND_LCD=0x{a.upper()}|" for a in lcds.split(","))
                self.assertEqual(nano.boot, f"BOOT|{found}READY|")
                self.assertEqual(nano.rows(0)[1], "   Waiting for PC   ")

    def test_ordinary_values(self):
        nano = self.nano("27,26")
        self.assertEqual(nano.send(frame(pages="0,2")), "OK|")
        cpu, bar, _, _ = nano.rows(0)
        self.assertEqual(cpu, f"CPU  42%      56.5{DEGREE}C")
        self.assertEqual(filled(bar), 8)
        self.assertEqual(nano.rows(1)[0], "RAM  58%     9.1/16G")
        nano.send(frame(pages="1,3"))
        self.assertEqual(nano.rows(0)[0], f"GPU  73% 5/12G  48{DEGREE}C")
        self.assertEqual(nano.rows(1)[0], "DL  45K      UL  12K")

    def test_missing_sensors(self):
        nano = self.nano()
        nano.send(frame(pages="0,1", temp=-1, gput=-1, vram=-1, vramt=-1))
        rows = nano.rows()
        self.assertEqual((rows[0], rows[2]), ("CPU  42%        --.-", "GPU  73%         -- "))

    def test_large_values(self):
        nano = self.nano()
        nano.send(frame(pages="3,2", dl=112000, ul=40000, ramu=70000, ramt=131072))
        speed, bars, memory, _ = nano.rows()
        self.assertEqual(speed, "DL 109M      UL  39M")
        self.assertEqual((filled(bars[:10]), filled(bars[10:])), (8, 3))
        self.assertEqual(memory, "RAM  58%   68.3/128G")

    def test_one_screen_shows_both_pairs(self):
        nano, seen = self.nano(), []
        for _ in range(12):
            nano.send(frame(delay=2500), 1000)
            rows = nano.rows()
            pair = rows[0][:2] + rows[2][:2]
            if not seen or seen[-1] != pair:
                seen.append(pair)
        self.assertEqual(seen[:3], ["CPGP", "RADL", "CPGP"])

    def test_mixed_screens(self):
        nano = self.nano("27,26")
        nano.send(frame(pages="0,1", big="39"))
        self.assertEqual(nano.rows(0)[0], f"CPU  42%      56.5{DEGREE}C")
        self.assertEqual(nano.rows(1)[0][:16], f"GPU  73%    48{DEGREE}C")

    def test_identify(self):
        nano = self.nano("27,26")
        nano.send(frame())
        self.assertEqual(nano.send("IDENT", 2000), "")
        self.assertEqual(nano.rows(1)[1:3], ["     Screen 2       ", "     Addr 0x26      "])
        self.assertEqual(nano.ask("R 2000"), "OK IDENT|")

    def test_garbage_does_no_harm(self):
        nano = self.nano()
        self.assertEqual(nano.send("CPU=1;" + "X" * 400), "ERR|")
        self.assertEqual(nano.send("hello"), "ERR|")
        most = 2147483647
        nano.send(frame(cpu=most, dl=most, ul=-5, ramu=most, ramt=most, vram=most, vramt=most, temp=most))
        self.assertEqual(nano.send(frame()), "OK|")
        self.assertEqual(nano.rows()[0], f"CPU  42%      56.5{DEGREE}C")

    def test_stack_keeps_its_distance_with_four_screens(self):
        nano = self.nano(FOUR)
        for pages in ("0,1,2,3", "3,2,1,0", "1"):
            nano.send(frame(pages=pages, dl=112000, ramt=131072, vram=33000, vramt=49152))
        nano.send("IDENT", 4000)
        symbols = subprocess.run([NM, ELF], capture_output=True, text=True).stdout.splitlines()
        self.assertFalse([s for s in symbols if s.endswith(" malloc")], "the heap is back")
        end = int(next(s.split()[0] for s in symbols if s.endswith(" _end")), 16) & 0xFFFF
        self.assertGreater(int(nano.ask("S")) - end, 80)


if __name__ == "__main__":
    SIM, ELF, MCU = sys.argv[1:4]
    unittest.main(argv=sys.argv[:1] + sys.argv[4:])
