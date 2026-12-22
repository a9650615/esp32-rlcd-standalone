#!/usr/bin/env python3
"""Runs the release checklist items an emulator can answer. See README.md.

    acceptance.py                 every scenario, in parallel
    acceptance.py timeout accept  just these
"""
import concurrent.futures, hashlib, http.server, json, os, socket, ssl, subprocess, sys, threading, time, urllib.request
from emulator import WORK, Board, make_nvs

ON_BOARD = "RLCD_ON_BOARD" in os.environ  # set by board.py: the same scenarios on the real thing
if ON_BOARD:
    from board import Board

PREFIX = "board-" if ON_BOARD else ""
RUNNING = WORK / os.environ.get("RLCD_RUNNING", PREFIX + "a")   # what the board boots: version.txt
GOOD, BROKEN = WORK / (PREFIX + "b"), WORK / (PREFIX + "c")     # 0.2.2, and 0.2.2 that never gets online
OTA_0, SLOT = 0x320000, 0x300000
CANARY = b"\x5a" * 4096                               # at the start of ota_0: gone if it is erased
EXIT = r"update offer from .* after \d+ ms"            # logged on every way out of the prompt
SCENARIOS = {}
# These cut the power, which nothing here can do to the real board.
EMULATOR_ONLY = {"power_lost_while_unproven"}
BOARD_ONLY = {"github_real"}


def scenario(f):
    SCENARIOS[f.__name__] = f
    return f


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def boot(name, https_port=None):
    board = Board(name, RUNNING, https_port, canary=(OTA_0, CANARY))
    board.online()
    board.expect("Returned from app_main", 20)
    return board


def untouched(board):
    return board.slot_untouched(OTA_0, CANARY)


class Push:
    """POST /ota on its own socket, so that the sender's behaviour is ours to choose."""

    def __init__(self, board, body, declared=None):
        self.board, self.reply, self.took = board, b"", None
        self.answered = threading.Event()
        self.socket = socket.create_connection((board.host, board.port))
        self.start = time.monotonic()
        head = f"POST /ota HTTP/1.1\r\nHost: board\r\nContent-Length: {declared or len(body)}\r\n\r\n"
        self.mark = board.mark()
        self.thread = threading.Thread(target=self._run, args=(head.encode() + body,), daemon=True)
        self.thread.start()

    def _run(self, data):
        def send():
            try:
                self.socket.sendall(data)
            except OSError:
                pass
        threading.Thread(target=send, daemon=True).start()
        try:
            while chunk := self.socket.recv(4096):
                self.took = self.took or time.monotonic() - self.start
                self.reply += chunk
                self.answered.set()
        except OSError:
            pass

    def prompt(self):
        self.board.expect("waiting for the board", 15, self.mark)
        self.board.sleep(4)  # the UI looks at new state once a second, then paints for ~0.5 s

    def result(self, timeout, linger=False):
        """The HTTP status. Then hangs up, as curl does, unless told to linger."""
        check(self.answered.wait(timeout), f"no reply within {time.monotonic() - self.start:.0f} s")
        if not linger:
            self.leave()
        return int(self.reply.split()[1])

    def leave(self):
        try:
            self.socket.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.socket.close()


def status(board):
    r = subprocess.run(["curl", "-sS", "-m", "60", f"http://{board.host}:{board.port}/ota"],
                       capture_output=True, text=True)
    check(r.returncode == 0, f"GET /ota: {r.stderr}")
    return dict(line.split("=", 1) for line in r.stdout.split() if "=" in line)


def image(build):
    return (build / "layout_carousel.bin").read_bytes()


# --- LAN push -----------------------------------------------------------------

@scenario
def boots(out):
    """Cold boot, five pages, ten power cycles."""
    board = boot("boots")
    for want in ("PSRAM bytes=8388608", "Flash size: 16777216", "display=ready", "registry=ready"):
        check(board.find(want), f"missing '{want}'")
    pages = set()
    for _ in range(5):
        mark = board.mark()
        board.press("boot")
        page = board.expect(r"transition .*page=(\S+)", 5, mark)[1].split("page=")[1].split()[0]
        pages.add(page)
        time.sleep(1)
        board.frame(page.replace("/", "-"))
    check(len(pages) == 5, f"pages {pages}")
    cycles = []
    for _ in range(10):
        board.restart()
        cycles.append(board.online(30, 0)[0])
        check(not board.find("Guru Meditation|abort\\(|previous boot ended in PANIC"), "crash")
    out.update(pages=len(pages), power_cycles=len(cycles), slowest_online_s=round(max(cycles), 1))
    return board


@scenario
def timeout(out):
    """Nobody answers; the pusher stays. A BOOT after the deadline changes nothing."""
    board = boot("timeout")
    push = Push(board, image(GOOD))
    push.prompt()
    board.frame("prompt")
    code = push.result(420, linger=True)
    replied = board.now()
    time.sleep(1)  # hanging up in the same instant is reply_recorded's business
    push.leave()
    out.update(http=code, reply_s=round(push.took, 1))
    out["ota"] = status(board)
    out["early_radio_off"] = bool(board.find("qemu: radio off", push.mark))
    board.press("boot")
    radio_off = board.expect("qemu: radio off", 400, push.mark)[0]
    out["radio_off_after_reply_s"] = round(radio_off - replied, 1)
    out["slot_untouched"] = untouched(board)
    mark = board.mark()
    board.press("key")
    time.sleep(10)
    out["short_key_wakes_radio"] = bool(board.find("qemu: radio on", mark))
    board.wake()
    board.expect("qemu: radio on", 10, mark)
    board.online(60, mark)
    out["long_key_wakes_radio"] = True
    check(code == 403 and abs(push.took - 300) <= 5, "expected 403 at 300 s")
    check(out["ota"]["last_push"] == "timed-out" and out["ota"]["reply_sent"] == "yes", "GET /ota")
    check(out["radio_off_after_reply_s"] >= 55 and out["slot_untouched"], "link or slot")
    return board


@scenario
def pusher_leaves(out):
    board = boot("pusher_leaves")
    push = Push(board, image(GOOD)[:65536], declared=len(image(GOOD)))
    push.prompt()
    mark, left = board.mark(), board.now()
    push.leave()
    out["noticed_s"] = round(board.expect(EXIT, 10, mark)[0] - left, 2)
    out["ota"] = status(board)["last_push"]
    check(out["ota"] == "peer-closed" and out["noticed_s"] < 2 and untouched(board), "release")
    return board


@scenario
def too_long(out):
    """A valid header, 4 KB declared, 6 KB sent. Refused when BOOT says yes."""
    board = boot("too_long")
    push = Push(board, image(GOOD)[:6144], declared=4096)
    push.prompt()
    board.press("boot")
    out["http"] = push.result(20)
    out["still_serving"] = bool(status(board))
    check(out["http"] == 400 and untouched(board), "refusal")
    return board


@scenario
def stalls(out):
    """The sender stops before the firmware header is complete."""
    board = boot("stalls")
    push = Push(board, image(GOOD)[:100], declared=1 << 20)
    out.update(http=push.result(90), reply_s=round(push.took, 1))
    check(out["http"] == 408 and out["reply_s"] < 75, "refusal")
    return board


@scenario
def key_rejects(out):
    board = boot("key_rejects")
    push = Push(board, image(GOOD))
    push.prompt()
    board.press("key")
    out.update(http=push.result(10), ota=status(board)["last_push"])
    check(out["http"] == 403 and out["ota"] == "rejected" and untouched(board), "refusal")
    return board


@scenario
def reply_recorded(out):
    """GET /ota must say the reply went out when the sender did receive it."""
    board = boot("reply_recorded")
    for wait, key in ((1, "wrong_of_8_hangup_1s_later"), (0, "wrong_of_8_hangup_at_once")):
        out[key] = 0
        for _ in range(8):
            push = Push(board, image(GOOD)[:65536], declared=len(image(GOOD)))
            push.prompt()
            board.press("key")
            check(push.result(10, linger=True) == 403, "refusal")
            time.sleep(wait)
            push.leave()
            out[key] += status(board)["reply_sent"] != "yes"
    check(not any(out.values()), "a delivered 403 is recorded as not sent")
    return board


@scenario
def refused_pusher_lingers(out):
    """How long a refused sender that never hangs up keeps the web server busy."""
    board = boot("refused_pusher_lingers")
    push = Push(board, image(GOOD)[:65536], declared=len(image(GOOD)))
    push.prompt()
    board.press("key")
    check(push.result(10, linger=True) == 403, "refusal")
    start = time.monotonic()
    urllib.request.urlopen(f"http://{board.host}:{board.port}/ota", timeout=60).close()
    out["busy_s"] = round(time.monotonic() - start, 1)
    check(out["busy_s"] < 25, "web server stuck")
    return board


@scenario
def boot_accepts(out):
    """BOOT installs; the new image proves itself and survives a power cycle."""
    board = boot("boot_accepts")
    push = Push(board, image(GOOD))
    push.prompt()
    mark = board.mark()
    board.press("boot")
    out["http"] = push.result(300)
    board.expect("App version: +0.2.2", 60, mark)
    board.expect("pending_verify=1", 60, mark)
    board.expect("reachable=1", 90, mark)
    time.sleep(3)
    board.restart()
    board.expect(r"slot=ota_0 readable=1 pending_verify=0", 60)
    out["after_power_cycle"] = "ota_0, valid"
    check(out["http"] == 200, "reply")
    return board


@scenario
def early_boot(out):
    """BOOT begun before the prompt is not consent; a new press is."""
    board = boot("early_boot")
    tried = 0
    for lead in (0.0, 0.2, 0.4, 0.6, 0.8):        # press and let go, then push
        board.press("boot")
        board.sleep(lead)
        tried += _early(board, lambda: None)
    for hold in (0.3, 0.8, 1.2):                  # still held when the prompt comes up
        board.send("boot 1")
        board.sleep(0.2)
        tried += _early(board, lambda: (board.sleep(hold), board.send("boot 0")))
    out["early_presses_ignored"] = tried
    push = Push(board, image(GOOD))
    push.prompt()
    board.press("boot")
    out["fresh_press_http"] = push.result(300)
    check(out["fresh_press_http"] == 200, "a fresh press must install")
    return board


def _early(board, during):
    push = Push(board, image(GOOD))
    during()
    push.prompt()
    check(not board.find("accept-update", push.mark), "an early BOOT was taken as consent")
    check(push.took is None and untouched(board), "an early BOOT ended the wait")
    board.press("key")
    check(push.result(10) == 403, "KEY")
    return 1


@scenario
def link_lost(out):
    board = boot("link_lost")
    push = Push(board, image(GOOD))
    push.prompt()
    mark, lost = board.mark(), board.now()
    board.send("link 0")
    out["noticed_s"] = round(board.expect(EXIT, 30, mark)[0] - lost, 1)
    time.sleep(20)
    board.frame("after")
    mark = board.mark()
    board.send("link 1")
    board.wake()
    board.online(60, mark)
    time.sleep(1)
    out["ota"] = status(board)["last_push"]
    check(out["ota"] == "link-lost" and untouched(board), "outcome")
    return board


# --- rollback -----------------------------------------------------------------

def _install(board, build):
    push = Push(board, image(build))
    push.prompt()
    mark = board.mark()
    board.press("boot")
    check(push.result(300) == 200, "install")
    board.expect("App version: +0.2.2", 60, mark)
    return mark


@scenario
def broken_image(out):
    """It draws but never gets online: the board must go back by itself."""
    board = boot("broken_image")
    mark = _install(board, BROKEN)
    t = board.expect("pending_verify=1", 60, mark)[0]
    back = board.expect("App version: +0.2.1", 180, mark)[0]
    mark = board.mark() - 1
    board.online(60, mark)
    board.expect("a previous update was rejected", 30, mark)
    time.sleep(6)
    board.frame("rolled-back")
    out.update(rolled_back_after_s=round(back - t, 1), serving=status(board)["last_push"])
    return board


@scenario
def power_lost_while_unproven(out):
    board = boot("power_lost_while_unproven")
    mark = _install(board, GOOD)
    board.expect("pending_verify=1", 60, mark)
    board.restart()
    board.expect("App version: +0.2.1", 30)
    board.expect("a previous update was rejected", 30)
    board.online(30, 0)
    out["back_on"] = "0.2.1"
    return board


# --- GitHub release -----------------------------------------------------------

class GitHub:
    """api.github.com, github.com and the asset CDN, on one TLS port."""

    def __init__(self, version="0.2.2", digest=None, serve=None):
        data = image(GOOD)
        body = serve if serve is not None else data
        repo = "a9650615/esp32-rlcd-standalone"
        name = f"layout_carousel-{version}.bin"
        release = {"tag_name": f"v{version}", "draft": False, "prerelease": False, "body": "",
                   "assets": [{"name": name, "size": len(data),
                               "digest": "sha256:" + (digest or hashlib.sha256(data).hexdigest()),
                               "browser_download_url":
                               f"https://github.com/{repo}/releases/download/v{version}/{name}"}]}
        self.requests = requests = []

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                host = self.headers.get("Host", "")
                requests.append(host + self.path)
                if host == "api.github.com" and self.path == f"/repos/{repo}/releases/latest":
                    payload = json.dumps(release).encode()
                    self.answer(200, payload, len(payload))
                elif host == "github.com" and self.path.endswith(name):
                    self.send_response(302)
                    self.send_header("Location", "https://release-assets.githubusercontent.com/" + name)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                elif host == "release-assets.githubusercontent.com":
                    self.answer(200, body, len(data))
                    self.close_connection = True
                else:
                    self.answer(404, b"", 0)

            def answer(self, code, payload, declared):
                self.send_response(code)
                self.send_header("Content-Length", str(declared))
                self.end_headers()
                self.wfile.write(payload)

            def log_message(self, *_):
                pass

        self.server = http.server.ThreadingHTTPServer(
            ("0.0.0.0", 8443) if ON_BOARD else ("127.0.0.1", 0), Handler)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(WORK / "server.pem", WORK / "server.key")
        self.server.socket = context.wrap_socket(self.server.socket, server_side=True,
                                                 do_handshake_on_connect=False)
        self.server.handle_error = lambda *_: None  # the weather and market hosts are refused: not in the certificate
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def downloads(self):
        return sum("githubusercontent" in r for r in self.requests)


def _check(name, github):
    """Opens the settings menu, moves to the update row and presses BOOT once."""
    board = boot(name, github and github.port)
    board.hold("boot")
    board.sleep(1.5)
    for _ in range(4):
        board.press("key")
        board.sleep(1.2)
    mark = board.mark()
    board.press("boot")
    board.expect("update check: ok=", 60, mark)
    board.sleep(3)
    board.frame("offer")
    return board


@scenario
def github_installs(out):
    github = GitHub()
    board = _check("github_installs", github)
    time.sleep(5)
    check(github.downloads() == 0 and untouched(board), "one press must only check")
    mark = board.mark()
    board.press("boot")
    board.expect("SHA-256 verified", 300, mark)
    board.expect("App version: +0.2.2", 60, mark)
    board.expect("pending_verify=1", 60, mark)
    board.expect("reachable=1", 90, mark)
    out.update(downloads=github.downloads(), running="0.2.2")
    return board


def _refuses(name, github, pattern, out):
    board = _check(name, github)
    mark = board.mark()
    board.press("boot")
    out["reason"] = board.expect(pattern, 300, mark)[1].split("ota_pull: ")[-1]
    time.sleep(3)
    board.restart()
    board.expect("App version: +0.2.1", 30)
    board.expect("slot=factory", 30)
    out["next_boot"] = "0.2.1 factory"
    return board


@scenario
def github_wrong_digest(out):
    return _refuses("github_wrong_digest", GitHub(digest="0" * 64), "SHA-256 mismatch", out)


@scenario
def github_truncated(out):
    return _refuses("github_truncated", GitHub(serve=image(GOOD)[:700000]),
                    "truncated|broke off", out)


@scenario
def github_older(out):
    github = GitHub(version="0.2.0")
    board = _check("github_older", github)
    check(board.find("newer=0"), "an older release was called newer")
    board.press("boot")
    time.sleep(8)
    out["downloads"] = github.downloads()
    check(out["downloads"] == 0 and untouched(board), "downgrade")
    return board


@scenario
def github_real(out):
    """The real api.github.com, over its real certificate. Nothing is installed."""
    board = _check("github_real", None)
    out["check"] = board.find("update check: ok=")[1].split("update check: ")[1]
    check("ok=1" in out["check"], "the check failed")
    check(untouched(board), "one press must only check")
    return board


@scenario
def github_offer_expires(out):
    """Also the ten minutes of uptime the boot item asks for."""
    github = GitHub()
    board = _check("github_offer_expires", github)
    time.sleep(605)
    board.press("boot")
    time.sleep(12)
    board.frame("after")
    out.update(uptime_s=round(board.now()), downloads=github.downloads(),
               checks=sum("api.github.com" in r for r in github.requests))
    check(out["downloads"] == 0 and untouched(board), "a stale offer was installed")
    check(not board.find("Guru Meditation|abort\\("), "crash")
    return board


def make_certificates():
    if (WORK / "server.pem").exists():
        return
    (WORK / "san.txt").write_text(
        "subjectAltName=DNS:api.github.com,DNS:github.com,DNS:*.githubusercontent.com\n")
    run = lambda *a: subprocess.run(["openssl", *map(str, a)], check=True, capture_output=True)
    run("req", "-newkey", "rsa:2048", "-nodes", "-keyout", WORK / "server.key", "-out",
        WORK / "server.csr", "-subj", "/CN=api.github.com")
    run("x509", "-req", "-in", WORK / "server.csr", "-CA", WORK / "ca.pem", "-CAkey", WORK / "ca.key",
        "-days", "36500", "-extfile", WORK / "san.txt", "-out", WORK / "server.pem")


def main():
    names = sys.argv[1:] or [n for n in SCENARIOS
                             if n not in (EMULATOR_ONLY if ON_BOARD else BOARD_ONLY)]
    make_certificates()
    if not ON_BOARD:
        make_nvs(os.environ["IDF_PATH"])

    def run(name):
        out, start, board = {}, time.monotonic(), None
        try:
            board = SCENARIOS[name](out)
            verdict = "PASS"
        except AssertionError as error:
            verdict, out["error"] = "FAIL", str(error)
        for b in Board.running.pop(name, []):
            b.close(keep_flash=verdict == "FAIL")
        print(f"{verdict} {name:26} {time.monotonic() - start:6.0f} s  "
              f"{json.dumps(out, ensure_ascii=False)}", flush=True)
        return verdict == "PASS"

    with concurrent.futures.ThreadPoolExecutor(1 if ON_BOARD else int(os.environ.get("JOBS", 8))) as pool:
        results = list(pool.map(run, names))
    print(f"{sum(results)}/{len(results)} scenarios passed")
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
