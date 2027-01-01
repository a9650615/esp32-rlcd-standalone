#!/usr/bin/env python3
"""The checklist items that need the real board but nobody at it. See README.md.

    board.py plan                      what would run, and what it would write
    board.py flash release|test        write one build (needs --write)
    board.py release [item...]         items for the shipping image, over USB and LAN
    board.py hooks [scenario...]       acceptance.py scenarios on the test build

Names the board explicitly, through the environment, and does nothing without:
    RLCD_BOARD_MAC   RLCD_BOARD_PORT   RLCD_IP
"flash" also needs a verified full backup of this board:
    RLCD_FACTORY_BACKUP   RLCD_FACTORY_BACKUP_MANIFEST
Wi-Fi settings on the board are kept: the NVS partition is never written.
"""
import http.client, os, re, subprocess, sys, tempfile, threading, time
from pathlib import Path

import emulator

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
WORK = HERE / "work"
BUILDS = {"release": REPO / "build-public", "test": WORK / "board-a"}
OTADATA, OTA_0 = 0x10000, 0x320000


def need(name):
    value = os.environ.get(name)
    if not value:
        sys.exit(f"{name} is not set; see board.py --help")
    return value


def esptool(*arguments, after="hard_reset"):
    subprocess.run([sys.executable, "-m", "esptool", "--chip", "esp32s3", "--port", port(),
                    "--after", after, *map(str, arguments)], check=True)


def port():
    """The named port, once it has proved to be the named board. Resets the board."""
    if not port.checked:
        subprocess.run([REPO / "scripts/find-board-port.sh", "--port", need("RLCD_BOARD_PORT")],
                       check=True, stdout=subprocess.DEVNULL)
        port.checked = True
    return os.environ["RLCD_BOARD_PORT"]


port.checked = False


def parts(build):
    rows = [line.split() for line in (build / "flash_args").read_text().splitlines()
            if line.startswith("0x")]
    return [(int(offset, 0), build / name) for offset, name in rows]


def flash(kind):
    build = BUILDS[kind]
    if kind == "release":
        subprocess.run([REPO / "scripts/verify-formal-config.sh", build], check=True)
    subprocess.run([REPO / "scripts/verify-factory-backup.sh", need("RLCD_FACTORY_BACKUP"),
                    "--manifest", need("RLCD_FACTORY_BACKUP_MANIFEST")], check=True)
    esptool("write_flash", "--flash_size", "keep",
            *(x for offset, path in parts(build) for x in (hex(offset), path)), after="no_reset")
    app = build / "layout_carousel.bin"
    with tempfile.TemporaryDirectory() as directory:
        back = Path(directory) / "app.bin"
        esptool("read_flash", hex(0x20000), app.stat().st_size, back)
        if back.read_bytes() != app.read_bytes():
            sys.exit("FAIL the application read back differs from the build")
    print(f"PASS {kind} build written and read back identical ({app.stat().st_size} bytes)")


class Board(emulator.Board):
    """The same interface as the emulated board, over USB-Serial-JTAG and Wi-Fi."""

    def __init__(self, name, build=None, https_port=None, canary=None):
        import serial
        self.serial_module = serial
        self.name, self.dir = name, WORK / "board-runs" / name
        self.dir.mkdir(parents=True, exist_ok=True)
        self.host, self.port = need("RLCD_IP"), 80
        emulator.Board.running.setdefault(name, []).append(self)
        if canary:  # back to the factory slot, with a mark in ota_0 that an erase would remove
            blank, mark = self.dir / "blank.bin", self.dir / "canary.bin"
            blank.write_bytes(b"\xff" * 0x2000)
            mark.write_bytes(canary[1])
            esptool("write_flash", hex(OTADATA), blank, hex(canary[0]), mark, after="no_reset")
        self.cond, self.lines, self.t0 = threading.Condition(), [], time.monotonic()
        self.open = True
        self.console = None
        threading.Thread(target=self._read_port, daemon=True).start()
        self.restart()
        if https_port:
            self.expect("DO-NOT-RELEASE ready", 30)
            self.send(f"host {lan_address()}")

    def _read_port(self):
        buffer = b""
        with open(self.dir / "serial.log", "a") as log:
            while self.open:
                try:
                    if self.console is None:
                        self.console = self.serial_module.Serial(port(), 115200, timeout=0.2)
                    buffer += self.console.read(4096)
                except (OSError, self.serial_module.SerialException):
                    if self.console:
                        self.note(log, "(USB port lost)")
                    self.console = None
                    time.sleep(0.2)
                *whole, buffer = buffer.split(b"\n")
                for line in whole:
                    self.note(log, re.sub(r"\x1b\[[0-9;]*m", "", line.decode("utf-8", "replace")).rstrip())

    def note(self, log, text):
        now = time.monotonic() - self.t0
        log.write(f"{now:8.2f} {text}\n")
        log.flush()
        with self.cond:
            self.lines.append((now, text))
            self.cond.notify_all()

    def restart(self):
        """Reset through USB. This is a reset, not a power cycle."""
        end = time.monotonic() + 10
        while self.console is None and time.monotonic() < end:
            time.sleep(0.1)
        if self.console is None:
            raise AssertionError("the USB port does not open")
        self.console.dtr = False
        self.console.rts = True
        time.sleep(0.2)
        with self.cond:
            self.lines, self.t0 = [], time.monotonic()
        self.console.rts = False

    def send(self, command):
        mark = self.mark()
        self.console.write(command.encode() + b"\n")
        self.expect(f"test: {re.escape(command)}$", 60, mark)
        return mark

    def frame(self, name):
        return None  # the shipping configuration has no way to read the panel back

    def slot_untouched(self, offset, mark):
        return bool(self.find("ota_0 untouched", self.send("slot")))

    def close(self, keep_flash=False):
        self.open = False
        if self.console:
            self.console.close()


def lan_address():
    import socket
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.connect((need("RLCD_IP"), 80))
        return s.getsockname()[0]


# --- the shipping image ---------------------------------------------------------

def usb_stays(board):
    """B1: five minutes without the port going away, and a battery line every 30 s."""
    board.expect("Returned from app_main", 30)
    time.sleep(300)
    lost = [line for _, line in board.lines if "USB port lost" in line]
    battery = sum("battery valid=" in line for _, line in board.lines)
    missing = [w for w in ("flash io: qio", "PSRAM bytes=8388608", "Flash size: 16777216")
               if not board.find(w)]
    assert not lost and battery >= 9 and not missing, (len(lost), battery, missing)
    return f"{battery} battery lines, port never lost"


def _push_and_wait(host):
    app = BUILDS["release"] / "layout_carousel.bin"
    r = subprocess.run(["curl", "-sS", "--max-time", "420", "--keepalive-time", "15", "-o", os.devnull,
                        "-w", "%{http_code} %{time_total}", "--data-binary", f"@{app}",
                        f"http://{host}/ota"], capture_output=True, text=True)
    code, took = r.stdout.split()
    report = subprocess.run(["curl", "-sS", "-m", "10", f"http://{host}/ota"],
                            capture_output=True, text=True).stdout
    replied = time.monotonic()
    while subprocess.run(["curl", "-s", "-m", "2", "-o", os.devnull, f"http://{host}/ota"]).returncode == 0:
        if time.monotonic() - replied > 600:
            break
        time.sleep(2)
    stayed = time.monotonic() - replied
    assert code == "403" and abs(float(took) - 300) <= 5, f"HTTP {code} after {took} s"
    assert "last_push=timed-out" in report and "reply_sent=yes" in report, report
    assert stayed >= 55, f"left the network {stayed:.0f} s after the reply"
    return f"HTTP 403 after {float(took):.1f} s, on the network for {stayed:.0f} s more"


def timeout_awake(board):
    """300 s with the computer attached, so the chip never light-sleeps."""
    board.online(60)
    return _push_and_wait(board.host)


def usb_device():
    tty = Path(os.path.realpath(need("RLCD_BOARD_PORT"))).name
    interface = Path(f"/sys/class/tty/{tty}/device").resolve()
    return interface.parent


def timeout_asleep(board):
    """300 s with light sleep active and the cable still in.

    The lock that keeps the chip awake follows the USB start-of-frame. Suspending
    the port from this end stops those frames; the cable keeps supplying power.
    Whether the board really slept is read from its own log once the port is back:
    without that line this item is NOT passed, and the cable has to come out by hand.
    """
    board.online(60)
    device = usb_device()
    board.close()
    control = device / "power/control"
    (device / "power/autosuspend_delay_ms").write_text("0")
    control.write_text("auto")
    try:
        time.sleep(5)
        state = (device / "power/runtime_status").read_text().strip()
        assert state == "suspended", f"the host did not suspend the port ({state})"
        result = _push_and_wait(board.host)
    finally:
        if control.exists():
            control.write_text("on")
    after = Board.__new__(Board)
    after.name, after.dir, after.host, after.port = board.name, board.dir, board.host, 80
    import serial
    after.serial_module, after.console, after.open = serial, None, True
    after.cond, after.lines, after.t0 = threading.Condition(), [], time.monotonic()
    threading.Thread(target=after._read_port, daemon=True).start()
    try:
        line = after.expect(r"last sleep wakeup cause \d+", 90)[1]
    finally:
        after.close()
    assert not re.search(r"cause 0\b", line), "the board never slept: unplug it for this item"
    return result + "; " + line.split("power: ")[-1]


RELEASE = {f.__name__: f for f in (usb_stays, timeout_awake, timeout_asleep)}


def release(names):
    failed = 0
    for name in names or RELEASE:
        board = Board(name)
        try:
            print(f"PASS {name}: {RELEASE[name](board)}", flush=True)
        except AssertionError as error:
            failed += 1
            print(f"FAIL {name}: {error}", flush=True)
        finally:
            board.close()
    return failed


def main():
    command, *rest = sys.argv[1:] or ["--help"]
    if command == "flash" and rest and rest[0] in BUILDS:
        if "--write" not in rest:
            sys.exit(f"refusing to write {BUILDS[rest[0]]} to the board without --write")
        flash(rest[0])
    elif command == "release":
        sys.exit(release(rest))
    elif command == "hooks":
        os.environ["RLCD_ON_BOARD"] = "1"
        import acceptance
        sys.argv[1:] = rest
        sys.exit(acceptance.main())
    elif command == "plan":
        for kind, build in BUILDS.items():
            print(f"{kind}: " + (", ".join(f"{offset:#x} {path.name} ({path.stat().st_size} bytes)"
                                           for offset, path in parts(build))
                                 if (build / "flash_args").exists() else f"not built ({build})"))
        print("release items: " + " ".join(RELEASE))
        import acceptance
        print("hook scenarios: " + " ".join(n for n in acceptance.SCENARIOS
                                             if n not in acceptance.EMULATOR_ONLY))
    else:
        print(__doc__)


if __name__ == "__main__":
    main()
