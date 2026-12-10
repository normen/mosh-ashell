#!/bin/sh
# Copy the subset of upstream mosh that the a-Shell client needs into client/mosh.
#
#   scripts/vendor-mosh.sh [path-to-mosh-checkout]
#
# The checkout must be at the commit recorded in client/mosh/VENDORED.md.
# Files that the port replaces (network layer, terminal display init, frontend,
# protobufs, autotools config) are deliberately not copied.
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
src=${1:-/tmp/opencode/research/mosh}
dst=$here/client/mosh

if [ ! -f "$src/src/frontend/stmclient.cc" ]; then
    echo "usage: $0 <mosh checkout>" >&2
    exit 1
fi

commit=$(git -C "$src" rev-parse HEAD 2>/dev/null || echo unknown)
rm -rf "$dst"
mkdir -p "$dst"

copy() {
    mkdir -p "$dst/$(dirname "$1")"
    cp "$src/$1" "$dst/$1"
}

# crypto: AES-OCB (mosh's own implementation, no OpenSSL), base64, PRNG
for f in ae.h base64.cc base64.h byteorder.h crypto.cc crypto.h ocb_internal.cc prng.h; do
    copy "src/crypto/$f"
done

# network: state-synchronisation transport. network.{h,cc} is replaced by
# client/compat/src/network/network.h + client/src/network_bridge.cc.
for f in compressor.cc compressor.h networktransport.h networktransport-impl.h \
         transportfragment.cc transportfragment.h transportsender.h \
         transportsender-impl.h transportstate.h; do
    copy "src/network/$f"
done

# state synchronisation
for f in completeterminal.cc completeterminal.h user.cc user.h; do
    copy "src/statesync/$f"
done

# terminal emulation. terminaldisplayinit.cc (ncurses/terminfo) is replaced by
# client/src/terminaldisplayinit.cc.
for f in parseraction.cc parseraction.h parser.cc parser.h parserstate.cc \
         parserstatefamily.h parserstate.h parsertransition.h terminal.cc \
         terminaldispatcher.cc terminaldispatcher.h terminaldisplay.cc \
         terminaldisplay.h terminalframebuffer.cc terminalframebuffer.h \
         terminalfunctions.cc terminal.h terminaluserinput.cc \
         terminaluserinput.h; do
    copy "src/terminal/$f"
done

# prediction / notification overlays
for f in terminaloverlay.cc terminaloverlay.h; do
    copy "src/frontend/$f"
done

# small utilities
for f in dos_assert.h fatal_assert.h swrite.cc swrite.h timestamp.cc timestamp.h; do
    copy "src/util/$f"
done

# reference copies of the wire format definitions and the licence
for f in hostinput.proto transportinstruction.proto userinput.proto; do
    copy "src/protobufs/$f"
done
copy COPYING

cat > "$dst/VENDORED.md" <<EOF
# Vendored mosh sources

Copied by \`scripts/vendor-mosh.sh\` from https://github.com/mobile-shell/mosh

    commit: $commit

Only the files the client needs are kept, unmodified. The port supplies its own
versions of:

| upstream file                     | replaced by                                          |
| --------------------------------- | ---------------------------------------------------- |
| \`src/network/network.{h,cc}\`      | \`client/compat/src/network/network.h\`, \`client/src/network_bridge.cc\` |
| \`src/frontend/stmclient.{h,cc}\`   | \`client/src/stmclient.{h,cc}\`                       |
| \`src/frontend/mosh-client.cc\`    | \`client/src/main.cc\`                                |
| \`src/terminal/terminaldisplayinit.cc\` | \`client/src/terminaldisplayinit.cc\`            |
| \`src/protobufs/*.pb.{h,cc}\`      | \`client/compat/src/protobufs/*.pb.h\`, \`client/src/protobuf_mini.cc\` |
| \`src/include/config.h\`           | \`client/compat/src/include/config.h\`                |
| OpenSSL / CommonCrypto / nettle   | \`client/compat/nettle/aes.h\`, \`client/src/aes_mini.cc\` |

Two headers in \`client/compat\` are not mosh's: \`nettle/aes.h\` (the AES
interface mosh's OCB code expects) and \`sys/resource.h\` (wasi-libc declares
getrlimit/setrlimit but does not implement them).

mosh is Copyright 2012 Keith Winstein and contributors, GPL-3.0-or-later; see
\`COPYING\` in this directory.
EOF

echo "vendored mosh $commit into $dst"
