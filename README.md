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
  ┌───────────────────────────────┐          ┌──────────────┐
  │ mosh (launcher, sh)           │  ssh     │ mosh-server  │
  │  ├─ mosh-bridge.py (python3)  │◄────────►│              │
  │  │    UDP socket ◄────────────┼─── UDP ──┼─────────────►│
  │  │    two FIFOs               │          │              │
  │  └─ mosh-client.wasm3 (wasmkit)│         │              │
  │       terminal ◄──► bridge    │          └──────────────┘
  └───────────────────────────────┘
```

## Status

- The client builds for the host and for `wasm32-wasip1`, and passes an
  end-to-end test against a real `mosh-server`: session setup, command round
  trip, resize propagation, output larger than one datagram, and clean
  shutdown. Both builds are exercised by `scripts/test.sh`; the WebAssembly
  build runs under Node's WASI with a stand-in for a-Shell's `ashell_v1`
  imports.
- It has **not** been run on an iOS device yet. See
  [What still needs a device](#what-still-needs-a-device) for the exact list.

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
them. The client therefore speaks mosh's protocol over two FIFOs to a native
process that owns the UDP socket:

- `down`, bridge → client, opened read-only by the client,
- `up`, client → bridge, opened write-only by the client.

Both are byte streams, so each datagram is framed:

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
| `Q` | client → bridge | the client is exiting |
| `E` | bridge → client | the bridge is terminating, payload is a message |
| `W` | bridge → client | a non-fatal problem, payload is a message |
| `S` | bridge → client | the last datagram did not fit the path MTU |

A Python bridge rather than a-Shell's `nc -u` for one reason: `nc` reads at
most 1024 bytes per call on Apple platforms, while mosh's datagrams are up to
1252 bytes, and `nc` cannot preserve datagram boundaries on a pipe. The bridge
does both, and also lets the client ask for a socket rebind.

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

## What still needs a device

Everything below is verified in a-Shell's and WasmKit's sources, but only a
device can confirm it:

1. `wasmkit` accepts a module built with `-fwasm-exceptions
   -mllvm=-wasm-use-legacy-eh=false` and a 1 MiB stack.
2. `path_open` on a FIFO works under `wasmkit`, and `poll_oneoff` waits on it.
3. `ashell_v1.tty_raw` and `tty_size` behave as documented (the Node test
   harness implements them itself).
4. `os.mkfifo()` and UDP sockets work for python3 inside the app container.
5. The launcher's background job (`python3 … &`) and `sleep 0.1` work in
   a-Shell's dash.
6. a-Shell's `ssh` passes a single remote command operand through unchanged
   and honours `-n`, `-tt`, `-p`, `-i` and `-o`.

If something in that list fails, the failure is in the launcher or the bridge,
not in the client: the client itself is exercised end to end on the host.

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
