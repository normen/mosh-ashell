#!/bin/sh
# Build and test the mosh client.
#
#   scripts/test.sh
#   WASI_SDK=/path/to/wasi-sdk scripts/test.sh    # also test the wasm build
#
# Needs: a C++17 compiler, zlib, python3, and mosh-server for the end-to-end
# tests. The WebAssembly build additionally needs a wasi-sdk with LLVM 22 or
# newer and node (to run the module under a WASI runtime).
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
cd "$here"

cxx=${CXX:-g++}

echo "== building the native client"
make -C client native CXX="$cxx"

echo
echo "== AES known-answer test"
mkdir -p client/build
"$cxx" -std=c++17 -O2 -Wall -Wextra -Iclient/compat -o client/build/test_aes \
    tests/test_aes.cc client/src/aes_mini.cc
client/build/test_aes

echo
echo "== channel load test"
"$cxx" -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter -Iclient/src -o client/build/test_channel \
    tests/test_channel.cc client/src/bridge.cc client/src/platform_posix.cc
client/build/test_channel runtime/bridge/mosh-bridge.py

echo
echo "== launcher options"
sh tests/test_launcher.sh

echo
echo "== end-to-end test, native client"
python3 tests/e2e.py --client client/build/native/mosh-client

if [ -n "${WASI_SDK:-}" ]; then
    echo
    echo "== building the WebAssembly client"
    [ -f .deps/zlib/zlib.h ] || ./scripts/fetch-zlib.sh
    make -C client wasm WASI_SDK="$WASI_SDK"

    if command -v node >/dev/null 2>&1; then
        echo
        echo "== end-to-end test, WebAssembly client under node"
        python3 tests/e2e.py --client client/build/wasm/mosh-client.wasm --runner node
    else
        echo "node is not installed; skipping the WebAssembly end-to-end test"
    fi
else
    echo
    echo "WASI_SDK is not set; skipping the WebAssembly build"
fi

echo
echo "all tests passed"
