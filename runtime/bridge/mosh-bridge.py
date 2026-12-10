#!/usr/bin/env python3
"""UDP relay for the a-Shell mosh client.

WebAssembly commands in a-Shell cannot open sockets, so this small process
owns the UDP socket and relays datagrams to and from the mosh client over two
files. It is the only part of the mosh package that touches the network.

    mosh-bridge.py --host HOST --port PORT --down DOWN_FILE --up UP_FILE
                   [--connect-timeout SECONDS] [--idle-timeout SECONDS]
                   [--rotate-bytes N] [-v]

The launcher runs the client and the bridge as the two halves of a pipeline:

    wasmkit mosh-client.wasm3 ... | python3 mosh-bridge.py ...

a-Shell's shell has no background jobs (dash never forks on iOS), so a pipeline
is the only way to run two commands at once. The pipeline carries nothing,
though: a-Shell hands a command its streams as thread_stdin and thread_stdout
instead of as descriptors 0 and 1, and it redirects writes only. Reading
descriptor 0 would read the app's stdin, not the pipe, so everything travels
over the two files:

    down  bridge -> client   the bridge appends frames
    up    client -> bridge   the bridge reads frames from its own offset

They are regular files, not FIFOs: a-Shell's host neither reports a FIFO as
readable to poll nor honours non-blocking mode on one, so a read from a FIFO
would block forever. A read from a regular file returns whatever has been
written so far, and never blocks.

The bridge learns that the client is gone from its Q frame, or from an idle
timeout; the client learns that the bridge is gone from its E frame, or from a
queue that stops draining.

Every message is framed:

    +------+-----------------+----------------+
    | type | length (u32 BE) | payload        |
    +------+-----------------+----------------+

Client to bridge:
    D  datagram to send over UDP
    R  rebind the UDP socket (mosh's port hopping)
    H  hello, sent once the channel is open
    T  terminal output, which the bridge writes to the terminal
    Q  the client is exiting, payload is its exit status
    A  the client is reading generation N of the down file
    C  the client now writes generation N of the up file

Bridge to client:
    D  datagram received from UDP
    E  the bridge is terminating, payload is a UTF-8 message
    W  a non-fatal problem, payload is a UTF-8 message
    S  the last datagram did not fit the path MTU
    H  greeting, payload is a UTF-8 message
    A  the bridge is reading generation N of the up file
    C  the bridge now writes generation N of the down file

Generations

A file that is appended to for as long as a session runs grows without bound,
so each direction is a pair of files, DOWN_FILE.0 and DOWN_FILE.1 (and the
same for UP_FILE), of which one is in use at a time:

  - the reader says which generation it is on (A, an epoch number) as soon as
    it starts reading it;
  - once the writer has that acknowledgement and the file it is writing has
    grown past --rotate-bytes, it writes a C frame as the last frame of that
    file and continues in the other generation;
  - the reader, on that frame, moves to the other generation and reads it from
    offset 0.

Nothing is lost and nothing is repeated: the frames before C are read from the
old file in order, and the frames after it from the new one. The bridge does
all the emptying, which is why it can be trusted to do it: it empties the
generation it stops reading, and the generation it is about to write, and in
both cases the other side has already left that file. The client never
truncates anything, because a WebAssembly command has no portable way to.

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
FRAME_TERMINAL = ord("T")
FRAME_QUIT = ord("Q")
FRAME_ERROR = ord("E")
FRAME_WARNING = ord("W")
FRAME_OVERSIZE = ord("S")
FRAME_ACK = ord("A")
FRAME_ROTATE = ord("C")

HEADER = struct.Struct(">BI")
MAX_FRAME = 1 << 20
MAX_PENDING = 4 << 20
READ_CHUNK = 65536
POLL_INTERVAL = 0.02

DEFAULT_ROTATE_BYTES = 1 << 20
MIN_ROTATE_BYTES = 1024

STDOUT_FD = 1


def log(message, verbose):
    if verbose:
        sys.stderr.write("mosh-bridge: %s\n" % message)
        sys.stderr.flush()


def parse_epoch(payload):
    """Reads the epoch out of an A or C payload: digits and nothing else."""
    if not payload or len(payload) > 19:
        return None
    try:
        text = payload.decode("ascii")
    except UnicodeDecodeError:
        return None
    if not text.isdigit():
        return None
    return int(text)


class Bridge:
    def __init__(self, args):
        self.args = args
        self.verbose = args.verbose
        self.rotate_bytes = max(args.rotate_bytes, MIN_ROTATE_BYTES)
        self.down = None
        self.up = None
        self.up_offset = 0
        self.up_progress = 0
        self.down_epoch = 0
        self.up_epoch = 0
        self.down_acked = False
        self.down_written = 0
        self.rotations = 0
        self.sock = None
        self.inbox = bytearray()
        self.outbox = bytearray()
        # Frames that go out even while the file is being held back: the
        # acknowledgements the client needs to move its own file. Without them
        # two held queues would wait for each other.
        self.urgent = bytearray()
        self.tty_outbox = bytearray()
        self.client_seen = False
        self.client_status = None
        self.stopping = False
        self.exit_status = 0
        self.datagrams_in = 0
        self.datagrams_out = 0
        self.tty_bytes = 0
        self.bytes_to_client = 0
        self.outbox_warned = False
        self.last_client_activity = time.monotonic()

    # -- setup ----------------------------------------------------------

    def down_path(self, epoch):
        return "%s.%d" % (self.args.down, epoch % 2)

    def up_path(self, epoch):
        return "%s.%d" % (self.args.up, epoch % 2)

    def open_channels(self):
        # The generation that is not in use yet is emptied here: neither side
        # can be reading or writing it before the first move, which only the
        # bridge can start. The generation in use is only created when it is
        # missing, never emptied, because the client may already have appended
        # to it.
        for path in (self.down_path(1), self.up_path(1)):
            open(path, "wb").close()
        for path in (self.down_path(0), self.up_path(0)):
            if not os.path.exists(path):
                open(path, "ab").close()

        # Append to the down file, read the up file from our own offset. Both
        # are regular files, so nothing here can block.
        self.down = open(self.down_path(0), "ab", buffering=0)
        self.up = open(self.up_path(0), "rb", buffering=0)
        self.up_offset = 0

        # Tell the client which generation of its file we are reading.
        self.queue_urgent(FRAME_ACK, b"0")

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

    # -- framing --------------------------------------------------------

    @staticmethod
    def frame(ftype, payload=b""):
        return HEADER.pack(ftype, len(payload)) + payload

    def queue(self, ftype, payload=b""):
        self.outbox += self.frame(ftype, payload)

    def queue_urgent(self, ftype, payload=b""):
        self.urgent += self.frame(ftype, payload)

    def write_down(self, data):
        """Writes a whole frame to the client's file, or fails."""
        offset = 0
        while offset < len(data):
            try:
                written = self.down.write(data[offset:])
            except OSError as error:
                if error.errno == errno.EINTR:
                    continue
                self.fail("cannot write to the client: %s" % error.strerror)
                return False
            if not written:
                self.fail("cannot write to the client: no progress")
                return False
            offset += written
        self.bytes_to_client += len(data)
        self.down_written += len(data)
        return True

    def flush(self):
        """Writes queued frames to the client and queued output to the terminal."""
        # Nothing more goes into a file that has grown past the threshold until
        # the client has acknowledged this generation: the file must not keep
        # growing while we wait for permission to move to the other one. The
        # frames wait in the outbox, and the frame that ends the session is
        # exempt, so that the client is told we are leaving.
        # Acknowledgements are never held back.
        while self.urgent:
            try:
                written = self.down.write(self.urgent)
            except OSError as error:
                if error.errno == errno.EINTR:
                    continue
                self.fail("cannot write to the client: %s" % error.strerror)
                return False
            if not written:
                break
            del self.urgent[:written]
            self.bytes_to_client += written
            self.down_written += written

        holding = (
            not self.stopping
            and not self.down_acked
            and self.down_written >= self.rotate_bytes
        )

        while self.outbox and not holding:
            try:
                written = self.down.write(self.outbox)
            except OSError as error:
                if error.errno == errno.EINTR:
                    continue
                self.fail("cannot write to the client: %s" % error.strerror)
                return False
            if not written:
                break
            del self.outbox[:written]
            self.bytes_to_client += written
            self.down_written += written

        if not self.outbox_warned and len(self.outbox) > 256 * 1024:
            self.outbox_warned = True
            log("the client is not reading: %d bytes queued" % len(self.outbox), self.verbose)

        # a-Shell redirects writes to descriptor 1 to the command's stdout,
        # which for the last element of a pipeline is the terminal.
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

        # Move to the other generation at a frame boundary, which is where the
        # outbox is empty, and only while the session is still running.
        if not holding and not self.outbox and not self.urgent and not self.stopping and self.down_acked:
            if self.down_written >= self.rotate_bytes and not self.rotate_down():
                return False

        return True

    def fail(self, message, status=1):
        sys.stderr.write("mosh-bridge: %s\n" % message)
        sys.stderr.flush()
        self.exit_status = status
        self.stopping = True
        self.queue(FRAME_ERROR, message.encode("utf-8", "replace"))
        self.flush()

    # -- generations ----------------------------------------------------

    def rotate_down(self):
        """Moves the client's file to the other generation.

        The client has said it is reading the generation we write, so it cannot
        be reading the other one: empty that one first, then write the frame
        that tells the client to move.
        """
        next_epoch = self.down_epoch + 1
        next_path = self.down_path(next_epoch)

        try:
            open(next_path, "wb").close()
        except OSError as error:
            self.fail("cannot empty %s: %s" % (next_path, error.strerror))
            return False

        if not self.write_down(self.frame(FRAME_ROTATE, str(next_epoch).encode("ascii"))):
            return False

        try:
            self.down.close()
            self.down = open(next_path, "ab", buffering=0)
        except OSError as error:
            self.fail("cannot open %s: %s" % (next_path, error.strerror))
            return False

        self.down_epoch = next_epoch
        self.down_acked = False
        self.down_written = 0
        self.rotations += 1
        log("writing generation %d of the client's file" % next_epoch, self.verbose)
        return True

    def rotate_up(self, epoch):
        """Moves to the generation the client says it is writing now."""
        if epoch != self.up_epoch + 1:
            self.fail("the client moved to a generation we are not reading")
            return False
        if self.inbox:
            # C is the last frame of a generation; anything after it would have
            # to be carried into the next file, where it does not belong.
            self.fail("the client wrote a frame after moving to another generation")
            return False

        old_path = self.up_path(self.up_epoch)
        new_path = self.up_path(epoch)
        try:
            self.up.close()
            self.up = open(new_path, "rb", buffering=0)
            self.up_offset = 0
            self.up_epoch = epoch
            # The client has left the old generation for good, so it can be
            # emptied and written to again.
            open(old_path, "wb").close()
        except OSError as error:
            self.fail("cannot read %s: %s" % (new_path, error.strerror))
            return False

        self.rotations += 1
        log("reading generation %d of the client's file" % epoch, self.verbose)
        # Only now may the client reuse the generation we have left.
        self.queue_urgent(FRAME_ACK, str(epoch).encode("ascii"))
        return True

    # -- client -> network ----------------------------------------------

    def read_client(self):
        """Reads whatever the client has appended since the last pass."""
        self.up_progress = 0
        try:
            self.up.seek(self.up_offset)
            chunk = self.up.read(READ_CHUNK)
        except OSError as error:
            if error.errno == errno.EINTR:
                return True
            self.fail("cannot read from the client: %s" % error.strerror)
            return False

        if chunk:
            self.up_offset += len(chunk)
            self.up_progress = len(chunk)
            self.inbox += chunk
            self.last_client_activity = time.monotonic()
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
            self.last_client_activity = time.monotonic()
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

        if ftype == FRAME_TERMINAL:
            if len(self.tty_outbox) + len(payload) > MAX_PENDING:
                self.fail("the terminal is not consuming output")
                return False
            self.tty_bytes += len(payload)
            self.tty_outbox += payload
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

        if ftype == FRAME_ACK:
            # The client says which generation of our file it is reading.
            epoch = parse_epoch(payload)
            if epoch is not None and epoch == self.down_epoch:
                self.down_acked = True
            return True

        if ftype == FRAME_ROTATE:
            epoch = parse_epoch(payload)
            if epoch is None:
                self.fail("the client sent a malformed rotation frame")
                return False
            return self.rotate_up(epoch)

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
        """Reads whatever the client left in the file, for its exit status."""
        for _ in range(64):
            if not self.read_client():
                return
            if not self.up_progress:
                return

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

    def restore_terminal(self):
        """Puts the terminal back the way mosh's display leaves it.

        The client switches to the alternate screen buffer. If it dies, or the
        bridge gives up on it, nobody would undo that and the user would be
        left staring at an empty screen.
        """
        if self.tty_bytes == 0:
            return
        sequence = (
            b"\033[?1049l\033[?1l\033[0m\033[?25h"
            b"\033[?1003l\033[?1002l\033[?1001l\033[?1000l"
        )
        try:
            os.write(STDOUT_FD, sequence)
        except OSError:
            pass

    # -- main loop ------------------------------------------------------

    def run(self):
        self.open_channels()
        self.open_socket()

        deadline = time.monotonic() + self.args.connect_timeout

        while not self.stopping:
            if not self.flush():
                break

            # The channel files are read every pass; the socket is what we
            # wait on, in short slices so the files are not left behind.
            timeout = POLL_INTERVAL
            if not self.client_seen:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    sys.stderr.write(
                        "mosh-bridge: no client connected within %d seconds\n"
                        % self.args.connect_timeout
                    )
                    self.exit_status = 1
                    break
                timeout = min(timeout, remaining)
            else:
                # mosh sends an acknowledgement at least every few seconds, so
                # a long silence means the client is gone.
                idle = self.args.idle_timeout - (time.monotonic() - self.last_client_activity)
                if idle <= 0:
                    self.fail("no traffic from the client for %d seconds" % self.args.idle_timeout)
                    break
                timeout = min(timeout, idle)

            try:
                ready_read, _, _ = select.select([self.sock], [], [], timeout)
            except InterruptedError:
                continue
            except OSError as error:
                self.fail("select failed: %s" % error.strerror)
                break

            if not self.read_client():
                break
            if ready_read and not self.read_network():
                break

        self.drain_client_frames()

        log(
            "%d datagrams from the client, %d from the server, %d bytes of terminal output, "
            "%d bytes to the client, %d channel rotations"
            % (
                self.datagrams_in,
                self.datagrams_out,
                self.tty_bytes,
                self.bytes_to_client,
                self.rotations,
            ),
            self.verbose,
        )

        self.restore_terminal()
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
        for handle in (self.down, self.up):
            if handle is not None:
                try:
                    handle.close()
                except OSError:
                    pass


def parse_args(argv):
    parser = argparse.ArgumentParser(
        prog="mosh-bridge.py",
        description="Relay UDP datagrams between a mosh-server and the a-Shell mosh client.",
    )
    parser.add_argument("--host", required=True, help="server address or host name")
    parser.add_argument("--port", required=True, type=int, help="server UDP port")
    parser.add_argument("--down", required=True, help="file the bridge appends frames to")
    parser.add_argument("--up", required=True, help="file the bridge reads frames from")
    parser.add_argument(
        "--connect-timeout",
        type=float,
        default=30.0,
        help="give up if no client connects within this many seconds (default 30)",
    )
    parser.add_argument(
        "--idle-timeout",
        type=float,
        default=30.0,
        help="give up if the client goes silent for this many seconds (default 30)",
    )
    parser.add_argument(
        "--rotate-bytes",
        type=int,
        default=DEFAULT_ROTATE_BYTES,
        help="move a channel file to its other generation once it holds this many "
        "bytes (default %d, minimum %d)" % (DEFAULT_ROTATE_BYTES, MIN_ROTATE_BYTES),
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
