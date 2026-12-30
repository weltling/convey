# Copyright (c) 2019-2027 Anatol Belski
# SPDX-License-Identifier: BSD-2-Clause

import contextlib
import errno
import fcntl
import os
from pathlib import Path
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
import unittest


TIMEOUT = 5
EXE = Path(sys.argv.pop(1)).resolve()


@contextlib.contextmanager
def convey(*args, stdin=subprocess.PIPE, cwd=None, controlling_terminal=False):
    with subprocess.Popen(
        [EXE, *args], stdin=stdin, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        cwd=cwd, preexec_fn=attach_terminal if controlling_terminal else None,
    ) as proc:
        try:
            yield proc
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait(TIMEOUT)


def attach_terminal():
    os.setsid()
    fcntl.ioctl(0, termios.TIOCSCTTY, 0)


def tcp_listener(host="127.0.0.1", family=socket.AF_INET):
    listener = socket.create_server((host, 0), family=family)
    listener.settimeout(TIMEOUT)
    return listener


def unix_listener(path):
    listener = socket.socket(socket.AF_UNIX)
    try:
        listener.bind(str(path))
        listener.listen()
        listener.settimeout(TIMEOUT)
        return listener
    except OSError:
        listener.close()
        raise


def read_bytes(fd, length):
    result = bytearray()
    deadline = time.monotonic() + TIMEOUT
    while len(result) < length:
        if not select.select([fd], [], [], max(0, deadline - time.monotonic()))[0]:
            raise TimeoutError(f"Read {result!r}, expected {length} bytes")
        chunk = os.read(fd, length - len(result))
        if not chunk:
            break
        result.extend(chunk)
    return bytes(result)


def send_input(proc, data):
    proc.stdin.write(data)
    proc.stdin.flush()


@contextlib.contextmanager
def connect_tcp(host, port):
    deadline = time.monotonic() + TIMEOUT
    while True:
        try:
            peer = socket.create_connection((host, port), max(0.01, deadline - time.monotonic()))
            break
        except ConnectionRefusedError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.01)
    with peer:
        yield peer


@contextlib.contextmanager
def connect_unix(path):
    with socket.socket(socket.AF_UNIX) as peer:
        deadline = time.monotonic() + TIMEOUT
        while True:
            try:
                peer.connect(str(path))
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.01)
        yield peer


class LinuxIntegration(unittest.TestCase):
    def assert_output(self, stream, expected):
        self.assertEqual(read_bytes(stream.fileno(), len(expected)), expected)

    def test_tcp_round_trip(self):
        with tcp_listener() as listener:
            port = listener.getsockname()[1]
            with convey(f"tcp:localhost:{port}") as proc, listener.accept()[0] as peer:
                tx = b"input\r\n"
                proc.stdin.write(tx)
                proc.stdin.close()
                self.assertEqual(read_bytes(peer.fileno(), len(tx)), tx)

                rx = b"boot\x00\r\n\xff"
                peer.sendall(rx)
                peer.shutdown(socket.SHUT_WR)
                self.assertEqual(read_bytes(proc.stdout.fileno(), len(rx)), rx)
                self.assertEqual(proc.wait(TIMEOUT), 0)

    def test_unix_wait_reconnect_and_log(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "peer.sock"
            log = Path(directory) / "receive.log"
            log.write_bytes(b"old\n")
            endpoint = f"unix:{path}"
            with convey("--wait", "--reconnect", "--read-only", "--log-recv", str(log),
                        "--log-append", endpoint) as proc:
                notice = f"convey: waiting for '{endpoint}'\n".encode()
                self.assertEqual(read_bytes(proc.stderr.fileno(), len(notice)), notice)
                with unix_listener(path) as listener, listener.accept()[0] as peer:
                    peer.sendall(b"first\r")
                    self.assertEqual(read_bytes(proc.stdout.fileno(), 6), b"first\r")
                    listener.close()
                    path.unlink()

                notice = b"convey: reconnecting...\n"
                self.assertEqual(read_bytes(proc.stderr.fileno(), len(notice)), notice)
                with unix_listener(path) as listener, listener.accept()[0] as peer:
                    notice = b"convey: reconnected\n"
                    self.assertEqual(read_bytes(proc.stderr.fileno(), len(notice)), notice)
                    proc.stdin.write(b"do not forward\x01?")
                    proc.stdin.flush()
                    menu = subprocess.check_output([EXE, "--help-keys"])
                    self.assertEqual(read_bytes(proc.stderr.fileno(), len(menu)), menu)
                    peer.settimeout(0.2)
                    with self.assertRaises(socket.timeout):
                        peer.recv(1)
                    peer.sendall(b"second\x00\n")
                    self.assertEqual(read_bytes(proc.stdout.fileno(), 8), b"second\x00\n")
                    proc.stdin.write(b"\x01q")
                    proc.stdin.flush()
                    self.assertEqual(proc.wait(TIMEOUT), 0)

            self.assertEqual(log.read_bytes(), b"old\nfirst\rsecond\x00\n")

    def test_poll_missing_endpoint_expires(self):
        with tempfile.TemporaryDirectory() as directory:
            endpoint = f"unix:{Path(directory) / 'missing.sock'}"
            with convey("--poll", "0.5", endpoint) as proc:
                _, err = proc.communicate(timeout=TIMEOUT)
                self.assertEqual(proc.returncode, 1)
                self.assertIn(b"waiting for", err)
                self.assertIn(b"could not connect", err)

    def test_reconnect_stops_after_retry_limit(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "peer.sock"
            with unix_listener(path) as listener, convey("--reconnect", "--max-retries", "1", f"unix:{path}") as proc:
                with listener.accept()[0] as peer:
                    peer.sendall(b"ready")
                    self.assertEqual(read_bytes(proc.stdout.fileno(), 5), b"ready")
                    listener.close()
                    path.unlink()
                _, err = proc.communicate(timeout=TIMEOUT)
                self.assertEqual(proc.returncode, 1)
                self.assertIn(b"reconnecting...", err)
                self.assertIn(b"could not connect", err)

    def test_restores_terminal_after_quit_or_signal(self):
        for stop in ("command", "signal"):
            with self.subTest(stop=stop), tcp_listener() as listener:
                master, slave = pty.openpty()
                try:
                    original = termios.tcgetattr(slave)
                    port = listener.getsockname()[1]
                    with convey(f"tcp:127.0.0.1:{port}", stdin=slave) as proc, listener.accept()[0] as peer:
                        deadline = time.monotonic() + TIMEOUT
                        while termios.tcgetattr(slave)[3] & termios.ICANON:
                            self.assertLess(time.monotonic(), deadline, "Terminal never entered raw mode")
                            time.sleep(0.01)
                        os.write(master, b"X\x03")
                        self.assertEqual(read_bytes(peer.fileno(), 2), b"X\x03")
                        if stop == "command":
                            os.write(master, b"\x01q")
                            expected = 0
                        else:
                            proc.send_signal(signal.SIGTERM)
                            expected = 128 + signal.SIGTERM
                        self.assertEqual(proc.wait(TIMEOUT), expected)
                        self.assertEqual(termios.tcgetattr(slave), original)
                finally:
                    os.close(master)
                    os.close(slave)

    def test_ctrl_c_restores_controlling_terminal_with_no_xterm(self):
        with tcp_listener() as listener:
            master, slave = pty.openpty()
            try:
                settings = termios.tcgetattr(slave)
                settings[3] |= termios.ICANON | termios.ISIG
                settings[6][termios.VINTR] = b"\x03"
                termios.tcsetattr(slave, termios.TCSANOW, settings)
                original = termios.tcgetattr(slave)
                endpoint = f"tcp:127.0.0.1:{listener.getsockname()[1]}"
                with convey("--no-xterm", endpoint, stdin=slave, controlling_terminal=True) as proc:
                    with listener.accept()[0] as peer:
                        self.assert_output(proc.stderr, b"convey: press Ctrl+A then ? for the list of commands\n")
                        os.write(master, b"A")
                        self.assert_output(peer, b"A")
                        os.write(master, b"\x03")
                        self.assertEqual(proc.wait(TIMEOUT), 128 + signal.SIGINT)
                        self.assertEqual(read_bytes(peer.fileno(), 1), b"")
                self.assertEqual(termios.tcgetattr(slave), original)
            finally:
                os.close(master)
                os.close(slave)

    def test_unix_listener_owns_only_its_socket_path(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "peer.sock"
            path.write_text("keep")
            endpoint = f"unix-listen:{path}"
            with convey(endpoint) as proc:
                self.assertEqual(proc.wait(TIMEOUT), 1)
                self.assertEqual(path.read_text(), "keep")
            path.unlink()
            with convey("--reconnect", endpoint) as proc:
                for text in (b"first", b"second"):
                    with connect_unix(path) as peer:
                        peer.sendall(text)
                        self.assertEqual(read_bytes(proc.stdout.fileno(), len(text)), text)
                proc.send_signal(signal.SIGTERM)
                self.assertEqual(proc.wait(TIMEOUT), 128 + signal.SIGTERM)
            self.assertFalse(path.exists())

    def test_unix_listener_leaves_replacement_file_on_exit(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "peer.sock"
            original = Path(directory) / "original.sock"
            with convey(f"unix-listen:{path}") as proc, connect_unix(path) as peer:
                path.rename(original)
                path.write_bytes(b"replacement")
                peer.sendall(b"still connected")
                self.assert_output(proc.stdout, b"still connected")
                send_input(proc, b"\x01q")
                self.assertEqual(proc.wait(TIMEOUT), 0)
            self.assertEqual(path.read_bytes(), b"replacement")

    def test_tcp_listener(self):
        with tcp_listener() as reserved:
            port = reserved.getsockname()[1]
        with convey(f"tcp-listen:{port}") as proc:
            deadline = time.monotonic() + TIMEOUT
            while True:
                try:
                    peer = socket.create_connection(("127.0.0.1", port), TIMEOUT)
                    break
                except ConnectionRefusedError:
                    if time.monotonic() >= deadline:
                        raise
                    time.sleep(0.01)
            with peer:
                peer.sendall(b"ping")
                self.assertEqual(read_bytes(proc.stdout.fileno(), 4), b"ping")
            self.assertEqual(proc.wait(TIMEOUT), 0)

    def test_tcp_listener_reconnect_preserves_elapsed_clock_and_raw_log(self):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "receive.log"
            with tcp_listener() as reserved:
                port = reserved.getsockname()[1]
            with convey("--reconnect", "--timestamp-mode", "elapsed", "--log-recv", str(log),
                        f"tcp-listen:{port}") as proc:
                def elapsed(peer, payload, received):
                    peer.sendall(payload)
                    line = read_bytes(proc.stdout.fileno(), len(b"[+00:00:00] ") + len(received))
                    match = re.fullmatch(rb"\[\+(\d\d):(\d\d):(\d\d)\] " + re.escape(received), line)
                    self.assertIsNotNone(match, line)
                    hours, minutes, seconds = map(int, match.groups())
                    return hours * 3600 + minutes * 60 + seconds

                with connect_tcp("127.0.0.1", port) as first:
                    time.sleep(2.05)
                    before = elapsed(first, b"before\r", b"before\r\n")
                    self.assertGreaterEqual(before, 2)

                with connect_tcp("127.0.0.1", port) as second:
                    self.assert_output(proc.stderr, b"convey: reconnecting...\nconvey: reconnected\n")
                    self.assertGreaterEqual(elapsed(second, b"after\n", b"after\n"), before)
                    send_input(proc, b"\x01q")
                    self.assertEqual(proc.wait(TIMEOUT), 0)
            self.assertEqual(log.read_bytes(), b"before\rafter\n")

    def test_ipv6_client_and_listener_round_trip(self):
        try:
            listener = tcp_listener("::1", socket.AF_INET6)
        except OSError as error:
            if error.errno in (errno.EAFNOSUPPORT, errno.EADDRNOTAVAIL, errno.EPROTONOSUPPORT):
                self.skipTest("IPv6 loopback is unavailable")
            raise

        with listener:
            port = listener.getsockname()[1]
            with convey(f"tcp:[::1]:{port}") as proc, listener.accept()[0] as peer:
                send_input(proc, b"client\xff")
                self.assert_output(peer, b"client\xff")
                peer.sendall(b"server\x00")
                self.assert_output(proc.stdout, b"server\x00")
                peer.shutdown(socket.SHUT_WR)
                self.assertEqual(proc.wait(TIMEOUT), 0)

        with tcp_listener("::1", socket.AF_INET6) as reserved:
            port = reserved.getsockname()[1]
        with convey(f"tcp-listen:{port}") as proc, connect_tcp("::1", port) as peer:
            send_input(proc, b"listener\x00")
            self.assert_output(peer, b"listener\x00")
            peer.sendall(b"peer\xff")
            self.assert_output(proc.stdout, b"peer\xff")
            peer.shutdown(socket.SHUT_WR)
            self.assertEqual(proc.wait(TIMEOUT), 0)

    def test_raw_relay(self):
        with tempfile.TemporaryDirectory() as directory, tcp_listener() as backend:
            path = Path(directory) / "relay.sock"
            port = backend.getsockname()[1]
            with convey("--relay", f"unix-listen:{path}", f"tcp:127.0.0.1:{port}") as proc:
                with connect_unix(path) as a, backend.accept()[0] as b:
                    a.sendall(b"\0x\r\n")
                    self.assertEqual(read_bytes(b.fileno(), 4), b"\0x\r\n")
                    b.sendall(b"\xffy\r")
                    self.assertEqual(read_bytes(a.fileno(), 3), b"\xffy\r")
                    a.shutdown(socket.SHUT_WR)
                    self.assertEqual(read_bytes(b.fileno(), 1), b"")
                    self.assertEqual(proc.wait(TIMEOUT), 1)
            self.assertFalse(path.exists())

    def test_serial_device(self):
        master, slave = pty.openpty()
        try:
            speed = "250000" if sys.platform.startswith("linux") else "115200"
            with convey("--baud", speed, "--flow-control", "XON/XOFF", os.ttyname(slave)) as proc:
                deadline = time.monotonic() + TIMEOUT
                while termios.tcgetattr(slave)[3] & termios.ICANON:
                    self.assertLess(time.monotonic(), deadline, "Serial device was not configured")
                    time.sleep(0.01)
                proc.stdin.write(b"payload\r")
                proc.stdin.flush()
                self.assertEqual(read_bytes(master, 8), b"payload\r")
                os.write(master, b"reply\n")
                self.assertEqual(read_bytes(proc.stdout.fileno(), 6), b"reply\n")
                proc.stdin.write(b"\x01q")
                proc.stdin.flush()
                self.assertEqual(proc.wait(TIMEOUT), 0)
        finally:
            os.close(master)
            os.close(slave)

    def test_pattern_match_reply_and_raw_logs(self):
        with tempfile.TemporaryDirectory() as directory, tcp_listener() as listener:
            port = listener.getsockname()[1]
            rx = Path(directory) / "rx"
            tx = Path(directory) / "tx"
            log = Path(directory) / "log"
            with convey("--send-init", "hello\\r", "--expect", "prompt>", "--reply", "go\\r",
                        "--exit-on", "READY", "--exit-timeout", "3", "--log", str(log),
                        "--log-recv", str(rx), "--log-send", str(tx), f"tcp:127.0.0.1:{port}") as proc:
                with listener.accept()[0] as peer:
                    self.assertEqual(read_bytes(peer.fileno(), 6), b"hello\r")
                    peer.sendall(b"pro")
                    self.assertEqual(read_bytes(proc.stdout.fileno(), 3), b"pro")
                    peer.sendall(b"mpt>")
                    self.assertEqual(read_bytes(peer.fileno(), 3), b"go\r")
                    peer.sendall(b"READY\r\n")
                    self.assertEqual(proc.wait(TIMEOUT), 0)
            self.assertEqual(rx.read_bytes(), b"prompt>READY\r\n")
            self.assertEqual(tx.read_bytes(), b"hello\rgo\r")
            self.assertIn(b"> hello\r", log.read_bytes())
            self.assertIn(b"< READY\r\n", log.read_bytes())

    def test_expect_steps_are_ordered_and_completion_clears_deadline(self):
        with tcp_listener() as listener:
            endpoint = f"tcp:127.0.0.1:{listener.getsockname()[1]}"
            with convey("--expect", "login:", "--reply", r"user\r", "--expect", "Password:",
                        "--reply", r"secret\x00", "--expect-timeout", "2", endpoint) as proc:
                with listener.accept()[0] as peer:
                    peer.sendall(b"Password:\nlo")
                    self.assert_output(proc.stdout, b"Password:\nlo")
                    peer.settimeout(0.1)
                    with self.assertRaises(socket.timeout):
                        peer.recv(1)
                    peer.sendall(b"gin:")
                    self.assert_output(peer, b"user\r")
                    peer.sendall(b"Password:")
                    self.assert_output(peer, b"secret\x00")
                    self.assert_output(proc.stderr, b"convey: expect sequence complete\n")
                    peer.settimeout(2.1)
                    with self.assertRaises(socket.timeout):
                        peer.recv(1)
                    send_input(proc, b"\x01q")
                    self.assertEqual(proc.wait(TIMEOUT), 0)

    def test_expect_timeout_after_partial_sequence(self):
        with tcp_listener() as listener:
            endpoint = f"tcp:127.0.0.1:{listener.getsockname()[1]}"
            with convey("--expect", "login:", "--reply", r"user\r", "--expect", "Password:",
                        "--reply", "secret", "--expect-timeout", "2", endpoint) as proc:
                with listener.accept()[0] as peer:
                    peer.sendall(b"login:")
                    self.assert_output(peer, b"user\r")
                    peer.sendall(b"Pass")
                    self.assertEqual(proc.wait(TIMEOUT), 2)
                    self.assertIn(b"--expect sequence timed out", proc.stderr.read())
                    self.assertEqual(read_bytes(peer.fileno(), 1), b"")

    def test_read_only_blocks_all_send_paths_but_matches_prompts(self):
        with tempfile.TemporaryDirectory() as directory, tcp_listener() as listener:
            path = Path(directory) / "upload"
            path.write_bytes(b"file")
            tx = Path(directory) / "outgoing.log"
            endpoint = f"tcp:127.0.0.1:{listener.getsockname()[1]}"
            with convey("--read-only", "--send-file", str(path), "--send-init", "init",
                        "--expect", "prompt>", "--reply", "reply", "--log-send", str(tx),
                        endpoint) as proc, listener.accept()[0] as peer:
                blocked = b"convey: cannot send a file in read only mode\n"
                self.assert_output(proc.stderr, blocked)
                send_input(proc, b"typed\x01x")
                self.assert_output(proc.stderr, blocked)
                peer.sendall(b"prompt>")
                self.assert_output(proc.stderr, b"convey: expect sequence complete\n")
                self.assert_output(proc.stdout, b"prompt>")
                send_input(proc, b"\x01q")
                self.assertEqual(proc.wait(TIMEOUT), 0)
                self.assertEqual(read_bytes(peer.fileno(), 1), b"")
            self.assertEqual(tx.read_bytes(), b"")

    def test_log_alias_conflict_leaves_existing_bytes_intact(self):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "session.log"
            alias = Path(directory) / "alias.log"
            log.write_bytes(b"previous session\n")
            os.link(log, alias)
            with convey("--log", str(log), "--log-recv", str(alias), "tcp:127.0.0.1:1") as proc:
                _, err = proc.communicate(timeout=TIMEOUT)
                self.assertEqual(proc.returncode, 1)
                self.assertIn(b"log options must each use a different file", err)
            self.assertEqual(log.read_bytes(), b"previous session\n")

    @unittest.skipUnless(sys.platform.startswith("linux") and Path("/dev/full").exists(), "requires /dev/full")
    def test_receive_log_write_failure_stops_even_with_reconnect(self):
        with tcp_listener() as listener:
            endpoint = f"tcp:127.0.0.1:{listener.getsockname()[1]}"
            with convey("--reconnect", "--log-recv", "/dev/full", endpoint) as proc:
                with listener.accept()[0] as peer:
                    peer.sendall(b"must be logged")
                    out, err = proc.communicate(timeout=TIMEOUT)
                    self.assertEqual(proc.returncode, 1)
                    self.assertEqual(out, b"")
                    self.assertIn(b"write receive log", err)
                    self.assertNotIn(b"reconnecting", err)

    def test_runtime_logging_creates_a_log_and_preserves_it_across_toggles(self):
        with tempfile.TemporaryDirectory() as directory, tcp_listener() as listener:
            endpoint = f"tcp:127.0.0.1:{listener.getsockname()[1]}"
            with convey(endpoint, cwd=directory) as proc, listener.accept()[0] as peer:
                peer.sendall(b"before\n")
                self.assert_output(proc.stdout, b"before\n")
                send_input(proc, b"\x01l")
                notice = b"convey: logging to convey-00000000-000000.log\n"
                self.assertRegex(read_bytes(proc.stderr.fileno(), len(notice)),
                                 rb"^convey: logging to convey-\d{8}-\d{6}\.log\n$")

                for state, data in ((None, b"logged\r\n"), (b"off", b"hidden\n"), (b"on", b"again\x00\n")):
                    if state:
                        send_input(proc, b"\x01l")
                        self.assert_output(proc.stderr, b"convey: logging " + state + b"\n")
                    peer.sendall(data)
                    self.assert_output(proc.stdout, data)
                send_input(proc, b"outgoing")
                self.assert_output(peer, b"outgoing")
                peer.shutdown(socket.SHUT_WR)
                self.assertEqual(proc.wait(TIMEOUT), 0)
            logs = list(Path(directory).glob("convey-*.log"))
            self.assertEqual(len(logs), 1)
            data = logs[0].read_bytes()
            self.assertTrue(data.startswith(b"< "))
            received, marker, sent = data.partition(b"> ")
            self.assertEqual(marker, b"> ")
            self.assertEqual(received.replace(b"< ", b""), b"logged\r\nagain\x00\n")
            self.assertEqual(sent.replace(b"> ", b""), b"outgoing")

    def test_custom_timestamps_restore_without_changing_raw_log(self):
        with tempfile.TemporaryDirectory() as directory, tcp_listener() as listener:
            log = Path(directory) / "raw.log"
            endpoint = f"tcp:127.0.0.1:{listener.getsockname()[1]}"
            with convey("--timestamps=%Y %% local", "--log-recv", str(log), endpoint) as proc:
                with listener.accept()[0] as peer:
                    for enabled, text in ((True, b"first"), (False, b"second"), (True, b"third")):
                        if text != b"first":
                            send_input(proc, b"\x01t")
                            state = b"on" if enabled else b"off"
                            self.assert_output(proc.stderr, b"convey: timestamps " + state + b"\n")
                        peer.sendall(text + b"\n")
                        if enabled:
                            line = read_bytes(proc.stdout.fileno(), len(b"[0000 % local] ") + len(text) + 1)
                            self.assertRegex(line, rb"^\[\d{4} % local\] " + text + rb"\n$")
                        else:
                            self.assert_output(proc.stdout, text + b"\n")
                    peer.shutdown(socket.SHUT_WR)
                    self.assertEqual(proc.wait(TIMEOUT), 0)
            self.assertEqual(log.read_bytes(), b"first\nsecond\nthird\n")

    def test_missing_marker_does_not_pass(self):
        for timeout in (False, True):
            with self.subTest(timeout=timeout), tcp_listener() as listener:
                port = listener.getsockname()[1]
                with convey("--exit-on", "READY", "--exit-timeout", "1", f"tcp:127.0.0.1:{port}") as proc:
                    with listener.accept()[0] as peer:
                        peer.sendall(b"starting\n")
                        self.assertEqual(read_bytes(proc.stdout.fileno(), 9), b"starting\n")
                        if not timeout:
                            peer.shutdown(socket.SHUT_WR)
                        self.assertEqual(proc.wait(TIMEOUT), 2 if timeout else 1)

    def test_marker_deadline_includes_startup_wait(self):
        with tempfile.TemporaryDirectory() as directory:
            endpoint = f"unix:{Path(directory) / 'missing.sock'}"
            with convey("--wait", "--exit-on", "READY", "--exit-timeout", "1", endpoint) as proc:
                _, err = proc.communicate(timeout=TIMEOUT)
                self.assertEqual(proc.returncode, 2)
                self.assertIn(b"--exit-on timed out", err)

    def test_timestamps_hex_and_custom_escape(self):
        with tcp_listener() as listener:
            port = listener.getsockname()[1]
            with convey("--timestamps=iso8601", "--escape", "^]", f"tcp:127.0.0.1:{port}") as proc:
                with listener.accept()[0] as peer:
                    peer.sendall(b"hello\r")
                    line = read_bytes(proc.stdout.fileno(), len(b"[2026-01-01T00:00:00+00:00] hello\r\n"))
                    self.assertRegex(line, rb"^\[\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d[+-]\d\d:\d\d\] hello\r\n$")
                    proc.stdin.write(b"\x1dt\x1dh")
                    proc.stdin.flush()
                    status = b"convey: timestamps off\nconvey: hex on\n"
                    self.assertEqual(read_bytes(proc.stderr.fileno(), len(status)), status)
                    peer.sendall(b"\nZ")
                    self.assertRegex(read_bytes(proc.stdout.fileno(), 64), rb"00000000  0a 5a +\|\.Z\|\n")
                    proc.stdin.write(b"\x1dq")
                    proc.stdin.flush()
                    self.assertEqual(proc.wait(TIMEOUT), 0)

    def test_send_file_and_line_translation(self):
        with tempfile.TemporaryDirectory() as directory, tcp_listener() as listener:
            path = Path(directory) / "data"
            path.write_bytes(b"one\ntwo\n")
            port = listener.getsockname()[1]
            with convey("--send-file", str(path), "--send-delay", "10", "--crlf",
                        f"tcp:127.0.0.1:{port}") as proc, listener.accept()[0] as peer:
                self.assertEqual(read_bytes(peer.fileno(), 10), b"one\r\ntwo\r\n")
                proc.stdin.write(b"next\n")
                proc.stdin.flush()
                self.assertEqual(read_bytes(peer.fileno(), 6), b"next\r\n")
                peer.shutdown(socket.SHUT_WR)
                self.assertEqual(proc.wait(TIMEOUT), 0)

    def test_menu_file_prompt_can_cancel_then_send_binary_data(self):
        with tempfile.TemporaryDirectory() as directory, tcp_listener() as listener:
            path = Path(directory) / "file with spaces"
            payload = b"binary\x00\xff\r\n"
            path.write_bytes(payload)
            endpoint = f"tcp:127.0.0.1:{listener.getsockname()[1]}"
            master, slave = pty.openpty()
            try:
                with convey(endpoint, stdin=slave) as proc, listener.accept()[0] as peer:
                    self.assert_output(proc.stderr, b"convey: press Ctrl+A then ? for the list of commands\n")
                    os.write(master, b"\x01x")
                    self.assert_output(proc.stderr, b"\nsend file: ")
                    os.write(master, b"\x1b")
                    self.assert_output(proc.stderr, b"\nconvey: file prompt canceled\n")
                    os.write(master, b"\x01x")
                    self.assert_output(proc.stderr, b"\nsend file: ")
                    os.write(master, os.fsencode(path) + b"\r")
                    self.assert_output(peer, payload)
                    os.write(master, b"\x01q")
                    self.assertEqual(proc.wait(TIMEOUT), 0)
                    self.assertEqual(read_bytes(peer.fileno(), 1), b"")
            finally:
                os.close(master)
                os.close(slave)

    def test_file_send_cancels_on_reconnect(self):
        with tempfile.TemporaryDirectory() as directory, tcp_listener() as listener:
            path = Path(directory) / "data"
            path.write_bytes(b"one\ntwo\n")
            port = listener.getsockname()[1]
            with convey("--send-file", str(path), "--send-delay", "500", "--reconnect",
                        f"tcp:127.0.0.1:{port}") as proc:
                with listener.accept()[0] as first:
                    self.assertEqual(read_bytes(first.fileno(), 4), b"one\n")
                with listener.accept()[0] as second:
                    second.settimeout(0.75)
                    with self.assertRaises(socket.timeout):
                        second.recv(1)
                    proc.stdin.write(b"\x01q")
                    proc.stdin.flush()
                    _, err = proc.communicate(timeout=TIMEOUT)
                    self.assertEqual(proc.returncode, 0)
                    self.assertIn(b"send canceled", err)


if __name__ == "__main__":
    unittest.main(verbosity=2)
