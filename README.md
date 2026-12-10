# mosh for a-Shell

A [mosh](https://mosh.org) client for [a-Shell](https://github.com/holzschu/a-shell),
installable with a-Shell's `pkg` command.

mosh keeps a terminal session alive across network changes, suspends and
high-latency links: it replaces ssh's byte stream with a state-synchronisation
protocol over UDP, and predicts what the remote terminal is about to show so
that typing stays responsive.

The client is mosh's own protocol implementation and terminal emulation,
compiled to WebAssembly. WebAssembly has no sockets, so a small Python process
owns the UDP socket and relays datagrams to and from the client.

```
  a-Shell                                    remote host
  ┌───────────────────────────────────┐      ┌──────────────┐
  │ mosh (launcher, sh)               │ ssh  │ mosh-server  │
  │                                   │◄────►│              │
  │  wasmkit mosh-client.wasm3        │      │              │
  │    terminal in ▲                  │      │              │
  │    frames ─────┼──────────────────┐      │              │
  │                │                  ▼      │              │
  │  python3 mosh-bridge.py ──────────┘      │              │
  │    terminal out ◄── two files ◄──► UDP ◄─┼─── UDP ─────►│
  └───────────────────────────────────┘      └──────────────┘
```

The client and the bridge are the two halves of one pipeline, which is how they
run at the same time. Nothing flows through the pipe itself: the client keeps
the terminal on its input, sends its terminal output to the bridge as frames
over a file, and the bridge writes them to the terminal while it owns the UDP
socket.

## Status

- The client builds for the host and for `wasm32-wasip1`, and passes an
  end-to-end test against a real `mosh-server`: session setup, command round
  trip, resize propagation, output larger than one datagram, and clean
  shutdown. Both builds are exercised by `scripts/test.sh`; the WebAssembly
  build runs under Node's WASI with a stand-in for a-Shell's `ashell_v1`
  imports, wired the way the launcher wires it on the device.
- On an iPad, `mosh` carries a full session: `wasmkit` runs the client, the
  bridge owns the UDP socket, and the remote terminal is usable. Getting there
  took four changes that the device forced; they are described under
  [How it works](#how-it-works) and in [What the device taught
  us](#what-the-device-taught-us).

## Requirements

| | |
|---|---|
| a-Shell | iOS 18 or later, because the client runs under `wasmkit` |
| python3 | for the UDP bridge; present in both a-Shell and a-Shell mini |
| remote host | `mosh-server` (any mosh 1.2 or newer) |
| network | UDP between 60000 and 61000, or the range given to `--port` |

## Install

The repository doubles as a `pkg` server. Point a-Shell at it and install:

```sh
PKG_SERVER=https://raw.githubusercontent.com/normen/mosh-ashell/main/pkg/ pkg install mosh
```

The URL has to end with a slash: `pkg` appends `list` and `packages/NAME` to
it, so without one GitHub answers 404 and `pkg` reports
`Package mosh not found`. The same message appears when `PKG_SERVER` is not
set at all, because the default catalogue does not carry mosh.

If `pkg` keeps failing, install the same package without it:

```sh
curl -fsSL https://raw.githubusercontent.com/normen/mosh-ashell/main/pkg/install.sh | sh
```

`raw.githubusercontent.com` caches the `main` branch for five minutes, so a fix
that was just pushed may not be visible yet. When you need a specific version
right away, fetch it from the commit instead:

```sh
curl -fsSL https://raw.githubusercontent.com/normen/mosh-ashell/COMMIT/runtime/bin/mosh -o ~/Documents/bin/mosh
```

That installs

- `~/Documents/bin/mosh`, the launcher script,
- `~/Documents/bin/mosh-client.wasm3`, the client,
- `~/Documents/lib/mosh/mosh-bridge.py`, the UDP bridge,
- `~/Library/man/man1/mosh.1`, the manual page.

`pkg remove mosh` takes them away again.

The client binary is published as a GitHub release asset. `pkg/packages/mosh`
takes the asset base URL from `PKG_ASSET_SERVER` and the expected checksum from
`MOSH_CLIENT_SHA256`, so a fork can serve its own build:

```sh
PKG_ASSET_SERVER=https://github.com/OWNER/REPO/releases/download/0.1 \
MOSH_CLIENT_SHA256=<sha256 of mosh-client.wasm3> \
PKG_SERVER=https://raw.githubusercontent.com/OWNER/REPO/main/pkg/ \
pkg install mosh
```

To try a local build without publishing a release, copy the three files
yourself (from a-Shell, or over USB file sharing):

```sh
mkdir -p ~/Documents/bin ~/Documents/lib/mosh
cp mosh-client.wasm3 ~/Documents/bin/
cp runtime/bin/mosh ~/Documents/bin/
cp runtime/bridge/mosh-bridge.py ~/Documents/lib/mosh/
chmod +x ~/Documents/bin/mosh ~/Documents/lib/mosh/mosh-bridge.py
```

## Usage

```sh
mosh [options] [user@]host [command...]
```

```sh
mosh example.com
mosh -p 2222 -i ~/.ssh/id_ed25519 normen@example.com
mosh --predict=always example.com -- htop
```

`man mosh` (or `mosh --help`) lists the options. The escape key is Ctrl-^ by
default: `escape .` quits, `escape escape` sends the escape key itself.

## How it works

### Why a bridge

WASI has no sockets, and none of a-Shell's three WebAssembly runtimes provides
them. The client therefore speaks mosh's protocol over two files to a native
process that owns the UDP socket:

- `down`, bridge → client, which the client reads from its own offset,
- `up`, client → bridge, which the client appends to.

They are regular files, not FIFOs. A read from a regular file returns whatever
has been written so far and never blocks, which is what a-Shell's host needs:
it does not report a FIFO as readable to `poll`, and it does not honour
non-blocking mode on one either, so a read from a FIFO waits forever. The
bridge learns that the client is gone from its `Q` frame or from an idle
timeout; the client learns that the bridge is gone from its `E` frame or from a
queue that stops draining. The bridge exits with the status the client reports
in its `Q` frame, so the launcher can use the pipeline's exit status.

Both are byte streams, so every message is framed:

```
+------+-----------------+----------------+
| type | length (u32 BE) | payload        |
+------+-----------------+----------------+
```

| type | direction | meaning |
|---|---|---|
| `D` | both | a datagram |
| `R` | client → bridge | rebind the UDP socket (mosh's port hopping) |
| `H` | both | greeting |
| `T` | client → bridge | terminal output, which the bridge writes to the terminal |
| `Q` | client → bridge | the client is exiting, payload is its exit status |
| `E` | bridge → client | the bridge is terminating, payload is a message |
| `W` | bridge → client | a non-fatal problem, payload is a message |
| `S` | bridge → client | the last datagram did not fit the path MTU |

A Python bridge rather than a-Shell's `nc -u` for one reason: `nc` reads at
most 1024 bytes per call on Apple platforms, while mosh's datagrams are up to
1252 bytes, and `nc` cannot preserve datagram boundaries on a pipe. The bridge
does both, and also lets the client ask for a socket rebind.

### Why a pipeline

a-Shell's shell has no background jobs. dash is built with `TARGET_OS_IPHONE`,
and in that configuration `eval.c` never forks: it takes the `nofork` path for
every command, so `cmd &` runs `cmd` in the foreground. `ios_system` does not
parse `&` either. A pipeline is the one way to run two commands at once, which
is what the client and the bridge need, so the launcher runs

```sh
wasmkit mosh-client.wasm3 … | python3 mosh-bridge.py …
```

The client, as the first element of the pipeline, keeps the terminal on its
input — which is also what `tty_raw` and `tty_size` require. The bridge, as the
last element, writes to the terminal.

The pipe between them carries nothing. a-Shell hands a command its streams as
`thread_stdin` and `thread_stdout` rather than as descriptors 0 and 1, and it
redirects writes only: `write(1, …)` goes to the command's stdout, but
`read(0, …)` reads the app's stdin, not the pipeline. The client therefore
sends its terminal output as `T` frames, and the bridge writes them to
descriptor 1.

### Why no `cut`, `kill` or `mktemp`

The launcher and the package scripts only use commands that exist in both
a-Shell and a-Shell mini: `cat`, `chmod`, `curl`, `grep`, `head`, `mandocdb`,
`mkdir`, `python3`, `rm`, `sh`, `sleep`, `ssh`, `tr` and `wasmkit`. a-Shell has
no `cut`, `kill`, `mktemp` or `sha256sum`, so fields are split with shell
parameter expansion, nothing is killed, and the checksum is computed with
python3.

### Why `wasmkit`

a-Shell runs `foo.wasm` through its WebView runtime and `foo.wasm3` through
`wasm3`. Neither can host this client:

- the WebView route stubs `poll_oneoff` (it never waits), buffers a command's
  output in a temporary file instead of streaming it, and has no way to ask for
  raw key input;
- `wasm3` does not link `poll_oneoff` at all, so a module that imports it fails
  to instantiate.

`wasmkit` provides a real `poll_oneoff`, real pipes, non-blocking descriptors,
and two imports in the module `ashell_v1` that a terminal application needs:

- `tty_raw(enabled)` switches a-Shell to direct key input,
- `tty_size(size)` reports the window size; there is no resize event, so the
  client polls it.

The launcher therefore calls `wasmkit mosh-client.wasm3` explicitly, which is
also how a-Shell's own `coreutils` package ships a `wasmkit` command.

### What was replaced in mosh

Everything above the socket layer is upstream mosh, vendored unmodified from
commit `decd9b7` of mobile-shell/mosh (see `client/mosh/VENDORED.md`):

| upstream | replaced by | why |
|---|---|---|
| `src/network/network.{h,cc}` | `client/compat/src/network/network.h`, `client/src/network_bridge.cc` | no sockets; datagrams go through the bridge |
| `src/frontend/stmclient.{h,cc}` | `client/src/stmclient.{h,cc}` | no termios, no signals, no `select`; terminal and event loop come from the platform layer |
| `src/frontend/mosh-client.cc` | `client/src/main.cc` | new command line, UTF-8 locale setup |
| `src/terminal/terminaldisplayinit.cc` | `client/src/terminaldisplayinit.cc` | no terminfo or ncurses; the xterm capabilities are spelled out |
| generated protobufs | `client/compat/src/protobufs/*.pb.h`, `client/src/protobuf_mini.cc` | three tiny proto2 messages, no libprotobuf dependency |
| OpenSSL / CommonCrypto / nettle | `client/compat/nettle/aes.h`, `client/src/aes_mini.cc` | AES-128 behind nettle's API, so mosh's OCB code is unchanged |
| autoconf `config.h` | `client/compat/src/include/config.h` | the handful of macros the vendored sources read |

The protocol is untouched: same AES-128-OCB session, same sequence numbers and
timestamps, same fragmenter and state synchronisation, same terminal emulation
and prediction engine. A stock `mosh-server` cannot tell the difference.

## What the device taught us

The package works on an iPad, but only after four changes that a device forced
and that no amount of reading the sources would have shown:

- **a-Shell's shell has no background jobs.** dash is built with
  `TARGET_OS_IPHONE`, where `eval.c` never forks and takes the `nofork` path
  for every command, so `cmd &` runs `cmd` in the foreground. The client and
  the bridge run as a pipeline instead.
- **a-Shell has no `cut`**, and no `kill`, `mktemp` or `sha256sum` either. The
  launcher splits fields with shell parameter expansion and the installer
  checksums with python3.
- **a-Shell does not redirect `read(0)`** to a command's stdin; it redirects
  writes only. The bridge cannot read the pipeline it is part of, so the
  client's terminal output travels as `T` frames and the bridge writes them to
  descriptor 1.
- **a-Shell's host neither reports a FIFO as readable to `poll` nor honours
  non-blocking mode on one.** A read from the bridge's FIFO blocked forever, so
  the channel is a pair of regular files, which cannot block.

## What still needs a device

1. `ashell_v1.tty_size` reporting a resize: rotate the device or resize the
   window and check that the remote terminal follows. The Node test harness
   implements `tty_size` itself, so only a device can confirm it.

A session has been confirmed to stay up on a device. The channel files grow for
as long as it runs and are removed with the launcher's working directory
afterwards; nothing truncates them in between.

If something in that list fails, the failure is in the launcher, the bridge or
the host runtime, not in the client's protocol code, which is exercised end to
end on the host against a real `mosh-server`.

`mosh -v` is a debugging mode: it prints mosh's own per-send logging and the
first passes of the event loop on the terminal, which makes a session hard to
read. Use it to diagnose, not to work.

## Repository layout

```
client/                 the mosh client
  src/                  the port: main, stmclient, bridge transport, platform layer
  compat/               headers that replace mosh's (config, network, protobufs, AES)
  mosh/                 vendored upstream sources, unmodified
  include/ashell.h      a-Shell's ashell_v1 imports
  Makefile              `make native` and `make wasm`
runtime/
  bin/mosh              the launcher installed as ~/Documents/bin/mosh
  bridge/mosh-bridge.py the UDP bridge
pkg/                    a-Shell pkg server: list, packages/, uninstall/, man/
scripts/                vendor-mosh.sh, fetch-zlib.sh, test.sh
tests/                  end-to-end test, WASI harness, AES known-answer test
```

## Building

```sh
# host build, used by the tests
make -C client native

# WebAssembly build
./scripts/fetch-zlib.sh                      # zlib sources; the sysroot has no libz
make -C client wasm WASI_SDK=/path/to/wasi-sdk
```

The WebAssembly build needs LLVM 22 or newer, because a-Shell's `wasmkit` only
accepts the new exception-handling proposal. Both
[holzschu/wasi-sdk](https://github.com/holzschu/wasi-sdk) (the toolchain
a-Shell itself uses; macOS binaries) and the official
[wasi-sdk-33](https://github.com/WebAssembly/wasi-sdk/releases) (Linux, macOS)
qualify.

`scripts/vendor-mosh.sh <mosh checkout>` re-vendors the upstream sources at a
newer commit; the port's own files are not touched.

## Testing

```sh
scripts/test.sh                              # native build, AES test, end-to-end
WASI_SDK=/path/to/wasi-sdk scripts/test.sh   # also the WebAssembly build
```

`tests/e2e.py` starts a real `mosh-server` on the loopback interface, runs the
bridge and the client on a pty, and checks that

1. a session comes up and a remote command round trips,
2. resizing the terminal reaches the server,
3. output larger than one datagram survives fragmentation,
4. the session shuts down cleanly.

With `--runner node` it runs the WebAssembly build under Node's WASI, with
`tests/wasi-runner.js` standing in for a-Shell's `ashell_v1` imports.

## Limitations

- No suspend (`escape Ctrl-Z`): a WebAssembly command cannot be suspended.
- No explicit congestion notification: the bridge does not expose the ECN bit
  mosh's transport reads.
- One UDP socket at a time. mosh's port hopping is implemented as a rebind
  request to the bridge rather than as a second socket.
- Window size is polled every 250 ms instead of being signalled.
- The client only runs under `wasmkit`, so iOS 18 or later.

## Licence

The client is derived from mosh and is therefore GPL-3.0-or-later; see
[LICENSE](LICENSE) and [NOTICE](NOTICE).
