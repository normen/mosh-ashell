#!/bin/sh
# Fetch and verify the zlib sources used by the WebAssembly build.
#
#   scripts/fetch-zlib.sh [destination]
#
# The official wasi-sdk sysroot does not ship libz, and mosh compresses its
# state diffs with zlib's compress()/uncompress(), so the sources are compiled
# into the client. Native builds use the system zlib instead.
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
dest=${1:-$here/.deps/zlib}

version=1.3.1
url=https://github.com/madler/zlib/releases/download/v$version/zlib-$version.tar.gz
sha256=9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23

workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

echo "fetching zlib $version"
curl -fsSL "$url" -o "$workdir/zlib.tar.gz"

echo "$sha256  $workdir/zlib.tar.gz" | sha256sum -c -

mkdir -p "$dest"
tar xzf "$workdir/zlib.tar.gz" -C "$workdir"
cp "$workdir/zlib-$version"/*.c "$workdir/zlib-$version"/*.h "$dest/"
cp "$workdir/zlib-$version/LICENSE" "$dest/zlib-LICENSE"

echo "zlib $version unpacked into $dest"
