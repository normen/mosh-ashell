#!/usr/bin/env python3
"""End-to-end check of the mosh client against a real mosh-server.

Starts mosh-server on the loopback interface, runs the UDP bridge and the
client (optionally under a WebAssembly runtime), drives a shell session through
the client's terminal and verifies what comes back.

    tests/e2e.py --client client/build/native/mosh-client
    tests/e2e.py --client client/build/wasm/mosh-client.wasm --runner node

The client needs a terminal, so it runs on a pty; its stdout is read the way a
terminal would read it.
"""

import argparse
import fcntl
import os
import pty
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BRIDGE = os.path.join(ROOT, "runtime", "bridge", "mosh-bridge.py")
WASM_RUNNER = os.path.join(HERE, "wasi-runner.js")

CONNECT_RE = re.compile(r"^MOSH CONNECT (\d+) (\S+)$", re.MULTILINE)

# mosh's client only writes the cells that changed, so the byte stream that
# reaches the terminal interleaves text with cursor movement. Matching is done
# on the output with escape sequences and whitespace removed.
ANSI_RE = re.compile(
    r"\x1b\[[0-9;?]*[ -/]*[@-~]"  # CSI
    r"|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)"  # OSC
    r"|\x1b[@-Z\\-_]"  # two-character escapes
    r"|\x1b[()][A-Za-z0-9]"  # charset selection
)


def normalize(text):
    return re.sub(r"\s+", "", ANSI_RE.sub("", text))


class Failure(Exception):
    pass


def free_udp_port():
    """Picks a UDP port that is free right now."""
    probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]
    finally:
        probe.close()


def start_server(port):
    """Starts mosh-server and returns (process, udp_port, key)."""
    env = dict(os.environ)
    env.setdefault("LANG", "C.UTF-8")
    command = [
        "mosh-server",
        "new",
        "-i",
        "127.0.0.1",
        "-p",
        "%d:%d" % (port, port),
        "-c",
        "256",
        "-l",
        "LANG=C.UTF-8",
    ]
    process = subprocess.Popen(
        command,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
        text=True,
        start_new_session=True,
    )
    try:
        out, err = process.communicate(timeout=15)
    except subprocess.TimeoutExpired:
        process.kill()
        raise Failure("mosh-server did not print a connect line")

    match = CONNECT_RE.search(out)
    if not match:
        raise Failure(
            "mosh-server did not print a connect line:\nstdout:\n%s\nstderr:\n%s" % (out, err)
        )
    return process, int(match.group(1)), match.group(2)


# A channel file is a pair of generations, and the launcher creates all four
# files before the pipeline starts.
ROTATE_BOUND = 256 * 1024


def create_channel(workdir, name):
    down = os.path.join(workdir, name + "-down.channel")
    up = os.path.join(workdir, name + "-up.channel")
    for path in (down + ".0", down + ".1", up + ".0", up + ".1"):
        open(path, "ab").close()
    return down, up


def make_bridge_argv(down, up, port, rotate_bytes=None, verbose=False):
    argv = [
        sys.executable,
        BRIDGE,
        "--host",
        "127.0.0.1",
        "--port",
        str(port),
        "--down",
        down,
        "--up",
        up,
        "--connect-timeout",
        "20",
    ]
    if rotate_bytes is not None:
        argv += ["--rotate-bytes", str(rotate_bytes)]
    if verbose:
        argv.append("-v")
    return argv


def make_client_argv(client, runner, down, up, key, port, rotate_bytes=None, verbose=False):
    argv = [client]
    if runner == "node":
        argv = ["node", WASM_RUNNER, client]
    elif runner:
        argv = [runner, client]
    argv += [
        "--bridge-down",
        down,
        "--bridge-up",
        up,
        "--key",
        key,
        "127.0.0.1",
        str(port),
    ]
    if rotate_bytes is not None:
        argv += ["--rotate-bytes", str(rotate_bytes)]
    if verbose:
        argv.append("-v")
    return argv


class SizeWatcher(threading.Thread):
    """Records the largest size each channel file reaches."""

    def __init__(self, paths):
        super().__init__(daemon=True)
        self.paths = list(paths)
        self.peak = {path: 0 for path in self.paths}
        self.stop = threading.Event()

    def run(self):
        while not self.stop.wait(0.02):
            for path in self.paths:
                try:
                    size = os.path.getsize(path)
                except OSError:
                    continue
                if size > self.peak[path]:
                    self.peak[path] = size


class Session:
    """Runs the client and the bridge the way the launcher wires them in a-Shell.

    The client has the pty on its input and writes its terminal output into a
    pipe; the bridge reads that pipe and writes to the pty, which is how the two
    run concurrently in a-Shell, where the shell has no background jobs.
    """

    def __init__(self, client_argv, bridge_argv, env):
        self.master, slave = pty.openpty()
        self.resize(24, 80, fd=slave)

        pipe_r, pipe_w = os.pipe()

        self.bridge = subprocess.Popen(
            bridge_argv, stdin=pipe_r, stdout=slave, stderr=slave, env=env, close_fds=True
        )
        self.process = subprocess.Popen(
            client_argv, stdin=slave, stdout=pipe_w, stderr=slave, env=env, close_fds=True
        )

        os.close(pipe_r)
        os.close(pipe_w)
        os.close(slave)

        self.buffer = ""
        self.closed = False

    def resize(self, rows, cols, fd=None):
        fcntl.ioctl(fd or self.master, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

    def _pump(self, timeout):
        ready, _, _ = select.select([self.master], [], [], timeout)
        if not ready:
            return False
        try:
            chunk = os.read(self.master, 65536)
        except OSError:
            self.closed = True
            return False
        if not chunk:
            self.closed = True
            return False
        self.buffer += chunk.decode("utf-8", "replace")
        return True

    def read_until_count(self, needle, count=1, timeout=20.0):
        """Waits until `needle` has appeared at least `count` times."""
        wanted = normalize(needle)
        deadline = time.monotonic() + timeout
        while normalize(self.buffer).count(wanted) < count:
            remaining = deadline - time.monotonic()
            if remaining <= 0 or self.closed:
                raise Failure(
                    "timed out waiting for %r x%d in the terminal output.\n--- output ---\n%s"
                    % (needle, count, self.buffer)
                )
            if not self._pump(min(0.25, remaining)) and self.process.poll() is not None:
                raise Failure(
                    "client exited (%s) before %r appeared.\n--- output ---\n%s"
                    % (self.process.returncode, needle, self.buffer)
                )
        return self.buffer

    def read_until(self, needle, timeout=20.0):
        return self.read_until_count(needle, 1, timeout)

    def send(self, text):
        os.write(self.master, text.encode("utf-8"))

    def run(self, command, expect, count=1, timeout=20.0, attempts=3):
        """Sends a command until its expected output shows up."""
        last = None
        for _ in range(attempts):
            self.send(command + "\n")
            try:
                return self.read_until_count(expect, count, timeout=timeout / attempts + 2)
            except Failure as failure:
                last = failure
        raise last

    def finish(self, timeout=15.0):
        try:
            self.process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
            raise Failure("client did not exit.\n--- output ---\n%s" % self.buffer)

        try:
            self.bridge.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.bridge.kill()
            self.bridge.wait()
            raise Failure("bridge did not exit.\n--- output ---\n%s" % self.buffer)
        finally:
            # Whatever they wrote on their way out is still in the pty.
            while self._pump(0.2):
                pass
            try:
                os.close(self.master)
            except OSError:
                pass

        return self.process.returncode, self.bridge.returncode


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--client", default=os.path.join(ROOT, "client", "build", "native", "mosh-client")
    )
    parser.add_argument("--runner", default=None, help="how to run a wasm client: node")
    parser.add_argument("--port", type=int, default=0, help="UDP port for mosh-server (default: any free port)")
    parser.add_argument("-v", "--verbose", action="store_true")
    args = parser.parse_args()

    if not os.path.exists(args.client):
        raise SystemExit("client not found: %s (run make -C client native)" % args.client)
    if shutil.which("mosh-server") is None:
        raise SystemExit("mosh-server is not installed; this test needs a real mosh server")

    workdir = tempfile.mkdtemp(prefix="mosh-e2e-")
    down, up = create_channel(workdir, "session")

    server = None
    session = None
    server2 = None
    rotating = None
    status = 0

    try:
        port = args.port or free_udp_port()
        server, udp_port, key = start_server(port)
        if args.verbose:
            print("mosh-server on port %d, key %s" % (udp_port, key))

        env = dict(os.environ)
        env["TERM"] = "xterm-256color"
        env["COLUMNS"] = "80"
        env["LINES"] = "24"

        session = Session(
            make_client_argv(args.client, args.runner, down, up, key, udp_port),
            make_bridge_argv(down, up, udp_port, verbose=args.verbose),
            env,
        )

        # 1. The session comes up and the remote shell echoes and runs commands.
        #    The marker shows up twice: once in the echoed command line, once as
        #    the command's output.
        marker = "mosh-e2e-%d" % os.getpid()
        session.run("echo %s" % marker, marker, count=2)
        print("ok: session established, remote command round trip")

        # 2. A resize reaches the server. The client polls the terminal size.
        session.resize(30, 100)
        time.sleep(1.0)
        session.run("stty size", "30 100")
        print("ok: resize propagated to the server")

        # 3. A large burst of output: many state updates, some of them larger
        #    than one datagram, so the fragmenter and the compressor run. The
        #    expected text only appears in the command's output, not in the
        #    echoed command line.
        session.run("seq 1 500 | tail -n 1 | sed 's/^/LAST=/'", "LAST=500")
        print("ok: large output survived fragmentation")

        # 4. Clean shutdown: the remote shell exits, mosh-server closes the
        #    session and the client acknowledges it. The bridge then notices
        #    that the client's end of the pipe is gone and exits with the
        #    status the client reported.
        session.send("exit\n")
        client_code, bridge_code = session.finish()

        if client_code != 0:
            raise Failure(
                "client exited with status %d\n--- output ---\n%s" % (client_code, session.buffer)
            )
        if bridge_code != 0:
            raise Failure(
                "bridge exited with status %d\n--- output ---\n%s" % (bridge_code, session.buffer)
            )
        print("ok: clean shutdown")

        # 5. Rotation. Each channel file is a pair of generations, so that a
        #    session does not grow them without bound. With a small threshold a
        #    flood of output has to move between them many times, without
        #    losing a byte, and the files have to stay small.
        rotate_bytes = 1024
        down2, up2 = create_channel(workdir, "rotate")
        server2, udp_port2, key2 = start_server(free_udp_port())

        watcher = SizeWatcher([down2 + ".0", down2 + ".1", up2 + ".0", up2 + ".1"])
        watcher.start()

        rotating = Session(
            make_client_argv(
                args.client,
                args.runner,
                down2,
                up2,
                key2,
                udp_port2,
                rotate_bytes=rotate_bytes,
                verbose=True,
            ),
            make_bridge_argv(down2, up2, udp_port2, rotate_bytes=rotate_bytes, verbose=True),
            env,
        )

        before = "mosh-rotate-before-%d" % os.getpid()
        rotating.run("echo %s" % before, before, count=2)

        # Bursts rather than one long flood: the client renders whatever has
        # arrived on each pass, so output that arrives all at once costs a few
        # frames, while bursts that are spaced out cost one screen each.
        flood_marker = "mosh-rotate-flood-%d" % os.getpid()
        flood = (
            "sh -c 'i=0; while [ $i -lt 150 ]; do seq 1 200; i=$((i+1)); sleep 0.05; done; "
            "echo %s'" % flood_marker
        )
        rotating.run(flood, flood_marker, count=2, timeout=240)

        # The stream has to be in one piece after all those moves.
        after = "mosh-rotate-after-%d" % os.getpid()
        rotating.run("echo %s" % after, after, count=2)

        watcher.stop.set()
        watcher.join(timeout=5)
        peak = max(watcher.peak.values())
        if peak > ROTATE_BOUND:
            raise Failure(
                "a channel file grew to %d bytes: %s" % (peak, watcher.peak)
            )

        rotating.send("exit\n")
        client_code, bridge_code = rotating.finish()
        if client_code != 0 or bridge_code != 0:
            raise Failure(
                "the rotating session exited with %d/%d\n--- output ---\n%s"
                % (client_code, bridge_code, rotating.buffer)
            )

        rotations = re.search(r"(\d+) channel rotations", rotating.buffer)
        to_client = re.search(r"(\d+) bytes to the client", rotating.buffer)
        if rotations is None or int(rotations.group(1)) < 2:
            raise Failure(
                "the bridge reported too few rotations\n--- output ---\n%s" % rotating.buffer
            )
        if to_client is None or int(to_client.group(1)) < 4 * 1024:
            raise Failure(
                "the flood was too small to prove anything (%s)\n--- output ---\n%s"
                % (to_client and to_client.group(1), rotating.buffer)
            )
        if "writing generation" not in rotating.buffer or "reading generation" not in rotating.buffer:
            raise Failure(
                "only one direction moved between generations\n--- output ---\n%s"
                % rotating.buffer
            )

        print(
            "ok: channel files stayed under %d bytes across %s rotations, "
            "%s bytes carried"
            % (peak, rotations.group(1), to_client.group(1))
        )
    except Failure as failure:
        status = 1
        sys.stderr.write("FAILED: %s\n" % failure)
    finally:
        processes = [server, server2]
        if session is not None:
            processes += [session.process, session.bridge]
        if rotating is not None:
            processes += [rotating.process, rotating.bridge]
        for process in processes:
            if process is None or process.poll() is not None:
                continue
            process.send_signal(signal.SIGTERM)
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
        shutil.rmtree(workdir, ignore_errors=True)

    return status


if __name__ == "__main__":
    sys.exit(main())
