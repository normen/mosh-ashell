#!/usr/bin/env python3
"""UDP relay for the a-Shell mosh client.

WebAssembly commands in a-Shell cannot open sockets, so this small process
owns the UDP socket and relays datagrams to and from the mosh client over two
FIFOs. It is the only part of the mosh package that touches the network.

    mosh-bridge.py --host HOST --port PORT --down DOWN_FIFO --up UP_FIFO
                   [--ready READY_FILE] [--connect-timeout SECONDS] [-v]

The launcher runs the client and the bridge as the two halves of a pipeline:

    wasmkit mosh-client.wasm3 ... | python3 mosh-bridge.py ...

a-Shell's shell has no background jobs (dash never forks on iOS), so a pipeline
is the only way to run two commands at once. The client keeps the terminal on
its input and writes its terminal output into the pipe; the bridge relays that
output to the terminal, which is its own standard output, and carries datagrams
over the FIFOs:

    down  bridge -> client   the bridge writes frames
    up    client -> bridge   the bridge reads frames

Both FIFOs are opened read-write by both sides, so neither open ever blocks and
neither side ever sees end-of-file on them. Each side learns that the other is
gone from the pipeline instead: the bridge sees end-of-file on its input when
the client exits, and the client's writes fail when the bridge exits.

Every datagram is framed:

    +------+-----------------+----------------+
    | type | length (u32 BE) | payload        |
    +------+-----------------+----------------+

Client to bridge:
    D  datagram to send over UDP
    R  rebind the UDP socket (mosh's port hopping)
    H  hello, sent once the channel is open
    Q  the client is exiting, payload is its exit status

Bridge to client:
    D  datagram received from UDP
    E  the bridge is terminating, payload is a UTF-8 message
    W  a non-fatal problem, payload is a UTF-8 message
    S  the last datagram did not fit the path MTU
    H  greeting, payload is a UTF-8 message

The bridge exits with the status the client reported in its Q frame, so the
launcher can use the pipeline's exit status.
"""

import argparse
import errno
import os
import select
import signal
import socket
import struct
import sys
import time

FRAME_DATAGRAM = ord("D")
FRAME_REBIND = ord("R")
FRAME_HELLO = ord("H")
FRAME_QUIT = ord("Q")
FRAME_ERROR = ord("E")
FRAME_WARNING = ord("W")
FRAME_OVERSIZE = ord("S")

HEADER = struct.Struct(">BI")
MAX_FRAME = 1 << 20
MAX_PENDING = 4 << 20
READ_CHUNK = 65536

STDIN_FD = 0
STDOUT_FD = 1


def log(message, verbose):
    if verbose:
        sys.stderr.write("mosh-bridge: %s\n" % message)
        sys.stderr.flush()


def set_nonblocking(fd):
    try:
        flags = os.get_blocking(fd)
    except OSError:
        return
    if flags:
        try:
            os.set_blocking(fd, False)
        except OSError:
            pass


class Bridge:
    def __init__(self, args):
        self.args = args
        self.verbose = args.verbose
        self.down_fd = -1
        self.up_fd = -1
        self.sock = None
        self.inbox = bytearray()
        self.outbox = bytearray()
        self.tty_outbox = bytearray()
        self.created = []
        self.ready_path = args.ready
        self.client_seen = False
        self.client_gone = False
        self.client_status = None
        self.stopping = False
        self.exit_status = 0
        self.datagrams_in = 0
        self.datagrams_out = 0
        self.tty_bytes = 0
        self.tty_announced = False

    # -- setup ----------------------------------------------------------

    def prepare_fifo(self, path):
        try:
            mode = os.stat(path).st_mode
        except FileNotFoundError:
            os.mkfifo(path, 0o600)
            self.created.append(path)
            return
        if not (mode & 0o170000 == 0o010000):
            raise RuntimeError("%s exists and is not a FIFO" % path)

    def open_fifos(self):
        self.prepare_fifo(self.args.down)
        self.prepare_fifo(self.args.up)

        # O_RDWR on both: never blocks, never reports end-of-file. The pipeline
        # tells us when the client is gone.
        self.down_fd = os.open(self.args.down, os.O_RDWR | os.O_NONBLOCK)
        self.up_fd = os.open(self.args.up, os.O_RDWR | os.O_NONBLOCK)

        set_nonblocking(STDIN_FD)
        set_nonblocking(STDOUT_FD)

    def open_socket(self):
        if self.sock is not None:
            self.sock.close()
            self.sock = None

        infos = socket.getaddrinfo(
            self.args.host, self.args.port, 0, socket.SOCK_DGRAM, socket.IPPROTO_UDP
        )
        if not infos:
            raise RuntimeError("cannot resolve %s" % self.args.host)
        family, socktype, proto, _canon, sockaddr = infos[0]

        self.sock = socket.socket(family, socktype, proto)
        self.sock.connect(sockaddr)
        log("socket bound to %s -> %s" % (self.sock.getsockname(), sockaddr), self.verbose)

    def announce_ready(self):
        if not self.ready_path:
            return
        with open(self.ready_path, "w") as handle:
            handle.write("%d\n" % os.getpid())

    # -- framing --------------------------------------------------------

    @staticmethod
    def frame(ftype, payload=b""):
        return HEADER.pack(ftype, len(payload)) + payload

    def queue(self, ftype, payload=b""):
        self.outbox += self.frame(ftype, payload)

    def flush(self):
        """Writes queued frames to the client and queued output to the terminal."""
        while self.outbox:
            try:
                written = os.write(self.down_fd, self.outbox)
            except BlockingIOError:
                break
            except OSError as error:
                if error.errno in (errno.EAGAIN, errno.EWOULDBLOCK):
                    break
                if error.errno == errno.EINTR:
                    continue
                self.fail("cannot write to the client: %s" % error.strerror)
                return False
            if written <= 0:
                break
            del self.outbox[:written]

        while self.tty_outbox:
            try:
                written = os.write(STDOUT_FD, self.tty_outbox)
            except BlockingIOError:
                break
            except OSError as error:
                if error.errno in (errno.EAGAIN, errno.EWOULDBLOCK):
                    break
                if error.errno == errno.EINTR:
                    continue
                self.fail("cannot write to the terminal: %s" % error.strerror)
                return False
            if written <= 0:
                break
            del self.tty_outbox[:written]

        return True

    def fail(self, message, status=1):
        sys.stderr.write("mosh-bridge: %s\n" % message)
        sys.stderr.flush()
        self.queue(FRAME_ERROR, message.encode("utf-8", "replace"))
        self.flush()
        self.exit_status = status
        self.stopping = True

    # -- client -> network ----------------------------------------------

    def read_client(self):
        try:
            chunk = os.read(self.up_fd, READ_CHUNK)
        except BlockingIOError:
            return True
        except OSError as error:
            if error.errno in (errno.EAGAIN, errno.EWOULDBLOCK, errno.EINTR):
                return True
            self.fail("cannot read from the client: %s" % error.strerror)
            return False

        if chunk:
            self.inbox += chunk
        return self.decode_client_frames()

    def decode_client_frames(self):
        while len(self.inbox) >= HEADER.size:
            ftype, length = HEADER.unpack_from(self.inbox, 0)
            if length > MAX_FRAME:
                self.fail("client sent an oversized frame (%d bytes)" % length)
                return False
            if len(self.inbox) < HEADER.size + length:
                break
            payload = bytes(self.inbox[HEADER.size : HEADER.size + length])
            del self.inbox[: HEADER.size + length]
            if not self.handle_client_frame(ftype, payload):
                return False
        return True

    def handle_client_frame(self, ftype, payload):
        if not self.client_seen:
            self.client_seen = True
            log("client connected", self.verbose)

        if ftype == FRAME_DATAGRAM:
            self.datagrams_in += 1
            try:
                self.sock.send(payload)
            except OSError as error:
                if error.errno == errno.EMSGSIZE:
                    # Same signal mosh uses: drop to its MTU of last resort.
                    self.queue(FRAME_OVERSIZE)
                    log("datagram too large for the path", self.verbose)
                else:
                    self.queue(FRAME_WARNING, ("send: %s" % error.strerror).encode("utf-8"))
                    log("send failed: %s" % error.strerror, self.verbose)
            return True

        if ftype == FRAME_REBIND:
            log("rebinding the UDP socket", self.verbose)
            try:
                self.open_socket()
            except OSError as error:
                self.fail("cannot rebind the UDP socket: %s" % error)
                return False
            return True

        if ftype == FRAME_HELLO:
            log("client says: %s" % payload.decode("utf-8", "replace"), self.verbose)
            self.queue(FRAME_HELLO, b"mosh-bridge ready")
            return True

        if ftype == FRAME_QUIT:
            status = 0
            try:
                status = int(payload.decode("ascii").strip() or "0")
            except ValueError:
                status = 0
            self.client_status = status
            log("client is exiting with status %d" % status, self.verbose)
            self.stopping = True
            return False

        log("ignoring client frame type 0x%02x" % ftype, self.verbose)
        return True

    def drain_client_frames(self):
        """Reads whatever the client left in the FIFO, for its exit status."""
        for _ in range(64):
            try:
                chunk = os.read(self.up_fd, READ_CHUNK)
            except OSError:
                return
            if not chunk:
                return
            self.inbox += chunk
            if not self.decode_client_frames():
                return

    # -- client output -> terminal ---------------------------------------

    def read_client_output(self):
        try:
            chunk = os.read(STDIN_FD, READ_CHUNK)
        except BlockingIOError:
            return True
        except OSError as error:
            if error.errno in (errno.EAGAIN, errno.EWOULDBLOCK, errno.EINTR):
                return True
            self.fail("cannot read the client's output: %s" % error.strerror)
            return False

        if not chunk:
            log("client closed its output", self.verbose)
            self.client_gone = True
            self.stopping = True
            return False

        if not self.tty_announced:
            self.tty_announced = True
            log("relaying the client's terminal output", self.verbose)

        self.tty_bytes += len(chunk)
        self.tty_outbox += chunk
        if len(self.tty_outbox) > MAX_PENDING:
            self.fail("the terminal is not consuming output")
            return False
        return True

    # -- network -> client ----------------------------------------------

    def read_network(self):
        try:
            payload = self.sock.recv(READ_CHUNK)
        except OSError as error:
            if error.errno in (errno.EAGAIN, errno.EWOULDBLOCK, errno.EINTR):
                return True
            # ICMP errors (port unreachable and friends) surface here on a
            # connected socket. mosh tolerates loss, so report and continue.
            self.queue(FRAME_WARNING, ("recv: %s" % error.strerror).encode("utf-8"))
            return True

        if len(self.outbox) > MAX_PENDING:
            self.fail("the client is not reading (outbound queue full)")
            return False

        self.datagrams_out += 1
        self.queue(FRAME_DATAGRAM, payload)
        return True

    # -- main loop ------------------------------------------------------

    def run(self):
        self.open_fifos()
        self.open_socket()
        self.announce_ready()

        deadline = time.monotonic() + self.args.connect_timeout

        while not self.stopping:
            if not self.flush():
                break

            readable = [self.up_fd, self.sock, STDIN_FD]
            writable = []
            if self.outbox:
                writable.append(self.down_fd)
            if self.tty_outbox:
                writable.append(STDOUT_FD)

            timeout = None
            if not self.client_seen:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    sys.stderr.write(
                        "mosh-bridge: no client connected within %d seconds\n"
                        % self.args.connect_timeout
                    )
                    self.exit_status = 1
                    break
                timeout = remaining

            try:
                ready_read, ready_write, _ = select.select(readable, writable, [], timeout)
            except InterruptedError:
                continue
            except OSError as error:
                self.fail("select failed: %s" % error.strerror)
                break

            if STDIN_FD in ready_read and not self.read_client_output():
                break
            if self.up_fd in ready_read and not self.read_client():
                break
            if self.sock in ready_read and not self.read_network():
                break

        if self.client_gone:
            # The client may have reported its exit status just before it
            # closed the pipe.
            self.drain_client_frames()

        log(
            "%d datagrams from the client, %d from the server, %d bytes of terminal output"
            % (self.datagrams_in, self.datagrams_out, self.tty_bytes),
            self.verbose,
        )

        self.cleanup()

        if self.exit_status != 0:
            return self.exit_status
        if self.client_status is not None:
            return self.client_status
        return 0

    def cleanup(self):
        if self.sock is not None:
            try:
                self.sock.close()
            except OSError:
                pass
        for fd in (self.down_fd, self.up_fd):
            if fd >= 0:
                try:
                    os.close(fd)
                except OSError:
                    pass
        for path in self.created:
            try:
                os.unlink(path)
            except OSError:
                pass
        if self.ready_path:
            try:
                os.unlink(self.ready_path)
            except OSError:
                pass


def parse_args(argv):
    parser = argparse.ArgumentParser(
        prog="mosh-bridge.py",
        description="Relay UDP datagrams between a mosh-server and the a-Shell mosh client.",
    )
    parser.add_argument("--host", required=True, help="server address or host name")
    parser.add_argument("--port", required=True, type=int, help="server UDP port")
    parser.add_argument("--down", required=True, help="FIFO the bridge writes frames to")
    parser.add_argument("--up", required=True, help="FIFO the bridge reads frames from")
    parser.add_argument("--ready", help="file to create once the bridge is running")
    parser.add_argument(
        "--connect-timeout",
        type=float,
        default=30.0,
        help="give up if no client connects within this many seconds (default 30)",
    )
    parser.add_argument("-v", "--verbose", action="store_true", help="log to stderr")
    return parser.parse_args(argv)


def main(argv=None):
    args = parse_args(sys.argv[1:] if argv is None else argv)

    bridge = Bridge(args)

    def on_signal(_signum, _frame):
        bridge.fail("terminated", status=0)

    signal.signal(signal.SIGTERM, on_signal)
    signal.signal(signal.SIGINT, on_signal)

    try:
        return bridge.run()
    except Exception as error:  # report startup failures to the launcher
        sys.stderr.write("mosh-bridge: %s: %s\n" % (type(error).__name__, error))
        sys.stderr.flush()
        if args.verbose:
            import traceback

            traceback.print_exc()
        bridge.cleanup()
        return 1


if __name__ == "__main__":
    sys.exit(main())
