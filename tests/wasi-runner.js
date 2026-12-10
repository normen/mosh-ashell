#!/usr/bin/env node
/*
 * Runs the mosh client under Node's WASI, standing in for a-Shell's `wasmkit`.
 *
 *   node tests/wasi-runner.js client/build/wasm/mosh-client.wasm [client args...]
 *
 * The client imports two functions from the module "ashell_v1" that a-Shell's
 * wasmkit provides (see client/include/ashell.h):
 *
 *   tty_raw(enabled)   switch direct key input on or off
 *   tty_size(size[2])  write columns and rows
 *
 * Node has no such module, so this harness implements both on top of the
 * terminal Node itself was started on. That makes the end-to-end test exercise
 * the same code path as the device, minus a-Shell's own plumbing.
 */

"use strict";

const { spawnSync } = require("node:child_process");
const fs = require("node:fs");
const { WASI } = require("node:wasi");

function fail(message) {
  process.stderr.write(`wasi-runner: ${message}\n`);
  process.exit(1);
}

const argv = process.argv.slice(2);
if (argv.length < 1) {
  fail("usage: node wasi-runner.js <client.wasm> [client arguments...]");
}

const wasmPath = argv[0];
const clientArgs = argv.slice(1);

let wasmBytes;
try {
  wasmBytes = fs.readFileSync(wasmPath);
} catch (error) {
  fail(`cannot read ${wasmPath}: ${error.message}`);
}

/* The client is a WASI command: argv[0] is the module, the rest are its args. */
const wasi = new WASI({
  version: "preview1",
  args: [wasmPath, ...clientArgs],
  env: process.env,
  preopens: { "/": "/" },
});

/* Filled in once the instance exists; the imports are only called after that. */
let memory = null;

/*
 * a-Shell reports the live window size. Node's process.stdout.getWindowSize()
 * caches the size it saw at start-up, so ask the terminal instead.
 */
function currentWindowSize() {
  let columns = Number(process.env.COLUMNS) || 80;
  let rows = Number(process.env.LINES) || 24;

  if (process.stdin.isTTY) {
    const result = spawnSync("stty", ["size"], {
      encoding: "utf8",
      stdio: ["inherit", "pipe", "ignore"],
    });
    if (result.status === 0 && typeof result.stdout === "string") {
      const parts = result.stdout.trim().split(/\s+/);
      if (parts.length === 2) {
        const parsedRows = Number(parts[0]);
        const parsedColumns = Number(parts[1]);
        if (parsedRows > 0 && parsedColumns > 0) {
          rows = parsedRows;
          columns = parsedColumns;
        }
      }
    }
  }
  return { columns, rows };
}

function ttySize(pointer) {
  if (memory === null) {
    return -21; /* EFAULT */
  }
  const { columns, rows } = currentWindowSize();
  if (process.env.MOSH_RUNNER_DEBUG) {
    process.stderr.write(`wasi-runner: tty_size -> ${columns}x${rows}\n`);
  }

  const view = new DataView(memory.buffer, pointer, 8);
  view.setUint32(0, columns, true);
  view.setUint32(4, rows, true);
  return 0;
}

function ttyRaw(enabled) {
  if (process.stdin.isTTY && typeof process.stdin.setRawMode === "function") {
    try {
      process.stdin.setRawMode(enabled !== 0);
    } catch (error) {
      return -5; /* EIO */
    }
  }
  return 0;
}

const imports = {
  wasi_snapshot_preview1: wasi.wasiImport,
  ashell_v1: {
    tty_size: ttySize,
    tty_raw: ttyRaw,
  },
};

let instance;
try {
  const module = new WebAssembly.Module(wasmBytes);
  instance = new WebAssembly.Instance(module, imports);
} catch (error) {
  fail(`cannot instantiate ${wasmPath}: ${error.message}`);
}

memory = instance.exports.memory;

try {
  wasi.start(instance);
} catch (error) {
  if (error && typeof error.code === "string" && error.code.startsWith("ERR_WASI")) {
    /* proc_exit() unwinds as an exception; the exit status is in exitCode. */
    if (typeof error.exitCode === "number") {
      process.exitCode = error.exitCode;
    }
  } else {
    throw error;
  }
}
