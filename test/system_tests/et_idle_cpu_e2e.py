#!/usr/bin/env python3
"""System test: idle CPU usage of et, etserver, and etterminal.

Starts a loopback etserver, connects two et clients concurrently:
  1. Normal interactive PTY (stdin and stdout on the PTY slave)
  2. /dev/tty stdin (stdout on the PTY slave, stdin reopened from /dev/tty)

Verifies that both sessions execute commands, stay idle for a measurement
window without spinning (catching regressions such as macOS poll() returning
POLLNVAL on /dev/tty stdin), and remain responsive after the idle window.
"""

from __future__ import annotations

import argparse
import fcntl
import os
import pty
import re
import select
import signal
import socket
import subprocess
import sys
import tempfile
import termios
import time
from pathlib import Path

SKIP = 77

# Idle CPU budget as a fraction of one CPU core (e.g. 0.25 = 25% of one core).
# Idle et/etserver/etterminal processes typically sit under 1-2%; a poll()
# spin burns ~95-100% of a core. 0.25 leaves ample headroom for ASAN/TSAN/UBSAN
# and noisy CI runners while reliably catching busy-loops.
DEFAULT_MAX_CPU_RATIO = 0.25
DEFAULT_IDLE_SECONDS = 2.0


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


def strip_terminal_noise(text: str) -> str:
    """Remove OSC/CSI sequences that shell integration may glue onto output lines."""
    without_osc = re.sub(r"\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)", "", text)
    return re.sub(r"\x1b\[[0-9;?]*[ -/]*[@-~]", "", without_osc)


def line_is_exactly(accumulated: str, marker: str) -> bool:
    """True if any line equals marker after stripping CR and terminal noise."""
    cleaned = strip_terminal_noise(accumulated)
    for raw in cleaned.splitlines():
        if raw.strip("\r") == marker:
            return True
    return False


def parse_ps_cputime(text: str) -> float:
    """Parse ps `-o time=` output (e.g. '0:01.23', '1:02:03', '1-02:03:04')."""
    s = text.strip()
    if not s:
        raise ValueError("empty ps cputime output")
    days = 0
    if "-" in s:
        day_part, s = s.split("-", 1)
        days = int(day_part)
    parts = s.split(":")
    if len(parts) == 2:
        minutes = int(parts[0])
        seconds = float(parts[1])
        hours = 0
    elif len(parts) == 3:
        hours = int(parts[0])
        minutes = int(parts[1])
        seconds = float(parts[2])
    else:
        raise ValueError(f"unrecognized ps cputime format: {text!r}")
    return days * 86400.0 + hours * 3600.0 + minutes * 60.0 + seconds


def get_process_cpu_seconds(pid: int) -> float:
    """Return cumulative user + system CPU seconds for pid."""
    proc_stat = Path(f"/proc/{pid}/stat")
    if proc_stat.is_file():
        data = proc_stat.read_text(encoding="utf-8", errors="replace")
        # comm field can contain spaces/parens; split after the last ')'.
        rparen = data.rfind(")")
        if rparen < 0:
            raise RuntimeError(f"malformed /proc/{pid}/stat: {data!r}")
        fields = data[rparen + 2 :].split()
        # After state (index 0), utime is index 11 and stime is index 12.
        utime = int(fields[11])
        stime = int(fields[12])
        clk_tck = os.sysconf("SC_CLK_TCK")
        return (utime + stime) / float(clk_tck)

    out = subprocess.check_output(
        ["ps", "-p", str(pid), "-o", "time="],
        text=True,
        stderr=subprocess.DEVNULL,
    )
    return parse_ps_cputime(out)


def find_etterminal_pids(fifo_path: Path, exclude_pids: set[int]) -> list[int]:
    """Find etterminal processes belonging to this test's unique server fifo."""
    try:
        out = subprocess.check_output(
            ["ps", "-ax", "-o", "pid=,args="],
            text=True,
            stderr=subprocess.DEVNULL,
        )
    except (OSError, subprocess.SubprocessError):
        return []
    needle = str(fifo_path)
    pids: list[int] = []
    for line in out.splitlines():
        parts = line.strip().split(None, 1)
        if len(parts) != 2:
            continue
        pid_str, args = parts
        argv0 = args.split(None, 1)[0]
        if os.path.basename(argv0) == "etterminal" and needle in args:
            try:
                pid = int(pid_str)
            except ValueError:
                continue
            if pid not in exclude_pids:
                pids.append(pid)
    return sorted(set(pids))


class EtPtyClient:
    """Manages an et client attached to a local PTY."""

    def __init__(
        self,
        name: str,
        et_bin: Path,
        etterminal_bin: Path,
        fifo_path: Path,
        log_dir: Path,
        port: int,
        env: dict[str, str],
        use_dev_tty_stdin: bool,
    ) -> None:
        self.name = name
        self.master_fd = -1
        self.proc: subprocess.Popen | None = None
        self.accumulated = ""
        log_dir.mkdir(parents=True, exist_ok=True)

        master_fd, slave_fd = pty.openpty()

        def _setup_slave() -> None:
            os.setsid()
            try:
                fcntl.ioctl(1, termios.TIOCSCTTY, 0)
            except OSError:
                pass
            if use_dev_tty_stdin:
                tty_fd = os.open("/dev/tty", os.O_RDONLY)
                try:
                    os.dup2(tty_fd, 0)
                finally:
                    if tty_fd != 0:
                        os.close(tty_fd)

        et_cmd = [
            str(et_bin),
            f"--terminal-path={etterminal_bin}",
            f"--serverfifo={fifo_path}",
            f"--logdir={log_dir}",
            "--no-ssh-config",
            "--logtostdout",
            "--verbose=1",
            f"127.0.0.1:{port}",
        ]

        try:
            self.proc = subprocess.Popen(
                et_cmd,
                stdin=slave_fd,
                stdout=slave_fd,
                stderr=slave_fd,
                env=env,
                close_fds=True,
                preexec_fn=_setup_slave,
            )
        finally:
            os.close(slave_fd)

        self.master_fd = master_fd
        flags = fcntl.fcntl(self.master_fd, fcntl.F_GETFL)
        fcntl.fcntl(self.master_fd, fcntl.F_SETFL, flags | os.O_NONBLOCK)

    def pump(self, timeout: float) -> str:
        buf = ""
        end = time.monotonic() + timeout
        while True:
            remaining = max(0.0, end - time.monotonic())
            r, _, _ = select.select([self.master_fd], [], [], remaining)
            if not r:
                break
            try:
                chunk = os.read(self.master_fd, 4096)
                if not chunk:
                    break
                buf += chunk.decode("utf-8", "replace")
            except OSError:
                break
            if time.monotonic() >= end:
                break
        self.accumulated += buf
        return buf

    def wait_for_echo(self, marker: str, timeout: float = 30.0) -> None:
        assert self.proc is not None
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            os.write(self.master_fd, f"echo {marker}\n".encode())
            self.pump(0.4)
            if line_is_exactly(self.accumulated, marker):
                return
            if self.proc.poll() is not None:
                fail(
                    f"{self.name} exited unexpectedly with code {self.proc.returncode}; "
                    f"output={self.accumulated[-800:]!r}"
                )
        fail(
            f"{self.name} timed out waiting for marker {marker!r}; "
            f"output={self.accumulated[-800:]!r}"
        )

    def close(self) -> None:
        if self.master_fd >= 0 and self.proc is not None and self.proc.poll() is None:
            try:
                os.write(self.master_fd, b"exit\n")
            except OSError:
                pass
            deadline = time.monotonic() + 2.0
            while time.monotonic() < deadline and self.proc.poll() is None:
                self.pump(0.1)
        if self.master_fd >= 0:
            try:
                os.close(self.master_fd)
            except OSError:
                pass
            self.master_fd = -1
        if self.proc is not None and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                try:
                    self.proc.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    pass


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Idle CPU usage system test for et, etserver, and etterminal"
    )
    parser.add_argument(
        "--et",
        type=Path,
        default=Path("build/et"),
        help="Path to et client binary",
    )
    parser.add_argument(
        "--etserver",
        type=Path,
        default=Path("build/etserver"),
        help="Path to etserver binary",
    )
    parser.add_argument(
        "--etterminal",
        type=Path,
        default=Path("build/etterminal"),
        help="Path to etterminal binary",
    )
    parser.add_argument(
        "--idle-seconds",
        type=float,
        default=DEFAULT_IDLE_SECONDS,
        help="Duration of the idle measurement window in seconds",
    )
    parser.add_argument(
        "--max-cpu-ratio",
        type=float,
        default=DEFAULT_MAX_CPU_RATIO,
        help="Maximum allowed CPU time / wall time ratio per process while idle",
    )
    return parser.parse_args()


def main() -> None:
    if sys.platform.startswith("win"):
        skip("PTY idle CPU system test only supported on Unix")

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

    port = get_free_port()

    with tempfile.TemporaryDirectory(prefix="et_idle_cpu_") as temp_dir:
        temp_path = Path(temp_dir)
        fifo_path = temp_path / "etserver.fifo"
        log_dir = temp_path / "logs"
        log_dir.mkdir(parents=True, exist_ok=True)
        server_log = temp_path / "etserver.log"

        bin_dir = temp_path / "bin"
        bin_dir.mkdir(parents=True, exist_ok=True)
        ssh_shim = bin_dir / "ssh"
        ssh_shim.write_text(
            "#!/bin/sh\n"
            "for last; do :; done\n"
            'exec /bin/sh -c "$last"\n',
            encoding="utf-8",
        )
        ssh_shim.chmod(0o755)

        server_proc: subprocess.Popen | None = None
        clients: list[EtPtyClient] = []
        server_log_file = server_log.open("w", encoding="utf-8")

        try:
            server_cmd = [
                str(etserver_bin),
                f"--port={port}",
                "--bindip=127.0.0.1",
                f"--serverfifo={fifo_path}",
                "-l",
                str(log_dir),
                "--logtostdout",
                "--telemetry=false",
                "--verbose=1",
            ]
            server_proc = subprocess.Popen(
                server_cmd,
                stdout=server_log_file,
                stderr=subprocess.STDOUT,
                start_new_session=True,
            )

            server_ready = False
            deadline = time.monotonic() + 10.0
            while time.monotonic() < deadline:
                if server_proc.poll() is not None:
                    fail(
                        f"etserver exited {server_proc.returncode} during startup\n"
                        + server_log.read_text(encoding="utf-8", errors="replace")
                    )
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                        server_ready = True
                        break
                except OSError:
                    time.sleep(0.05)

            if not server_ready:
                fail(f"etserver failed to listen on 127.0.0.1:{port}")

            env = os.environ.copy()
            env["PATH"] = f"{bin_dir}:{env.get('PATH', '')}"
            env["TERM"] = "xterm-256color"
            env["SHELL"] = "/bin/sh"
            env["ET_NO_TELEMETRY"] = "YES"

            # Connect two clients: a normal PTY client and a /dev/tty stdin client.
            pty_client = EtPtyClient(
                name="et[pty]",
                et_bin=et_bin,
                etterminal_bin=etterminal_bin,
                fifo_path=fifo_path,
                log_dir=log_dir / "client_pty",
                port=port,
                env=env,
                use_dev_tty_stdin=False,
            )
            clients.append(pty_client)

            devtty_client = EtPtyClient(
                name="et[/dev/tty]",
                et_bin=et_bin,
                etterminal_bin=etterminal_bin,
                fifo_path=fifo_path,
                log_dir=log_dir / "client_devtty",
                port=port,
                env=env,
                use_dev_tty_stdin=True,
            )
            clients.append(devtty_client)

            pty_client.wait_for_echo("ET_IDLE_READY_PTY")
            devtty_client.wait_for_echo("ET_IDLE_READY_DEVTTY")

            # Let startup traffic and shell prompts settle before measuring.
            for client in clients:
                client.pump(0.25)

            client_pids = {
                pty_client.proc.pid,  # type: ignore[union-attr]
                devtty_client.proc.pid,  # type: ignore[union-attr]
                server_proc.pid,
            }
            monitored: list[tuple[str, int]] = [
                ("etserver", server_proc.pid),
                ("et[pty]", pty_client.proc.pid),  # type: ignore[union-attr]
                ("et[/dev/tty]", devtty_client.proc.pid),  # type: ignore[union-attr]
            ]
            for idx, term_pid in enumerate(find_etterminal_pids(fifo_path, client_pids)):
                monitored.append((f"etterminal[{idx}]", term_pid))

            cpu_before: dict[tuple[str, int], float] = {}
            t0 = time.monotonic()
            for label, pid in monitored:
                cpu_before[(label, pid)] = get_process_cpu_seconds(pid)

            time.sleep(args.idle_seconds)

            t1 = time.monotonic()
            elapsed = t1 - t0
            violations: list[str] = []

            for label, pid in monitored:
                try:
                    cpu_after = get_process_cpu_seconds(pid)
                except (OSError, subprocess.SubprocessError, ValueError) as exc:
                    fail(f"{label} (pid={pid}) could not be sampled after idle: {exc}")
                delta = max(0.0, cpu_after - cpu_before[(label, pid)])
                ratio = delta / elapsed
                print(
                    f"idle cpu: {label} (pid={pid}) delta={delta:.3f}s "
                    f"over {elapsed:.2f}s ({ratio * 100.0:.1f}%)",
                    flush=True,
                )
                if ratio > args.max_cpu_ratio:
                    violations.append(
                        f"{label} (pid={pid}) used {ratio * 100.0:.1f}% CPU "
                        f"({delta:.3f}s / {elapsed:.2f}s), limit is "
                        f"{args.max_cpu_ratio * 100.0:.1f}%"
                    )

            if server_proc.poll() is not None:
                fail(f"etserver exited unexpectedly during idle ({server_proc.returncode})")
            for client in clients:
                assert client.proc is not None
                if client.proc.poll() is not None:
                    fail(
                        f"{client.name} exited unexpectedly during idle "
                        f"({client.proc.returncode})"
                    )

            if violations:
                fail("Idle CPU threshold exceeded:\n  " + "\n  ".join(violations))

            # Confirm both sessions still accept input after idling.
            pty_client.wait_for_echo("ET_IDLE_AFTER_PTY", timeout=10.0)
            devtty_client.wait_for_echo("ET_IDLE_AFTER_DEVTTY", timeout=10.0)

            print("PASS: etserver, et, and etterminal stayed idle with low CPU", flush=True)
        finally:
            for client in clients:
                client.close()
            for term_pid in find_etterminal_pids(fifo_path, set()):
                try:
                    os.kill(term_pid, signal.SIGTERM)
                except OSError:
                    pass
            server_log_file.close()
            if server_proc is not None and server_proc.poll() is None:
                try:
                    os.killpg(server_proc.pid, signal.SIGTERM)
                except OSError:
                    server_proc.terminate()
                try:
                    server_proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    try:
                        os.killpg(server_proc.pid, signal.SIGKILL)
                    except OSError:
                        server_proc.kill()
                    server_proc.wait(timeout=3)


if __name__ == "__main__":
    main()
