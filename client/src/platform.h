/*
 * Platform layer: the few things the mosh client needs from the system that
 * differ between a-Shell's WebAssembly host and a normal Unix process.
 *
 *   - terminal: raw key delivery and window size
 *   - the two bridge FIFOs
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
 * Opens the bridge FIFOs:
 *   down_path is opened for reading  (bridge -> client)
 *   up_path   is opened for writing  (client -> bridge)
 * Both are put into non-blocking mode.
 */
bool open_bridge( const std::string& down_path, const std::string& up_path, std::string* error );
void close_bridge( void );
int bridge_down_fd( void );
int bridge_up_fd( void );

/* Puts a descriptor into non-blocking mode. Returns false when the platform
   cannot do it. */
bool set_nonblocking( int fd );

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
