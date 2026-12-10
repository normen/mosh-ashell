#!/bin/sh
# Build the WebAssembly client and prepare it for a GitHub release.
#
#   WASI_SDK=/path/to/wasi-sdk scripts/release.sh [output-file]
#
# Uploads `mosh-client.wasm3` as an asset of the release that
# pkg/packages/mosh downloads from $PKG_ASSET_SERVER, and pass the printed
# checksum as $MOSH_CLIENT_SHA256 when installing.
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
cd "$here"

if [ -z "${WASI_SDK:-}" ]; then
    echo "release.sh: set WASI_SDK to a wasi-sdk with LLVM 22 or newer" >&2
    exit 1
fi

output=${1:-mosh-client.wasm3}

[ -f .deps/zlib/zlib.h ] || ./scripts/fetch-zlib.sh
make -C client wasm WASI_SDK="$WASI_SDK"

cp client/build/wasm/mosh-client.wasm "$output"

checksum=$(python3 -c 'import hashlib, sys
with open(sys.argv[1], "rb") as handle:
    print(hashlib.sha256(handle.read()).hexdigest())' "$output")

cat <<EOF

built $output ($(wc -c <"$output") bytes)

    sha256: $checksum

Publish it as a release asset named mosh-client.wasm3, then install with

    PKG_ASSET_SERVER=https://github.com/OWNER/REPO/releases/download/TAG \\
    MOSH_CLIENT_SHA256=$checksum \\
    PKG_SERVER=https://raw.githubusercontent.com/OWNER/REPO/main/pkg/ \\
    pkg install mosh
EOF
