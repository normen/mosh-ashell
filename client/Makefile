# Build the a-Shell mosh client.
#
#   make native                     host build, used by tests/e2e.sh
#   make wasm WASI_SDK=/path/to/sdk WebAssembly build for a-Shell's `wasmkit`
#   make clean
#
# The WebAssembly build compiles zlib from source because the official
# wasi-sdk sysroot does not ship libz. Run scripts/fetch-zlib.sh once, or point
# ZLIB_DIR at an unpacked zlib source tree.
#
# The WebAssembly build needs LLVM 22 or newer: a-Shell's `wasmkit` only accepts
# the new exception-handling proposal, selected with
# -mllvm=-wasm-use-legacy-eh=false. holzschu/wasi-sdk (the toolchain a-Shell
# itself uses) and the official wasi-sdk-33 both qualify.

MOSH_DIR   := mosh
COMPAT_DIR := compat
SRC_DIR    := src

MOSH_SOURCES := $(wildcard $(MOSH_DIR)/src/crypto/*.cc) \
                $(wildcard $(MOSH_DIR)/src/network/*.cc) \
                $(wildcard $(MOSH_DIR)/src/statesync/*.cc) \
                $(wildcard $(MOSH_DIR)/src/terminal/*.cc) \
                $(wildcard $(MOSH_DIR)/src/frontend/*.cc) \
                $(wildcard $(MOSH_DIR)/src/util/*.cc)

PORT_SOURCES := $(SRC_DIR)/aes_mini.cc \
                $(SRC_DIR)/bridge.cc \
                $(SRC_DIR)/main.cc \
                $(SRC_DIR)/network_bridge.cc \
                $(SRC_DIR)/protobuf_mini.cc \
                $(SRC_DIR)/stmclient.cc \
                $(SRC_DIR)/terminaldisplayinit.cc

# compat comes first: it holds the replacements for the mosh headers the port
# does not use (config.h, network.h, the generated protobufs). mosh's prng.h
# includes "config.h" by that name, hence the extra -I.
INCLUDES := -I$(COMPAT_DIR) -I$(COMPAT_DIR)/src/include -I$(MOSH_DIR) -I$(SRC_DIR) -Iinclude

# mosh's transportfragment.cc uses memcpy() without including <cstring>.
WARNINGS := -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
CXXFLAGS ?= -O2
ALL_CXXFLAGS = -std=c++17 -include cstring $(CXXFLAGS) $(WARNINGS) $(INCLUDES)

BUILD ?= build

.PHONY: all native wasm clean
all: native

# ---------------------------------------------------------------- native ----

NATIVE_DIR      := $(BUILD)/native
NATIVE_CXX      ?= g++
NATIVE_PLATFORM := $(SRC_DIR)/platform_posix.cc
NATIVE_LDLIBS   ?= -lz

native: $(NATIVE_DIR)/mosh-client

$(NATIVE_DIR)/mosh-client: $(MOSH_SOURCES) $(PORT_SOURCES) $(NATIVE_PLATFORM) $(wildcard $(SRC_DIR)/*.h) \
                          $(wildcard $(COMPAT_DIR)/src/*/*.h) $(wildcard $(COMPAT_DIR)/nettle/*.h)
	@mkdir -p $(NATIVE_DIR)
	$(NATIVE_CXX) $(ALL_CXXFLAGS) -o $@ \
	    $(MOSH_SOURCES) $(PORT_SOURCES) $(NATIVE_PLATFORM) $(NATIVE_LDLIBS)

# ------------------------------------------------------------------ wasm ----

WASI_SDK      ?= /opt/wasi-sdk
WASM_DIR      := $(BUILD)/wasm
WASM_CXX      := $(WASI_SDK)/bin/clang++
WASM_CC       := $(WASI_SDK)/bin/clang
WASM_PLATFORM := $(SRC_DIR)/platform_wasm.cc

WASM_TARGET := wasm32-wasip1
WASM_FLAGS  := --target=$(WASM_TARGET) -fwasm-exceptions -mllvm=-wasm-use-legacy-eh=false
# mosh's terminal emulation and OCB code put a few kilobytes on the stack, and
# the default WebAssembly stack is 64 KiB. Give the client a megabyte.
WASM_LDFLAGS := -Wl,-z,stack-size=1048576
# mosh's networktransport.h includes <csignal>; wasi-libc only offers a signal
# emulation layer. The port never raises or handles signals.
WASM_DEFS   := -D_WASI_EMULATED_SIGNAL
WASM_LIBS   := -lwasi-emulated-signal -lunwind

ZLIB_DIR     ?= ../.deps/zlib
ZLIB_SOURCES := adler32.c compress.c crc32.c deflate.c inffast.c inflate.c inftrees.c trees.c uncompr.c zutil.c
ZLIB_OBJECTS := $(addprefix $(WASM_DIR)/zlib/,$(ZLIB_SOURCES:.c=.o))

wasm: $(WASM_DIR)/mosh-client.wasm

$(WASM_DIR)/zlib/%.o: $(ZLIB_DIR)/%.c
	@mkdir -p $(dir $@)
	$(WASM_CC) $(WASM_TARGET:%=--target=%) -O2 -I$(ZLIB_DIR) -c $< -o $@

$(WASM_DIR)/mosh-client.wasm: $(MOSH_SOURCES) $(PORT_SOURCES) $(WASM_PLATFORM) $(ZLIB_OBJECTS) \
                             $(wildcard $(SRC_DIR)/*.h) $(wildcard $(COMPAT_DIR)/src/*/*.h) \
                             $(wildcard $(COMPAT_DIR)/nettle/*.h) $(wildcard $(COMPAT_DIR)/sys/*.h) \
                             $(wildcard include/*.h)
	@mkdir -p $(WASM_DIR)
	$(WASM_CXX) $(WASM_FLAGS) $(WASM_DEFS) $(ALL_CXXFLAGS) $(WASM_LDFLAGS) -I$(ZLIB_DIR) -o $@ \
	    $(MOSH_SOURCES) $(PORT_SOURCES) $(WASM_PLATFORM) $(ZLIB_OBJECTS) $(WASM_LIBS)

clean:
	rm -rf $(BUILD)
