#!/usr/bin/env python3
"""End-to-end system test for reconnectable X11 forwarding (-X / -Y).

Tests real `et`, `etserver`, and `etterminal` binaries with an offscreen X11
framebuffer:
- When `Xvfb` and `xauth` are available on PATH, launches a real `Xvfb`
  offscreen virtual framebuffer (`-screen 0 64x64x24 +extension SECURITY`) and
  exercises both trusted (`-Y`) and untrusted (`-X`) forwarding against it.
- Otherwise (unless `--require-xvfb` is set), runs a self-contained mock X11
  offscreen framebuffer server speaking the X11 wire protocol plus an `xauth`
  shim, so `ctest` exercises the full binary X11 forwarding path even on hosts
  without Xvfb (e.g., macOS).

Verifies:
1. Remote `$DISPLAY` and `$XAUTHORITY` are set, and `$XAUTHORITY` holds a
   proxy cookie distinct from the local display cookie.
2. An X11 client inside the ET session renders pixels into an offscreen Pixmap
   (`CreatePixmap` + `CreateGC` + `PutImage`) and reads them back (`GetImage`).
3. After severing the TCP transport between `et` and `etserver`, ET reconnects
   and BOTH the existing open X11 connection (second `PutImage`/`GetImage`
   round-trip) and a brand-new X11 connection (`GetGeometry`) succeed.
4. Connecting to the remote `$DISPLAY` with the real local cookie or a bogus
   cookie is rejected.
5. Untrusted forwarding (`-X`) works end-to-end.
"""

from __future__ import annotations

import argparse
import fcntl
import os
import pty
import re
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
from pathlib import Path

SKIP = 77

# Pure-Python X11 wire-protocol client script executed inside the remote ET
# session (uses only stdlib so it works on minimal CI images).
REMOTE_X11_CLIENT_SCRIPT = r"""
import os
import socket
import struct
import sys

def pad4(n):
    return (n + 3) & ~3

def recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError(f"short read: got {len(buf)} of {n} bytes")
        buf.extend(chunk)
    return bytes(buf)

def read_xauthority_cookie(path, display_num):
    with open(path, "rb") as f:
        data = f.read()
    pos = 0
    while pos < len(data):
        family, = struct.unpack_from("!H", data, pos); pos += 2
        addr_len, = struct.unpack_from("!H", data, pos); pos += 2
        addr = data[pos:pos + addr_len]; pos += addr_len
        num_len, = struct.unpack_from("!H", data, pos); pos += 2
        num = data[pos:pos + num_len].decode("ascii", "replace"); pos += num_len
        name_len, = struct.unpack_from("!H", data, pos); pos += 2
        name = data[pos:pos + name_len].decode("ascii", "replace"); pos += name_len
        data_len, = struct.unpack_from("!H", data, pos); pos += 2
        cookie = data[pos:pos + data_len]; pos += data_len
        if name == "MIT-MAGIC-COOKIE-1" and num == str(display_num) and len(cookie) == 16:
            return cookie
    raise RuntimeError(f"No MIT-MAGIC-COOKIE-1 for display {display_num} in {path}")

def parse_display(disp):
    host, rest = disp.rsplit(":", 1)
    num_str = rest.split(".", 1)[0]
    return host or "127.0.0.1", int(num_str)

def x11_connect(host, disp_num, cookie):
    sock = socket.create_connection((host, 6000 + disp_num), timeout=10.0)
    sock.settimeout(10.0)
    proto = b"MIT-MAGIC-COOKIE-1"
    req = struct.pack("<BBHHHHH", ord("l"), 0, 11, 0, len(proto), len(cookie), 0)
    req += proto + b"\x00" * (pad4(len(proto)) - len(proto))
    req += cookie
    sock.sendall(req)
    hdr = recv_exact(sock, 8)
    status, reason_len, major, minor, add_words = struct.unpack("<BBHHH", hdr)
    body = recv_exact(sock, add_words * 4)
    if status != 1:
        reason = body[:reason_len].decode("utf-8", "replace")
        sock.close()
        raise RuntimeError(f"X11 setup failed: status={status} reason={reason!r}")
    (release, rid_base, rid_mask, motion_buf, vendor_len, max_req,
     num_roots, num_formats) = struct.unpack_from("<IIIIHHBB", body, 0)
    # Parse pixmap formats to find bits_per_pixel for root_depth
    fmt_off = 32 + pad4(vendor_len)
    formats = {}
    for i in range(num_formats):
        depth, bpp, scan_pad = struct.unpack_from("<BBB", body, fmt_off + i * 8)
        formats[depth] = bpp
    screen_off = fmt_off + num_formats * 8
    root_win, _, _, _, _, width, height = struct.unpack_from("<IIIIIHH", body, screen_off)
    root_depth = body[screen_off + 38]
    bpp = formats.get(root_depth, 32)
    return sock, {
        "rid_base": rid_base,
        "root": root_win,
        "width": width,
        "height": height,
        "depth": root_depth,
        "bpp": bpp,
    }

def x11_get_geometry(sock, drawable):
    sock.sendall(struct.pack("<BBHI", 14, 0, 2, drawable))
    reply = recv_exact(sock, 32)
    rtype, depth, seq, length, root, x, y, w, h, bw = struct.unpack_from("<BBHIIhhHHH", reply, 0)
    if rtype != 1:
        raise RuntimeError(f"GetGeometry failed: reply type {rtype}")
    return w, h, depth

def x11_put_and_get_pixels(sock, info, pixmap_id, gc_id, rgb_values):
    w, h = 4, 4
    assert len(rgb_values) == w * h
    bpp = info["bpp"]
    assert bpp in (24, 32), f"unexpected bpp={bpp}"
    depth = info["depth"]
    raw = bytearray()
    for rgb in rgb_values:
        if bpp == 32:
            raw.extend(struct.pack("<I", rgb & 0x00FFFFFF))
        else:
            raw.extend(bytes([rgb & 0xFF, (rgb >> 8) & 0xFF, (rgb >> 16) & 0xFF]))
    pad_len = pad4(len(raw)) - len(raw)
    payload = bytes(raw) + b"\x00" * pad_len
    # PutImage (opcode 72, format=2 ZPixmap)
    req = struct.pack("<BBHIIHHhhBB2x", 72, 2, 6 + len(payload) // 4,
                      pixmap_id, gc_id, w, h, 0, 0, 0, depth) + payload
    sock.sendall(req)
    # GetImage (opcode 73, format=2 ZPixmap)
    sock.sendall(struct.pack("<BBHIhhHHI", 73, 2, 5, pixmap_id, 0, 0, w, h, 0xFFFFFFFF))
    hdr = recv_exact(sock, 32)
    rtype, rdepth, seq, add_words, visual = struct.unpack_from("<BBHII", hdr, 0)
    if rtype != 1:
        raise RuntimeError(f"GetImage failed: reply type {rtype}")
    img = recv_exact(sock, add_words * 4)
    got = []
    for i in range(w * h):
        if bpp == 32:
            val, = struct.unpack_from("<I", img, i * 4)
            got.append(val & 0x00FFFFFF)
        else:
            b0, b1, b2 = img[i * 3 : i * 3 + 3]
            got.append(b0 | (b1 << 8) | (b2 << 16))
    if got != rgb_values:
        raise RuntimeError(f"Pixel mismatch: expected {rgb_values[:4]} got {got[:4]}")

def expect_rejected(host, disp_num, bad_cookie, label):
    try:
        sock, _ = x11_connect(host, disp_num, bad_cookie)
        sock.close()
        raise RuntimeError(f"{label} cookie was unexpectedly accepted!")
    except (EOFError, ConnectionResetError, BrokenPipeError, RuntimeError) as exc:
        if "unexpectedly accepted" in str(exc):
            raise

def main():
    mode = sys.argv[1]
    local_cookie_hex = sys.argv[2]
    signal_dir = sys.argv[3]

    disp = os.environ.get("DISPLAY", "")
    xauth = os.environ.get("XAUTHORITY", "")
    if not disp.startswith("127.0.0.1:"):
        raise RuntimeError(f"Unexpected DISPLAY={disp!r}")
    if not xauth or not os.path.isfile(xauth):
        raise RuntimeError(f"Missing XAUTHORITY={xauth!r}")

    host, disp_num = parse_display(disp)
    proxy_cookie = read_xauthority_cookie(xauth, disp_num)
    local_cookie = bytes.fromhex(local_cookie_hex)
    if proxy_cookie == local_cookie:
        raise RuntimeError("Proxy cookie must differ from local display cookie!")

    sock1, info = x11_connect(host, disp_num, proxy_cookie)
    w, h, _ = x11_get_geometry(sock1, info["root"])
    if (w, h) != (64, 64):
        raise RuntimeError(f"Unexpected root geometry: {(w, h)}")

    if mode == "trusted":
        pixmap_id = info["rid_base"] + 1
        gc_id = info["rid_base"] + 2
        # CreatePixmap (53) + CreateGC (55)
        sock1.sendall(struct.pack("<BBHIIHH", 53, info["depth"], 4, pixmap_id, info["root"], 4, 4))
        sock1.sendall(struct.pack("<BBHIII", 55, 0, 4, gc_id, pixmap_id, 0))

        pattern1 = [0x00112233 + i * 0x00010203 for i in range(16)]
        x11_put_and_get_pixels(sock1, info, pixmap_id, gc_id, pattern1)

        # Signal harness to drop TCP transport and wait for proceed signal.
        with open(os.path.join(signal_dir, "before_drop_ok"), "w") as f:
            f.write("ok\n")
        proceed_file = os.path.join(signal_dir, "proceed_after_drop")
        import time
        deadline = time.time() + 20.0
        while not os.path.exists(proceed_file):
            if time.time() > deadline:
                raise RuntimeError("Timed out waiting for proceed_after_drop")
            time.sleep(0.05)

        # Existing X11 connection must still render and read back pixels!
        pattern2 = [0x00AABBCC - i * 0x00020103 for i in range(16)]
        x11_put_and_get_pixels(sock1, info, pixmap_id, gc_id, pattern2)

        # New X11 connection after reconnect must also work!
        sock2, info2 = x11_connect(host, disp_num, proxy_cookie)
        w2, h2, _ = x11_get_geometry(sock2, info2["root"])
        if (w2, h2) != (64, 64):
            raise RuntimeError(f"Unexpected post-reconnect geometry: {(w2, h2)}")
        sock2.close()

        # Real local cookie and bogus cookie must both be rejected!
        expect_rejected(host, disp_num, local_cookie, "local")
        expect_rejected(host, disp_num, b"\xde" * 16, "bogus")

    sock1.close()
    print(f"X11_E2E_{mode.upper()}_PASS", flush=True)

if __name__ == "__main__":
    main()
"""


def skip(reason: str) -> None:
    print(f"SKIP: {reason}", flush=True)
    raise SystemExit(SKIP)


def fail(reason: str) -> None:
    print(f"FAIL: {reason}", flush=True)
    raise SystemExit(1)


def get_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def find_free_display_num() -> int:
    for num in range(60, 200):
        if (
            not Path(f"/tmp/.X{num}-lock").exists()
            and not Path(f"/tmp/.X11-unix/X{num}").exists()
        ):
            return num
    fail("Could not find a free X11 display number")
    return 99


class DropRelay:
    """Loopback TCP relay between `et` and `etserver` that can sever links on demand."""

    def __init__(self, target_port: int) -> None:
        self.target_port = target_port
        self.listen_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listen_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listen_sock.bind(("127.0.0.1", 0))
        self.listen_sock.listen(16)
        self.port = self.listen_sock.getsockname()[1]
        self._stop = threading.Event()
        self._lock = threading.Lock()
        self._active_sockets: list[socket.socket] = []
        self._accept_thread = threading.Thread(target=self._accept_loop, daemon=True)
        self._accept_thread.start()

    def _accept_loop(self) -> None:
        self.listen_sock.settimeout(0.2)
        while not self._stop.is_set():
            try:
                client_sock, _ = self.listen_sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                server_sock = socket.create_connection(
                    ("127.0.0.1", self.target_port), timeout=5.0
                )
            except OSError:
                client_sock.close()
                continue
            with self._lock:
                self._active_sockets.extend([client_sock, server_sock])
            threading.Thread(
                target=self._pipe, args=(client_sock, server_sock), daemon=True
            ).start()
            threading.Thread(
                target=self._pipe, args=(server_sock, client_sock), daemon=True
            ).start()

    def _pipe(self, src: socket.socket, dst: socket.socket) -> None:
        try:
            while not self._stop.is_set():
                data = src.recv(65536)
                if not data:
                    break
                dst.sendall(data)
        except OSError:
            pass
        finally:
            for s in (src, dst):
                try:
                    s.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                try:
                    s.close()
                except OSError:
                    pass

    def drop_connections(self) -> None:
        with self._lock:
            socks = list(self._active_sockets)
            self._active_sockets.clear()
        for s in socks:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                s.close()
            except OSError:
                pass

    def close(self) -> None:
        self._stop.set()
        self.drop_connections()
        try:
            self.listen_sock.close()
        except OSError:
            pass


class MockOffscreenX11Server:
    """Minimal X11 wire-protocol server with an in-memory offscreen framebuffer."""

    ROOT_WINDOW = 0x00000100
    RID_BASE = 0x00200000

    def __init__(self, expected_cookies: set[bytes]) -> None:
        self.expected_cookies = expected_cookies
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        # Bind a port >= 6000 so DISPLAY=127.0.0.1:(port-6000) works.
        for port in range(6050, 6500):
            try:
                self.sock.bind(("127.0.0.1", port))
                self.port = port
                break
            except OSError:
                continue
        else:
            fail("Could not bind a mock X11 TCP port in 6050..6499")
        self.display_num = self.port - 6000
        self.display = f"127.0.0.1:{self.display_num}"
        self.sock.listen(16)
        self._stop = threading.Event()
        self._pixmaps: dict[int, bytes] = {}
        self._lock = threading.Lock()
        self._thread = threading.Thread(target=self._accept_loop, daemon=True)
        self._thread.start()

    def _accept_loop(self) -> None:
        self.sock.settimeout(0.2)
        while not self._stop.is_set():
            try:
                conn, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=self._handle_client, args=(conn,), daemon=True).start()

    @staticmethod
    def _recv_exact(conn: socket.socket, n: int) -> bytes:
        buf = bytearray()
        while len(buf) < n:
            chunk = conn.recv(n - len(buf))
            if not chunk:
                raise EOFError
            buf.extend(chunk)
        return bytes(buf)

    def _build_setup_reply(self) -> bytes:
        vendor = b"ET-Mock-Offscreen-X11"
        vendor_padded = vendor + b"\x00" * (((len(vendor) + 3) & ~3) - len(vendor))
        # One pixmap format: depth=24, bpp=32, scanline_pad=32
        fmt = struct.pack("<BBB5x", 24, 32, 32)
        # Screen struct (40 bytes): root, colormap, white, black, input_masks,
        # w_px, h_px, w_mm, h_mm, min_maps, max_maps, root_visual,
        # backing_stores, save_unders, root_depth, allowed_depths_len
        screen = struct.pack(
            "<IIIIIHHHHHHIBBBB",
            self.ROOT_WINDOW,
            0,
            0xFFFFFF,
            0,
            0,
            64,
            64,
            64,
            64,
            1,
            1,
            0x21,
            0,
            0,
            24,
            0,
        )
        body_hdr = struct.pack(
            "<IIIIHHBBBBBBBBxxxx",
            1,
            self.RID_BASE,
            0x001FFFFF,
            0,
            len(vendor),
            65535,
            1,
            1,
            0,
            0,
            32,
            32,
            8,
            255,
        )
        body = body_hdr + vendor_padded + fmt + screen
        return struct.pack("<BBHHH", 1, 0, 11, 0, len(body) // 4) + body

    def _handle_client(self, conn: socket.socket) -> None:
        try:
            conn.settimeout(15.0)
            hdr = self._recv_exact(conn, 12)
            order, _, major, _, name_len, data_len, _ = struct.unpack("<BBHHHHH", hdr)
            if order != ord("l") or major != 11:
                conn.close()
                return
            name_pad = (name_len + 3) & ~3
            data_pad = (data_len + 3) & ~3
            proto = self._recv_exact(conn, name_pad)[:name_len]
            cookie = self._recv_exact(conn, data_pad)[:data_len]
            if proto != b"MIT-MAGIC-COOKIE-1" or cookie not in self.expected_cookies:
                reason = b"Invalid MIT-MAGIC-COOKIE-1"
                rpad = (len(reason) + 3) & ~3
                conn.sendall(
                    struct.pack("<BBHHH", 0, len(reason), 11, 0, rpad // 4)
                    + reason
                    + b"\x00" * (rpad - len(reason))
                )
                conn.close()
                return
            conn.sendall(self._build_setup_reply())

            seq = 0
            while not self._stop.is_set():
                req_hdr = self._recv_exact(conn, 4)
                opcode, detail, req_words = struct.unpack("<BBH", req_hdr)
                seq = (seq + 1) & 0xFFFF
                req_body = self._recv_exact(conn, (req_words - 1) * 4)
                if opcode == 14:  # GetGeometry
                    reply = struct.pack(
                        "<BBHIIhhHHH10x",
                        1,
                        24,
                        seq,
                        0,
                        self.ROOT_WINDOW,
                        0,
                        0,
                        64,
                        64,
                        0,
                    )
                    conn.sendall(reply)
                elif opcode == 53:  # CreatePixmap
                    pid, _drawable, w, h = struct.unpack_from("<IIHH", req_body, 0)
                    with self._lock:
                        self._pixmaps[pid] = bytes(w * h * 4)
                elif opcode == 55:  # CreateGC
                    pass
                elif opcode == 72:  # PutImage
                    drawable, _gc, _w, _h, _x, _y, _lp, _depth = struct.unpack_from(
                        "<IIHHhhBB", req_body, 0
                    )
                    pixels = req_body[20:]
                    with self._lock:
                        self._pixmaps[drawable] = pixels
                elif opcode == 73:  # GetImage
                    drawable, _x, _y, w, h, _plane = struct.unpack_from(
                        "<IhhHHI", req_body, 0
                    )
                    with self._lock:
                        pixels = self._pixmaps.get(drawable, bytes(w * h * 4))
                    reply = (
                        struct.pack("<BBHII20x", 1, 24, seq, len(pixels) // 4, 0)
                        + pixels
                    )
                    conn.sendall(reply)
        except (EOFError, OSError):
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass

    def close(self) -> None:
        self._stop.set()
        try:
            self.sock.close()
        except OSError:
            pass


def run_et_x11_session(
    *,
    et_bin: Path,
    etterminal_bin: Path,
    fifo_path: Path,
    relay: DropRelay,
    bin_dir: Path,
    temp_path: Path,
    display: str,
    client_xauth: Path | None,
    local_cookie_hex: str,
    flag: str,
    mode: str,
) -> None:
    signal_dir = temp_path / f"sig_{mode}"
    signal_dir.mkdir(parents=True, exist_ok=True)
    client_script = temp_path / "remote_x11_client.py"
    client_script.write_text(REMOTE_X11_CLIENT_SCRIPT, encoding="utf-8")

    env = os.environ.copy()
    env["PATH"] = f"{bin_dir}:{env.get('PATH', '')}"
    env["DISPLAY"] = display
    if client_xauth is not None:
        env["XAUTHORITY"] = str(client_xauth)
    else:
        env.pop("XAUTHORITY", None)
    env["ET_NO_TELEMETRY"] = "YES"
    env["TERM"] = "xterm-256color"
    env["SHELL"] = "/bin/sh"

    remote_cmd = (
        f"{sys.executable} {client_script} {mode} {local_cookie_hex} {signal_dir}"
    )
    et_cmd = [
        str(et_bin),
        flag,
        f"--terminal-path={etterminal_bin}",
        f"--serverfifo={fifo_path}",
        "--no-ssh-config",
        "--logtostdout",
        "--verbose=1",
        f"127.0.0.1:{relay.port}",
        remote_cmd,
    ]

    master_fd, slave_fd = pty.openpty()

    def _setup_slave() -> None:
        os.setsid()
        try:
            fcntl.ioctl(slave_fd, termios.TIOCSCTTY, 0)
        except OSError:
            pass

    et_proc = subprocess.Popen(
        et_cmd,
        stdin=slave_fd,
        stdout=slave_fd,
        stderr=slave_fd,
        env=env,
        close_fds=True,
        preexec_fn=_setup_slave,
    )
    os.close(slave_fd)

    fl = fcntl.fcntl(master_fd, fcntl.F_GETFL)
    fcntl.fcntl(master_fd, fcntl.F_SETFL, fl | os.O_NONBLOCK)

    accumulated = ""
    dropped = False
    before_drop_marker = signal_dir / "before_drop_ok"
    proceed_marker = signal_dir / "proceed_after_drop"
    deadline = time.time() + 30.0
    expected_pass = f"X11_E2E_{mode.upper()}_PASS"

    try:
        while time.time() < deadline:
            r, _, _ = select.select([master_fd], [], [], 0.1)
            if r:
                try:
                    chunk = os.read(master_fd, 4096)
                    if chunk:
                        accumulated += chunk.decode("utf-8", "replace")
                except OSError:
                    pass

            if mode == "trusted" and not dropped and before_drop_marker.exists():
                print(
                    "Forcing TCP transport disconnect between et and etserver...",
                    flush=True,
                )
                relay.drop_connections()
                time.sleep(0.5)
                proceed_marker.write_text("go\n", encoding="utf-8")
                dropped = True

            if et_proc.poll() is not None:
                # Drain any remaining PTY output
                for _ in range(10):
                    r, _, _ = select.select([master_fd], [], [], 0.05)
                    if not r:
                        break
                    try:
                        chunk = os.read(master_fd, 4096)
                        if not chunk:
                            break
                        accumulated += chunk.decode("utf-8", "replace")
                    except OSError:
                        break
                break
        else:
            fail(
                f"Timed out in {mode} X11 test (flag={flag}); output={accumulated[-1200:]!r}"
            )

        if expected_pass not in accumulated or et_proc.returncode != 0:
            fail(
                f"{mode} X11 test failed (rc={et_proc.returncode}); "
                f"output={accumulated[-1200:]!r}"
            )
        print(f"PASS: {mode} X11 forwarding ({flag}) succeeded", flush=True)
    finally:
        try:
            os.close(master_fd)
        except OSError:
            pass
        if et_proc.poll() is None:
            et_proc.terminate()
            try:
                et_proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                et_proc.kill()


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="X11 forwarding offscreen E2E test")
    parser.add_argument("--et", type=Path, default=Path("build/et"))
    parser.add_argument("--etserver", type=Path, default=Path("build/etserver"))
    parser.add_argument("--etterminal", type=Path, default=Path("build/etterminal"))
    parser.add_argument(
        "--require-xvfb",
        action="store_true",
        help="Fail instead of falling back to mock X11 server if Xvfb/xauth are missing",
    )
    return parser.parse_args()


def main() -> None:
    if sys.platform.startswith("win"):
        skip("X11 forwarding is unavailable on Windows")

    args = parse_args()
    et_bin = args.et.resolve()
    etserver_bin = args.etserver.resolve()
    etterminal_bin = args.etterminal.resolve()
    for binary, name in [
        (et_bin, "et"),
        (etserver_bin, "etserver"),
        (etterminal_bin, "etterminal"),
    ]:
        if not binary.is_file() or not os.access(binary, os.X_OK):
            skip(f"{name} binary not found or not executable at {binary}")

    xvfb_bin = shutil.which("Xvfb")
    xauth_bin = shutil.which("xauth")
    use_xvfb = bool(xvfb_bin and xauth_bin)
    if args.require_xvfb and not use_xvfb:
        fail("Xvfb and xauth are required (--require-xvfb) but not found on PATH")

    etserver_port = get_free_port()
    with tempfile.TemporaryDirectory(prefix="et_x11_e2e_") as temp_dir:
        temp_path = Path(temp_dir)
        fifo_path = temp_path / "etserver.fifo"
        log_dir = temp_path / "logs"
        log_dir.mkdir(parents=True, exist_ok=True)

        bin_dir = temp_path / "bin"
        bin_dir.mkdir(parents=True, exist_ok=True)
        ssh_shim = bin_dir / "ssh"
        ssh_shim.write_text(
            "#!/bin/sh\nfor last; do :; done\nexec /bin/sh -c \"$last\"\n",
            encoding="utf-8",
        )
        ssh_shim.chmod(0o755)

        server_proc: subprocess.Popen | None = None
        xvfb_proc: subprocess.Popen | None = None
        mock_x11: MockOffscreenX11Server | None = None
        relay: DropRelay | None = None

        try:
            # 1. Start etserver + drop-able loopback relay
            server_proc = subprocess.Popen(
                [
                    str(etserver_bin),
                    f"--port={etserver_port}",
                    f"--serverfifo={fifo_path}",
                    "-l",
                    str(log_dir),
                    "--logtostdout",
                    "--verbose=1",
                ]
            )
            deadline = time.time() + 10.0
            while time.time() < deadline:
                try:
                    with socket.create_connection(("127.0.0.1", etserver_port), timeout=0.2):
                        break
                except OSError:
                    time.sleep(0.1)
            else:
                fail(f"etserver failed to listen on port {etserver_port}")

            relay = DropRelay(etserver_port)

            local_cookie = os.urandom(16)
            local_cookie_hex = local_cookie.hex()
            client_xauth: Path | None = None

            if use_xvfb:
                disp_num = find_free_display_num()
                display = f":{disp_num}"
                client_xauth = temp_path / "client.Xauthority"
                client_xauth.touch()
                subprocess.run(
                    [
                        xauth_bin,
                        "-f",
                        str(client_xauth),
                        "add",
                        display,
                        "MIT-MAGIC-COOKIE-1",
                        local_cookie_hex,
                    ],
                    check=True,
                )
                print(
                    f"Starting real Xvfb offscreen framebuffer on {display} (64x64x24)",
                    flush=True,
                )
                xvfb_proc = subprocess.Popen(
                    [
                        xvfb_bin,
                        display,
                        "-screen",
                        "0",
                        "64x64x24",
                        "-nolisten",
                        "tcp",
                        "+extension",
                        "SECURITY",
                        "-auth",
                        str(client_xauth),
                    ],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.PIPE,
                )
                unix_sock = Path(f"/tmp/.X11-unix/X{disp_num}")
                deadline = time.time() + 10.0
                while time.time() < deadline:
                    if xvfb_proc.poll() is not None:
                        err = xvfb_proc.stderr.read().decode("utf-8", "replace")
                        fail(f"Xvfb exited early (rc={xvfb_proc.returncode}): {err}")
                    if unix_sock.exists():
                        break
                    time.sleep(0.05)
                else:
                    fail(f"Timed out waiting for Xvfb socket {unix_sock}")
            else:
                print(
                    "Xvfb/xauth not found; running with in-process offscreen X11 protocol server",
                    flush=True,
                )
                untrusted_cookie = os.urandom(16)
                mock_x11 = MockOffscreenX11Server({local_cookie, untrusted_cookie})
                display = mock_x11.display
                xauth_shim = bin_dir / "xauth"
                xauth_shim.write_text(
                    "#!/bin/sh\n"
                    'if [ "$1" = "-f" ]; then\n'
                    '  if [ "$3" = "generate" ]; then exit 0; fi\n'
                    f'  printf "127.0.0.1:{mock_x11.display_num}  MIT-MAGIC-COOKIE-1  {untrusted_cookie.hex()}\\n"\n'
                    "  exit 0\n"
                    "fi\n"
                    f'printf "127.0.0.1:{mock_x11.display_num}  MIT-MAGIC-COOKIE-1  {local_cookie_hex}\\n"\n',
                    encoding="utf-8",
                )
                xauth_shim.chmod(0o755)

            # 2. Trusted X11 forwarding (-Y): offscreen PutImage/GetImage + reconnect + cookie isolation
            run_et_x11_session(
                et_bin=et_bin,
                etterminal_bin=etterminal_bin,
                fifo_path=fifo_path,
                relay=relay,
                bin_dir=bin_dir,
                temp_path=temp_path,
                display=display,
                client_xauth=client_xauth,
                local_cookie_hex=local_cookie_hex,
                flag="-Y",
                mode="trusted",
            )

            # 3. Untrusted X11 forwarding (-X)
            run_et_x11_session(
                et_bin=et_bin,
                etterminal_bin=etterminal_bin,
                fifo_path=fifo_path,
                relay=relay,
                bin_dir=bin_dir,
                temp_path=temp_path,
                display=display,
                client_xauth=client_xauth,
                local_cookie_hex=local_cookie_hex,
                flag="-X",
                mode="untrusted",
            )

        finally:
            if relay is not None:
                relay.close()
            if mock_x11 is not None:
                mock_x11.close()
            if xvfb_proc is not None and xvfb_proc.poll() is None:
                xvfb_proc.terminate()
                try:
                    xvfb_proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    xvfb_proc.kill()
            if server_proc is not None and server_proc.poll() is None:
                server_proc.terminate()
                try:
                    server_proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    server_proc.kill()


if __name__ == "__main__":
    main()
