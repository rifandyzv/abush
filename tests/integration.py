"""Exercise the attach client against real PTYs in an isolated runtime directory."""

import contextlib
import errno
import fcntl
import os
from pathlib import Path
import pty
import re
import select
import shlex
import shutil
import signal
import socket as unix_socket
import struct
import subprocess
import sys
import tempfile
import termios
import time


class Client:
    def __init__(self, command, rows=12, cols=100):
        env = dict(os.environ, TERM="xterm-256color")
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.execvpe(command[0], command, env)
        self.output = bytearray()
        self.resize(rows, cols)

    def resize(self, rows, cols):
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

    def send(self, data):
        if isinstance(data, str):
            data = data.encode()
        os.write(self.fd, data)

    def expect(self, pattern, timeout=10):
        deadline = time.monotonic() + timeout
        while True:
            match = re.search(pattern, self.output)
            if match is not None:
                groups = match.groups()
                del self.output[:match.end()]
                return groups
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise AssertionError(f"missing {pattern!r} in {self.output[-2400:]!r}")
            if not select.select([self.fd], [], [], remaining)[0]:
                continue
            try:
                data = os.read(self.fd, 65536)
            except OSError as error:
                if error.errno != errno.EIO:
                    raise
                data = b""
            if not data:
                raise AssertionError(f"client exited waiting for {pattern!r}: {self.output[-2400:]!r}")
            self.output.extend(data)

    def wait(self, timeout=10):
        deadline = time.monotonic() + timeout
        while self.pid:
            pid, status = os.waitpid(self.pid, os.WNOHANG)
            if pid:
                self.pid = None
                return os.waitstatus_to_exitcode(status)
            if time.monotonic() >= deadline:
                raise AssertionError("attach client stayed running after disconnect")
            time.sleep(0.02)

    def close(self):
        if self.pid:
            with contextlib.suppress(ProcessLookupError):
                os.kill(self.pid, signal.SIGKILL)
            self.wait()
        if self.fd is not None:
            os.close(self.fd)
            self.fd = None


def wait_for_socket_removal(path):
    deadline = time.monotonic() + 5
    while path.exists():
        if time.monotonic() >= deadline:
            raise AssertionError("server socket remained after shell exit")
        time.sleep(0.02)


def active_after_takeover(first, second):
    # Whichever client claims the session last owns input.
    deadline = time.monotonic() + 5
    while first.pid and second.pid:
        for client in (first, second):
            pid, _ = os.waitpid(client.pid, os.WNOHANG)
            if pid:
                client.pid = None
        if time.monotonic() >= deadline:
            raise AssertionError("simultaneous attaches did not settle on a single client")
        time.sleep(0.02)
    return first if first.pid else second


def exercise(binary, directory, attach=None, history=None):
    clients = []
    socket = directory / f"sshession-{os.getuid()}" / "terminal.sock"
    if attach is None:
        attach = [str(binary), "attach"]
    if history is None:
        history = [str(binary), "history"]

    def connect():
        client = Client(attach)
        clients.append(client)
        return client

    try:
        assert subprocess.run(history, capture_output=True, timeout=5).returncode == 1
        socket.parent.mkdir(mode=0o700)
        with unix_socket.socket(unix_socket.AF_UNIX) as stale:
            stale.bind(str(socket))
        client = active_after_takeover(connect(), connect())
        client.expect(rb"\x1b\[\?25h")
        client.send("exec /bin/bash --noprofile --norc\n")
        client.expect(rb"bash-[0-9.]+[#$]")
        client.send("stty -echo; cd /tmp; saved=kept; printf '\\n%s_%s:%s\\n' SHELL READY \"$$\"\n")
        (shell_pid,) = client.expect(rb"SHELL_READY:(\d+)")

        client.send(
            "sh -c 'printf \"%s_%s:%s\\n\" CHILD READY \"$$\"; "
            "IFS= read -r input; printf \"%s_%s:%s:%s\\n\" CHILD DONE \"$$\" \"$input\"'\n"
        )
        (child_pid,) = client.expect(rb"CHILD_READY:(\d+)")
        client.close()
        client = connect()
        (restored_pid,) = client.expect(rb"CHILD_READY:(\d+)")
        assert restored_pid == child_pid
        client.send("reattached\n")
        (continued_pid,) = client.expect(rb"CHILD_DONE:(\d+):reattached")
        assert continued_pid == child_pid
        client.send("printf '%s_%s:%s:%s:%s\\n' SHELL STATE \"$$\" \"$saved\" \"$PWD\"\n")
        (current_pid,) = client.expect(rb"SHELL_STATE:(\d+):kept:/tmp")
        assert current_pid == shell_pid

        client.send("sleep 60\n")
        time.sleep(0.15)
        client.send(b"\x03")
        client.send("printf '%s_%s\\n' CTRL WORKS\n")
        client.expect(rb"CTRL_WORKS", timeout=5)

        client.send(
            "(sleep 0.4; for ((i=1; i<=1100; i++)); do printf 'record-%04d\\n' \"$i\"; done; "
            "printf '%s_%s\\n' OUTPUT DONE) &\n"
        )
        time.sleep(0.15)
        client.close()
        time.sleep(1)
        client = connect()
        client.expect(rb"OUTPUT_DONE")
        previous = subprocess.check_output(history, timeout=5)
        assert len(previous.splitlines()) == 1000
        assert b"record-0001\n" not in previous and b"record-1000\n" in previous
        assert b"\x1b" not in previous

        if shutil.which("vim"):
            sample = directory / "sample.txt"
            sample.write_text("vim restores this line — 傳\nsecond line\n", encoding="utf-8")
            client.send(f"vim -Nu NONE -i NONE -n {shlex.quote(str(sample))}\n")
            client.expect("vim restores this line — 傳".encode())
            client.close()
            client = connect()
            client.expect("vim restores this line — 傳".encode())
            client.send(":q!\n")
            client.expect(rb"OUTPUT_DONE")
            client.expect(rb"bash-[0-9.]+[#$]")

        if shutil.which("top"):
            client.send("top -s 1\n" if sys.platform == "darwin" else "top -d 1\n")
            client.expect(rb"(?:Tasks|Processes):")
            client.resize(17, 83)
            time.sleep(0.2)
            client.send("q")
            client.expect(rb"bash-[0-9.]+[#$]")
            client.send("stty size\n")
            client.expect(rb"17 83")

        client.send("exit\n")
        client.wait()
        wait_for_socket_removal(socket)
        client = connect()
        client.expect(rb"\x1b\[\?25h")
        client.send("exec /bin/bash --noprofile --norc\n")
        client.expect(rb"bash-[0-9.]+[#$]")
        client.send("printf '%s_%s:%s:%s\\n' SHELL NEW \"$$\" \"${saved-unset}\"\n")
        (new_pid,) = client.expect(rb"SHELL_NEW:(\d+):unset")
        assert new_pid != shell_pid
        client.send("exit\n")
        client.wait()
        wait_for_socket_removal(socket)
    finally:
        if socket.exists():
            cleanup = connect()
            with contextlib.suppress(AssertionError, OSError):
                cleanup.expect(rb"\x1b\[\?25h", timeout=2)
                cleanup.send(b"\x03exit\n")
                cleanup.wait(timeout=2)
        for client in clients:
            client.close()


def exercise_named_sessions(binary, directory):
    clients = []
    runtime = directory / f"sshession-{os.getuid()}"

    def connect(name=None):
        command = [str(binary), "attach"]
        if name is not None:
            command.append(name)
        client = Client(command)
        clients.append(client)
        return client

    def output(*args):
        return subprocess.check_output([binary, *args], timeout=5)

    def seed(client, label):
        client.expect(rb"\x1b\[\?25h")
        client.send("exec /bin/bash --noprofile --norc\n")
        client.expect(rb"bash-[0-9.]+[#$]")
        client.send(
            f"stty -echo; for ((i=1; i<=40; i++)); do printf '%s-line-%02d\\n' {label} \"$i\"; done; "
            f"printf '%s_SCREEN:%s\\n' {label} \"$$\"\n"
        )
        (pid,) = client.expect(label.encode() + rb"_SCREEN:(\d+)")
        return pid

    try:
        assert output("list") == b""
        with unix_socket.socket(unix_socket.AF_UNIX) as stale:
            stale.bind(str(runtime / "session-ops.sock"))
        assert output("list") == b""
        for name in ("../work", "bad name", "_work", "w" * 33, "", "séance"):
            invalid = subprocess.run([binary, "attach", name], capture_output=True, timeout=5)
            assert invalid.returncode == 2 and b"invalid session name" in invalid.stderr
        assert output("list") == b""

        work = connect("work")
        work_pid = seed(work, "WORK")
        work.close()
        work = connect()
        assert work.expect(rb"WORK_SCREEN:(\d+)") == (work_pid,)
        assert output("list") == b"work\n"

        ops = active_after_takeover(connect("ops"), connect("ops"))
        ops_pid = seed(ops, "OPS")
        assert ops_pid != work_pid
        assert output("list") == b"ops\nwork\n"
        work_history = output("history", "work")
        ops_history = output("history", "ops")
        assert b"WORK-line-01\n" in work_history and b"OPS-line-" not in work_history
        assert b"OPS-line-01\n" in ops_history and b"WORK-line-" not in ops_history
        no_default = subprocess.run([binary, "history"], capture_output=True, timeout=5)
        assert no_default.returncode == 1 and b"default" in no_default.stderr
        ops.close()
        ops = connect("ops")
        assert ops.expect(rb"OPS_SCREEN:(\d+)") == (ops_pid,)

        picker = connect()
        picker.expect(rb"1\) ops\r?\n  2\) work")
        picker.expect(rb"Selection: ")
        picker.send("q\n")
        assert picker.wait() == 0
        assert output("list") == b"ops\nwork\n"

        work.close()
        picker = connect()
        picker.expect(rb"Selection: ")
        picker.send("2\n")
        assert picker.expect(rb"WORK_SCREEN:(\d+)") == (work_pid,)
        picker.send("exit\n")
        assert picker.wait() == 0
        wait_for_socket_removal(runtime / "session-work.sock")
        assert output("list") == b"ops\n"
        assert output("history", "ops") == ops_history

        work = connect("work")
        assert seed(work, "WORK") != work_pid
        picker = connect()
        picker.expect(rb"Selection: ")
        picker.send("n\n")
        picker.expect(rb"Session name")
        picker.send("bad name\n")
        picker.expect(rb"Use 1-32 ASCII letters")
        picker.expect(rb"Selection: ")
        picker.send("n\n")
        picker.expect(rb"Session name")
        picker.send("scratch\n")
        seed(picker, "SCRATCH")
        assert output("list") == b"ops\nscratch\nwork\n"

        for client in (picker, work, ops):
            client.send("exit\n")
            assert client.wait() == 0
        assert output("list") == b""
    finally:
        for name in ("ops", "work", "scratch"):
            if (runtime / f"session-{name}.sock").exists():
                cleanup = connect(name)
                with contextlib.suppress(AssertionError, OSError):
                    cleanup.expect(rb"\x1b\[\?25h", timeout=2)
                    cleanup.send(b"exit\n")
                    cleanup.wait(timeout=2)
        for client in clients:
            client.close()


def exercise_wrapper(directory):
    fake_ssh = directory / "ssh"
    fake_ssh.write_text('#!/bin/sh\nprintf \'%s\\n\' "$@"\n')
    fake_ssh.chmod(0o700)
    env = dict(os.environ, PATH=f"{directory}:{os.environ['PATH']}")
    remote = 'exec "$HOME/.local/bin/abush"'
    calls = (
        ([], ["-e", "~", "-t"], "attach"),
        (["attach", "work-2_test"], ["-e", "~", "-t"], "attach work-2_test"),
        (["list"], ["-T"], "list"),
        (["history"], ["-T"], "history"),
        (["history", "ops"], ["-T"], "history ops"),
    )
    invalid_args = (["attach", "bad name"], ["history", "../ops"], ["list", "extra"],
                    ["attach", "séance"], ["attach", "w" * 33], ["attach", ""])
    for shell in ("bash", "zsh"):
        if not shutil.which(shell):
            continue
        command = [shell, "-c", 'source ./abush.sh; abush "$@"', shell]
        for args, flags, action in calls:
            result = subprocess.check_output(
                command + ["workbox", *args], env=env, text=True, timeout=5
            )
            assert result.splitlines() == [*flags, "--", "workbox", f"{remote} {action}"]
        for args in invalid_args:
            result = subprocess.run(command + ["workbox", *args], env=env, capture_output=True, timeout=5)
            assert result.returncode == 2 and result.stdout == b""


def main():
    with tempfile.TemporaryDirectory(prefix="abush-test-", dir="/tmp") as tmp:
        directory = Path(tmp)
        binary = directory / "abush"
        subprocess.run(["make", f"BIN={binary}", f"RUNTIME_ROOT={directory}"], check=True)
        exercise(binary, directory)
        exercise_named_sessions(binary, directory)
        exercise_wrapper(directory)
    print("PTY integration passed")


if __name__ == "__main__":
    main()
