"""One emulated board: the real firmware in Espressif's QEMU (ESP32-S3)."""
import base64, http.server, os, re, shutil, socket, ssl, struct, subprocess, threading, time, urllib.error, urllib.request, zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
WORK = HERE / "work"
WIDTH, HEIGHT = 400, 300


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def flash_image(build, out):
    """The four first-flash parts at their real offsets, plus saved Wi-Fi settings."""
    flash = bytearray(b"\xff" * (16 << 20))
    for line in (build / "flash_args").read_text().splitlines():
        if line.startswith("0x"):
            offset, name = line.split()
            data = (build / name).read_bytes()
            flash[int(offset, 0):int(offset, 0) + len(data)] = data
    nvs = (WORK / "nvs.bin").read_bytes()
    flash[0x9000:0x9000 + len(nvs)] = nvs
    out.write_bytes(flash)


def make_nvs(idf):
    (WORK / "nvs.csv").write_text(
        "key,type,encoding,value\nwifi_cfg,namespace,,\n"
        "ssid,data,string,emulated\npass,data,string,emulated-password\n")
    subprocess.run(["python", f"{idf}/components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py",
                    "generate", WORK / "nvs.csv", WORK / "nvs.bin", "0x6000"],
                   check=True, stdout=subprocess.DEVNULL)


class Board:
    running = {}  # scenario name -> boards still to be closed

    def __init__(self, name, build, https_port=None, canary=None):
        self.name, self.dir, self.https_port = name, WORK / "runs" / name, https_port
        self.host = "127.0.0.1"
        Board.running.setdefault(name, []).append(self)
        shutil.rmtree(self.dir, ignore_errors=True)
        self.dir.mkdir(parents=True)
        self.flash = self.dir / "flash.bin"
        flash_image(build, self.flash)
        if canary:
            with open(self.flash, "r+b") as f:
                f.seek(canary[0])
                f.write(canary[1])
        (self.dir / "efuse.bin").write_bytes(
            bytes(39) + b"\x0c" + bytes(1024 - 40))  # chip revision 0.3, as idf.py qemu does
        self.port = free_port()
        self.cond = threading.Condition()
        self._power_on()

    def _power_on(self):
        self.lines, self.t0 = [], time.monotonic()
        nic = f"user,model=open_eth,restrict=on,hostfwd=tcp:127.0.0.1:{self.port}-:80"
        if self.https_port:
            nic += f",guestfwd=tcp:10.0.2.100:443-cmd:socat STDIO TCP:127.0.0.1:{self.https_port}"
        self.process = subprocess.Popen(
            [os.environ["QEMU"], "-M", "esp32s3", "-m", "8M",
             "-drive", f"file={self.flash},if=mtd,format=raw",
             # Flash writes go to a worker thread, and QEMU tells the firmware
             # they are done before they are. With no idle worker the main loop
             # has to start one, which on a busy host took over a second: the
             # rebooted firmware then read the flash as it was before. Keep
             # workers waiting instead.
             "-object", "main-loop,id=main-loop,thread-pool-min=16",
             "-drive", f"file={self.dir / 'efuse.bin'},if=none,format=raw,id=efuse",
             "-global", "driver=nvram.esp32s3.efuse,property=drive,value=efuse",
             "-global", "driver=ssi_psram,property=is_octal,value=true",
             "-nic", nic, "-nographic", "-monitor", "none", "-serial", "stdio"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.reader = threading.Thread(target=self._read, args=(self.process.stdout,), daemon=True)
        self.reader.start()

    def restart(self):
        """Power off without warning, then on again with the same flash."""
        self.process.kill()
        self.process.wait()
        self.reader.join()
        self._power_on()

    def _read(self, stdout):
        with open(self.dir / "serial.log", "a") as log:
            for raw in stdout:
                text = re.sub(r"\x1b\[[0-9;]*m", "", raw.decode("utf-8", "replace")).rstrip()
                now = time.monotonic() - self.t0
                log.write(f"{now:8.2f} {text}\n")
                log.flush()
                with self.cond:
                    self.lines.append((now, text))
                    self.cond.notify_all()

    def now(self):
        return time.monotonic() - self.t0

    def mark(self):
        return len(self.lines)

    def find(self, pattern, since=0):
        return next(((t, l) for t, l in self.lines[since:] if re.search(pattern, l)), None)

    def expect(self, pattern, timeout, since=0):
        end = time.monotonic() + timeout
        with self.cond:
            while not (hit := self.find(pattern, since)):
                left = end - time.monotonic()
                if left <= 0:
                    raise AssertionError(f"no '{pattern}' within {timeout} s")
                self.cond.wait(left)
        return hit

    def send(self, command):
        mark = self.mark()
        self.process.stdin.write(command.encode() + b"\n")
        self.process.stdin.flush()
        self.expect(f"test: {command}$" if command != "frame" else "FRAME end", 60, mark)
        return mark

    def press(self, button):
        self.send(f"tap {button}")

    def sleep(self, seconds):
        """By the board's clock, which falls behind ours when the host is busy."""
        self.send(f"wait {round(seconds * 1000)}")

    def hold(self, button):
        """A long press: held until the firmware says it saw one."""
        mark = self.send(f"{button} 1")
        self.expect(f"{button.upper()}-LONG", 15, mark)
        self.send(f"{button} 0")

    def online(self, timeout=60, since=0):
        """Has an address, and the web server answers."""
        hit = self.expect("sta got ip", timeout, since)
        end = time.monotonic() + 20
        while time.monotonic() < end:
            try:
                urllib.request.urlopen(f"http://{self.host}:{self.port}/ota", timeout=3).close()
                return hit
            except urllib.error.HTTPError:
                return hit  # an older firmware without GET /ota
            except OSError:
                time.sleep(0.2)
        raise AssertionError("the web server does not answer")

    def frame(self, name):
        mark = self.send("frame")
        with self.cond:
            rows = [l for _, l in self.lines[mark:] if re.match(r"FRAME \d", l)]
        raw = b"".join(base64.b64decode(r.split()[2]) for r in rows)
        assert len(raw) == WIDTH * HEIGHT // 8, f"frame of {len(raw)} bytes"
        # The inverse of Display::write_rgb565_area().
        picture = bytearray()
        for y in range(HEIGHT):
            block, local = divmod(HEIGHT - 1 - y, 4)
            picture.append(0)
            for x in range(WIDTH):
                bit = 7 - (local * 2 + (x & 1))
                picture.append(255 if raw[(x >> 1) * (HEIGHT // 4) + block] >> bit & 1 else 0)
        chunk = lambda kind, data: (struct.pack(">I", len(data)) + kind + data +
                                    struct.pack(">I", zlib.crc32(kind + data)))
        path = self.dir / f"{name}.png"
        path.write_bytes(b"\x89PNG\r\n\x1a\n" +
                         chunk(b"IHDR", struct.pack(">IIBBBBB", WIDTH, HEIGHT, 8, 0, 0, 0, 0)) +
                         chunk(b"IDAT", zlib.compress(bytes(picture))) + chunk(b"IEND", b""))
        return path

    def wake(self):
        """Brings a sleeping radio back the way a person does: hold KEY for setup."""
        self.hold("key")

    def slot_untouched(self, offset, mark):
        with open(self.flash, "rb") as f:
            f.seek(offset)
            return f.read(len(mark)) == mark

    def close(self, keep_flash=False):
        self.process.kill()
        self.process.wait()
        if not keep_flash:
            self.flash.unlink(missing_ok=True)
