#!/usr/bin/env -S uv run --quiet --script
# /// script
# requires-python = ">=3.11"
# dependencies = ["aiohttp>=3.9,<4"]
# ///
"""webcon: the UNO Q's USB console in a browser, for the LAN.

    GET  /             the terminal page (xterm.js, bundled in static/)
    GET  /api/status   JSON: device, port state, other users of the port
    GET  /ws           websocket: binary frames = terminal bytes both ways,
                       text frames = JSON control/status messages

One serial session is shared by every open page.  The port is opened only
while a page is connected, and given up at once when another program
(con.py, board.sh, screen) opens it: an inotify watch on the tty sees the
open, and the page shows who has the port until it is closed again.
There is no login: anyone who can reach the port gets the board's shell.
"""
from __future__ import annotations

import argparse
import asyncio
import ctypes
import glob
import ipaddress
import json
import os
import socket
import struct
import fcntl
import termios
import time
import tty
from pathlib import Path

from aiohttp import WSMsgType, web

HERE = Path(__file__).resolve().parent
DEV_GLOB = "/dev/serial/by-id/usb-unoq_*-if00"  # by USB id, never ttyACM order
SCROLLBACK = 256 * 1024
GRACE = 5.0  # keep the port this long after the last page closes (reloads)
LOCKFILE = os.environ.get("UNOQ_CONSOLE_LOCK", "/tmp/unoq-console-%d.lock" % os.getuid())
COOLOFF = 3.0  # after con.py lets go, wait this long: board.sh runs it several times

IN_OPEN = 0x20
IN_CLOSE = 0x08 | 0x10
IN_NONBLOCK = os.O_NONBLOCK
libc = ctypes.CDLL(None, use_errno=True)


def note(text: str) -> bytes:
    """A dim one-line notice in the terminal stream."""
    return f"\r\n\x1b[2m[webcon] {text}\x1b[0m\r\n".encode()


def port_users(dev: str) -> list[dict]:
    """Other processes with the tty open (by scanning /proc/*/fd)."""
    try:
        real = os.path.realpath(dev)
    except OSError:
        return []
    me, out = os.getpid(), []
    for fd_dir in glob.glob("/proc/[0-9]*/fd"):
        pid = int(fd_dir.split("/")[2])
        if pid == me:
            continue
        try:
            for fd in os.listdir(fd_dir):
                if os.readlink(f"{fd_dir}/{fd}") == real:
                    cmd = Path(f"/proc/{pid}/cmdline").read_bytes()
                    cmd = cmd.replace(b"\0", b" ").decode(errors="replace").strip()
                    out.append({"pid": pid, "cmd": cmd[:120]})
                    break
        except OSError:
            continue  # gone, or not ours to look at
    return out


class Session:
    """The one serial session behind every page."""

    def __init__(self) -> None:
        self.clients: set[web.WebSocketResponse] = set()
        self.fd: int | None = None
        self.dev: str | None = None
        self.scroll = bytearray()
        self.state = "idle"  # idle | waiting | open | yielded | released
        self.others: list[dict] = []
        self.released = False
        self.ino_fd: int | None = None
        self.ino_dev: str | None = None
        self.task: asyncio.Task | None = None
        self.last_seen = 0.0
        # the console lock shared with con.py (see con.py: console_lock)
        self.lock_fd = os.open(LOCKFILE, os.O_RDWR | os.O_CREAT, 0o600)
        self.locked = False
        self.lock_busy_at = 0.0
        self.lock_ino: int | None = None
        self.lock_blocked = False

    # -- fan-out -------------------------------------------------------
    def status(self) -> dict:
        return {"t": "status", "state": self.state, "dev": self.dev,
                "others": self.others, "clients": len(self.clients)}

    async def send_status(self) -> None:
        msg = json.dumps(self.status())
        for ws in list(self.clients):
            try:
                await ws.send_str(msg)
            except ConnectionError:
                self.clients.discard(ws)

    def output(self, data: bytes) -> None:
        self.scroll += data
        if len(self.scroll) > SCROLLBACK:
            del self.scroll[: len(self.scroll) - SCROLLBACK]
        for ws in list(self.clients):
            if not ws.closed:
                asyncio.ensure_future(ws.send_bytes(data))

    async def set_state(self, state: str, msg: str | None = None) -> None:
        if msg:
            self.output(note(msg))
        if state != self.state:
            self.state = state
        await self.send_status()

    # -- the port --------------------------------------------------------
    def _close(self) -> None:
        loop = asyncio.get_running_loop()
        if self.fd is not None:
            loop.remove_reader(self.fd)
            os.close(self.fd)
            self.fd = None
        self._drop_lock()
        if self.ino_fd is not None:
            loop.remove_reader(self.ino_fd)
            os.close(self.ino_fd)
            self.ino_fd = None

    def _take_lock(self) -> bool:
        """The console lock, only after it has been free for COOLOFF."""
        if self.locked:
            return True
        try:
            fcntl.flock(self.lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            self.lock_busy_at = time.time()
            return False
        if time.time() - self.lock_busy_at < COOLOFF:
            fcntl.flock(self.lock_fd, fcntl.LOCK_UN)
            return False
        self.locked = True
        return True

    def _drop_lock(self) -> None:
        if self.locked:
            fcntl.flock(self.lock_fd, fcntl.LOCK_UN)
            self.locked = False
            self.lock_busy_at = time.time()

    def _watch_lock(self) -> None:
        """Anyone opening the lock file (con.py) makes us let go at once."""
        if self.lock_ino is not None:
            return
        ifd = libc.inotify_init1(IN_NONBLOCK | os.O_CLOEXEC)
        if ifd < 0:
            return
        if libc.inotify_add_watch(ifd, os.fsencode(LOCKFILE), IN_OPEN) < 0:
            os.close(ifd)
            return
        self.lock_ino = ifd
        asyncio.get_running_loop().add_reader(ifd, self._lock_opened)

    def _lock_opened(self) -> None:
        try:
            os.read(self.lock_ino, 4096)
        except OSError:
            return
        if self.fd is not None:
            self._close()
            asyncio.ensure_future(self.set_state(
                "yielded", "con.py/board.sh wants the console: paused until it is done"))

    def _open(self) -> bool:
        self._watch_lock()
        self.lock_blocked = not self._take_lock()
        if self.lock_blocked:
            return False
        devs = sorted(glob.glob(DEV_GLOB))
        if not devs:
            self.dev = None
            self._drop_lock()
            return False
        self.dev = devs[0]
        try:
            fd = os.open(self.dev, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        except OSError:
            self._drop_lock()
            return False
        tty.setraw(fd)
        termios.tcflush(fd, termios.TCIFLUSH)
        self.fd = fd
        loop = asyncio.get_running_loop()
        loop.add_reader(fd, self._readable)
        self._watch()
        return True

    def _watch(self) -> None:
        """inotify on the tty: someone else opening it means we step aside."""
        ifd = libc.inotify_init1(IN_NONBLOCK | os.O_CLOEXEC)
        if ifd < 0:
            return
        real = os.path.realpath(self.dev).encode()
        if libc.inotify_add_watch(ifd, real, IN_OPEN | IN_CLOSE) < 0:
            os.close(ifd)
            return
        self.ino_fd = ifd
        asyncio.get_running_loop().add_reader(ifd, self._inotify)

    def _inotify(self) -> None:
        try:
            os.read(self.ino_fd, 4096)  # the events only say "look again"
        except OSError:
            return
        others = port_users(self.dev) if self.dev else []
        if others and self.fd is not None:
            self.others = others
            self._close()
            asyncio.ensure_future(self.set_state(
                "yielded", "port taken by pid %d (%s): paused until it lets go"
                % (others[0]["pid"], others[0]["cmd"][:60])))

    def _readable(self) -> None:
        try:
            data = os.read(self.fd, 65536)
        except BlockingIOError:
            return
        except OSError:
            data = b""
        if not data:  # EIO/EOF: the board went away (reset, unplug)
            self._close()
            asyncio.ensure_future(self.set_state(
                "waiting", "board disconnected: waiting for it to come back"))
            return
        self.last_seen = time.time()
        self.output(data)

    def write(self, data: bytes) -> None:
        if self.fd is None:
            return
        try:
            os.write(self.fd, data)
        except OSError:
            pass  # the reader notices a dead port

    async def run(self) -> None:
        """Keep the port open while pages are connected; reopen after resets."""
        idle_since = None
        while True:
            if not self.clients:
                idle_since = idle_since or time.time()
                if time.time() - idle_since > GRACE:
                    if self.fd is not None:
                        self._close()
                    self.state = "idle"
                await asyncio.sleep(0.5)
                continue
            idle_since = None
            if self.released:
                if self.fd is not None:
                    self._close()
                if self.state != "released":
                    await self.set_state("released", "port released: board.sh and con.py can use it")
            elif self.fd is None:
                others = port_users(self.dev) if self.dev else []
                if others:
                    if others != self.others or self.state != "yielded":
                        self.others = others
                        await self.set_state("yielded")
                elif self._open():
                    self.others = []
                    was = self.state
                    await self.set_state("open", "connected to %s" % os.path.basename(self.dev)
                                         if was in ("waiting", "yielded", "released") else None)
                    if was in ("idle",):
                        self.write(b"\r")  # wake the prompt
                elif self.lock_blocked:
                    if self.state != "yielded":
                        await self.set_state("yielded", "con.py/board.sh has the console")
                elif self.state != "waiting":
                    await self.set_state("waiting", "no UNO Q console on USB: waiting")
            await asyncio.sleep(0.5)


# -- web ---------------------------------------------------------------------
def host_ok(host: str, extra: set[str]) -> bool:
    """DNS-rebinding guard: IP literals, this machine's names, --host names."""
    name = host.rsplit(":", 1)[0] if not host.startswith("[") else host[1:].split("]")[0]
    if name in {"localhost", socket.gethostname(), *extra}:
        return True
    try:
        ipaddress.ip_address(name)
        return True
    except ValueError:
        return False


@web.middleware
async def guard(request: web.Request, handler):
    if not host_ok(request.headers.get("Host", ""), request.app["hosts"]):
        raise web.HTTPMisdirectedRequest(text="unknown host name\n")
    resp = await handler(request)
    if isinstance(resp, web.Response):
        resp.headers.setdefault("X-Content-Type-Options", "nosniff")
        resp.headers.setdefault("Cache-Control", "no-cache")
    return resp


async def index(request: web.Request) -> web.Response:
    return web.FileResponse(HERE / "static" / "index.html")


async def api_status(request: web.Request) -> web.Response:
    s: Session = request.app["session"]
    st = s.status()
    st["others"] = port_users(s.dev) if s.dev else []
    st["docs_port"] = request.app["docs_port"]
    return web.json_response(st)


async def ws_handler(request: web.Request) -> web.WebSocketResponse:
    origin = request.headers.get("Origin", "")
    if origin and origin.split("://", 1)[-1] != request.headers.get("Host"):
        raise web.HTTPForbidden(text="cross-origin websocket refused\n")
    s: Session = request.app["session"]
    ws = web.WebSocketResponse(heartbeat=20, max_msg_size=1 << 20)
    await ws.prepare(request)
    s.clients.add(ws)
    if s.scroll:
        await ws.send_bytes(bytes(s.scroll))
    await ws.send_str(json.dumps({**s.status(), "docs_port": request.app["docs_port"]}))
    await s.send_status()
    try:
        async for msg in ws:
            if msg.type == WSMsgType.BINARY:
                s.write(msg.data)
            elif msg.type == WSMsgType.TEXT:
                try:
                    ctl = json.loads(msg.data)
                except ValueError:
                    continue
                t = ctl.get("t")
                if t == "input":
                    s.write(str(ctl.get("data", "")).encode())
                elif t == "release":
                    s.released = True
                elif t == "attach":
                    s.released = False
                    await s.send_status()
                elif t == "clear":
                    s.scroll.clear()
    finally:
        s.clients.discard(ws)
        await s.send_status()
    return ws


async def start_session(app: web.Application) -> None:
    app["session"].task = asyncio.create_task(app["session"].run())


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--bind", default=os.environ.get("WEBCON_BIND", "0.0.0.0"))
    ap.add_argument("--port", type=int, default=int(os.environ.get("WEBCON_PORT", "8098")))
    ap.add_argument("--docs-port", type=int, default=int(os.environ.get("WEBCON_DOCS_PORT", "8097")))
    ap.add_argument("--host", action="append", default=[], help="extra allowed Host name")
    a = ap.parse_args()
    app = web.Application(middlewares=[guard])
    app["session"] = Session()
    app["hosts"] = set(a.host)
    app["docs_port"] = a.docs_port
    app.router.add_get("/", index)
    app.router.add_get("/api/status", api_status)
    app.router.add_get("/ws", ws_handler)
    app.router.add_static("/static/", HERE / "static")
    app.on_startup.append(start_session)
    web.run_app(app, host=a.bind, port=a.port, print=lambda *_: print(
        f"webcon: http://{a.bind}:{a.port}/ (docs link -> port {a.docs_port})", flush=True))


if __name__ == "__main__":
    main()
