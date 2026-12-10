/*
 * Platform layer: the few things the mosh client needs from the system that
 * differ between a-Shell's WebAssembly host and a normal Unix process.
 *
 *   - terminal: raw key delivery and window size
 *   - the bridge channel files
 *   - poll() with a timeout
 *   - a monotonic clock
 *
 * Two implementations are provided and one is compiled:
 *   platform_wasm.cc   a-Shell (wasmkit): ashell_v1 imports, WASI poll_oneoff
 *   platform_posix.cc  native builds, used for testing against mosh-server
 */

#ifndef MOSH_ASHELL_PLATFORM_H
#define MOSH_ASHELL_PLATFORM_H

#include <cstdint>
#include <string>

namespace platform {

enum PollEvent {
  kPollIn = 1,
  kPollOut = 2,
  kPollErr = 4,
  kPollHup = 8,
};

/* Monotonic milliseconds. Same time base as mosh's timestamp(). */
uint64_t now_ms( void );

/* Switches direct key input on or off. Returns false when the platform
   cannot do it (for example when stdin is not a terminal). */
bool tty_raw( bool enable );

/* Current terminal size in character cells. Returns false when unknown. */
bool tty_size( int* columns, int* rows );

/*
 * The channel files. Each direction is a pair of generations, <base>.0 and
 * <base>.1, of which one is in use at a time; see bridge.h for why.
 *
 * They are regular files, not FIFOs: a read from a regular file returns
 * whatever has been written so far and never blocks, which is what a-Shell's
 * host needs — it neither reports a FIFO as readable to poll nor honours
 * non-blocking mode on one.
 */
enum ChannelMode {
  kChannelRead,   /* read from offset 0 */
  kChannelAppend, /* append, creating the file when it does not exist */
};

/*
 * Opens one channel file. With `wait`, a file that does not exist yet is
 * retried for a few seconds, which covers a pipeline that starts the client
 * before the bridge. Returns -1 and fills `error` on failure.
 */
int open_channel( const std::string& path, ChannelMode mode, bool wait, std::string* error );
void close_channel( int fd );

/*
 * Waits for readiness of `count` descriptors, or for `timeout_ms`
 * milliseconds (negative waits forever). `events` and `revents` use
 * PollEvent bits. Returns the number of ready descriptors, or -1 on error.
 */
int poll_fds( const int* fds, const int* events, int* revents, int count, int timeout_ms );

/* Sleeps for the given number of milliseconds. */
void sleep_ms( int milliseconds );

/* Writes a diagnostic to stderr, which is the terminal. */
void diag( const char* message );

} /* namespace platform */

#endif /* MOSH_ASHELL_PLATFORM_H */
