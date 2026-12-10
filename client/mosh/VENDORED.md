# Vendored mosh sources

Copied by `scripts/vendor-mosh.sh` from https://github.com/mobile-shell/mosh

    commit: decd9b705eb81626f694335b8d5940538beb06da

Only the files the client needs are kept, unmodified. The port supplies its own
versions of:

| upstream file                     | replaced by                                          |
| --------------------------------- | ---------------------------------------------------- |
| `src/network/network.{h,cc}`      | `client/compat/src/network/network.h`, `client/src/network_bridge.cc` |
| `src/frontend/stmclient.{h,cc}`   | `client/src/stmclient.{h,cc}`                       |
| `src/frontend/mosh-client.cc`    | `client/src/main.cc`                                |
| `src/terminal/terminaldisplayinit.cc` | `client/src/terminaldisplayinit.cc`            |
| `src/protobufs/*.pb.{h,cc}`      | `client/compat/src/protobufs/*.pb.h`, `client/src/protobuf_mini.cc` |
| `src/include/config.h`           | `client/compat/src/include/config.h`                |
| OpenSSL / CommonCrypto / nettle   | `client/compat/nettle/aes.h`, `client/src/aes_mini.cc` |

Two headers in `client/compat` are not mosh's: `nettle/aes.h` (the AES
interface mosh's OCB code expects) and `sys/resource.h` (wasi-libc declares
getrlimit/setrlimit but does not implement them).

mosh is Copyright 2012 Keith Winstein and contributors, GPL-3.0-or-later; see
`COPYING` in this directory.
