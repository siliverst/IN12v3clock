"""Set the clock time from the PC (its time is synced by NTP) through ST-LINK (SWIM) with stm8flash.

usage: python3 -I tools/settime.py [--tz Europe/Minsk] [--delay SECONDS]

The firmware (ds3231Init at start) takes the time from EEPROM (EE_SETTIME_ADDR in eeprom.h:
flag 0xA5, seconds, minutes, hours in BCD) and sets the DS3231. The script reads the whole EEPROM,
puts the time there, writes it back (the settings are kept, stm8flash writes 64-byte blocks only)
and stm8flash resets the chip. The time is written for the moment of the reset: the script waits so
that it comes on a whole second. The delay from the start of stm8flash to the reset is measured
on every run and kept in tools/.settime_delay for the next one (first run: about 1 s error).

Requires: stm8flash (https://github.com/vdudouyt/stm8flash; env STM8FLASH or in PATH), ST-LINK V2,
the clock powered. WSL: attach the ST-LINK first: usbipd attach --wsl --busid <id>.
"""
import argparse, datetime, os, re, subprocess, sys, tempfile, time
from zoneinfo import ZoneInfo

PRJ = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DELAY_FILE = os.path.join(PRJ, "tools", ".settime_delay")
STM8FLASH = os.environ.get("STM8FLASH") or "stm8flash"
EE_SIZE = 128

hdr = open(os.path.join(PRJ, "eeprom.h"), encoding="utf-8").read()
defines = dict(re.findall(r"#define\s+(\w+)\s+(\w+)", hdr))
names = re.sub(r"//[^\n]*", "", re.search(r"enum eeprom_adreses\s*\{([^}]*)\}", hdr).group(1))
EE_COUNT = [n.strip() for n in names.split(",")].index("EE_COUNT")
MAGIC_ADDR, SETTIME_ADDR = EE_COUNT, EE_COUNT + 1
MAGIC, FLAG = int(defines["EE_MAGIC"], 0), int(defines["EE_SETTIME_FLAG"], 0)


def stm8flash(action, path):
    cmd = [STM8FLASH, "-c", "stlinkv2", "-p", "stm8s003f3", "-s", "eeprom", action, path]
    r = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    if r.returncode != 0 or "OK" not in r.stderr:
        sys.exit("stm8flash failed (ST-LINK attached? clock powered?):\n" + r.stderr.strip())


def bcd(v):
    return (v // 10) << 4 | v % 10


ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
ap.add_argument("--tz", default="Europe/Minsk", help="time zone (default Europe/Minsk)")
ap.add_argument("--delay", type=float, help="seconds from the start of stm8flash to the reset")
args = ap.parse_args()
tz = ZoneInfo(args.tz)
delay = args.delay
if delay is None:
    try:
        delay = float(open(DELAY_FILE).read())
    except (OSError, ValueError):
        delay = 1.0

with tempfile.TemporaryDirectory() as tmp:
    image = os.path.join(tmp, "eeprom.bin")
    stm8flash("-r", image)
    ee = bytearray(open(image, "rb").read()[:EE_SIZE])
    if len(ee) != EE_SIZE or ee[MAGIC_ADDR] != MAGIC:
        sys.exit("EEPROM layout magic is not 0x%02X: the firmware does not match these sources" % MAGIC)

    # the reset must come on a whole second, at least 0.3 s from now
    now = time.time()
    target = int(now + delay + 0.3) + 1
    t = datetime.datetime.fromtimestamp(target, tz)
    ee[SETTIME_ADDR:SETTIME_ADDR + 4] = bytes([FLAG, bcd(t.second), bcd(t.minute), bcd(t.hour)])
    open(image, "wb").write(ee)
    time.sleep(max(0.0, target - delay - time.time()))

    start = time.time()
    stm8flash("-w", image)
    reset = time.time()            # the reset is the last step of stm8flash, the firmware sets the RTC in a few ms
    error = target - reset         # > 0: the clock is ahead

    measured = reset - start
    open(DELAY_FILE, "w").write("%.3f\n" % measured)

    time.sleep(0.5)
    stm8flash("-r", image)         # the firmware clears the flag when it has set the RTC
    applied = open(image, "rb").read()[SETTIME_ADDR] != FLAG
    # a SWIM read leaves the CPU stalled (the tubes show what is left in the 595): start the firmware
    subprocess.run([STM8FLASH, "-c", "stlinkv2", "-p", "stm8s003f3", "-R"], capture_output=True)

print("set %s (%s), the clock is %s by %.2f s; stm8flash delay %.2f s (saved for the next run)"
      % (t.strftime("%H:%M:%S"), args.tz, "ahead" if error >= 0 else "behind", abs(error), measured))
if not applied:
    sys.exit("the firmware did not take the time (old firmware without EE_SETTIME_ADDR?)")
