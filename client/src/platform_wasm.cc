/*
 * a-Shell implementation of the platform layer.
 *
 * Compiled into the WebAssembly build. Everything here is either plain WASI
 * (clock, open, read, write, poll_oneoff) or one of the two imports that
 * a-Shell's `wasmkit` command provides in the module "ashell_v1":
 *
 *   tty_raw   direct key input without a-Shell's line editing
 *   tty_size  current window size in character cells
 *
 * See client/include/ashell.h and holzschu/WasmKitCommand.
 */

#include "platform.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <fcntl.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include <wasi/api.h>

#include "ashell.h"

namespace platform {

namespace {

int g_down_fd = -1;
int g_up_fd = -1;

const uint64_t kClockUserdata = ~static_cast<uint64_t>( 0 );

bool set_nonblocking( int fd )
{
  return __wasi_fd_fdstat_set_flags( static_cast<__wasi_fd_t>( fd ), __WASI_FDFLAGS_NONBLOCK )
         == __WASI_ERRNO_SUCCESS;
}

/* The launcher creates the FIFOs just before the pipeline starts, so a short
   retry covers the window in which they do not exist yet. */
int open_fifo( const std::string& path, std::string* error )
{
  for ( int attempt = 0; attempt < 50; attempt++ ) {
    const int fd = ::open( path.c_str(), O_RDWR );
    if ( fd >= 0 ) {
      return fd;
    }
    if ( errno != ENOENT ) {
      break;
    }
    sleep_ms( 100 );
  }
  *error = "cannot open " + path + ": " + strerror( errno );
  return -1;
}

} /* namespace */

uint64_t now_ms( void )
{
  struct timespec tp;
  if ( clock_gettime( CLOCK_MONOTONIC, &tp ) != 0 ) {
    return 0;
  }
  return static_cast<uint64_t>( tp.tv_sec ) * 1000 + static_cast<uint64_t>( tp.tv_nsec ) / 1000000;
}

bool tty_raw( bool enable )
{
  /* Negative return values are WASI errno codes; -59 (ENOTTY) means a-Shell
     does not consider stdin a terminal. */
  return ashell_tty_raw( enable ? 1 : 0 ) >= 0;
}

bool tty_size( int* columns, int* rows )
{
  uint32_t size[2] = { 0, 0 };
  if ( ashell_tty_size( size ) >= 0 && size[0] > 0 && size[1] > 0 ) {
    *columns = static_cast<int>( size[0] );
    *rows = static_cast<int>( size[1] );
    return true;
  }

  /* No terminal (or an older host): fall back to the environment a-Shell
     publishes for the session. */
  const char* env_columns = getenv( "COLUMNS" );
  const char* env_rows = getenv( "LINES" );
  if ( env_columns == nullptr || env_rows == nullptr ) {
    return false;
  }
  const int c = atoi( env_columns );
  const int r = atoi( env_rows );
  if ( c <= 0 || r <= 0 ) {
    return false;
  }
  *columns = c;
  *rows = r;
  return true;
}

bool open_bridge( const std::string& down_path, const std::string& up_path, std::string* error )
{
  close_bridge();

  /*
   * Both descriptors are opened read-write. A FIFO opened O_RDWR never blocks
   * and never reports end-of-file, so neither side can hang waiting for the
   * other to show up; the client learns that the bridge is gone from its own
   * terminal output stream, which the bridge relays.
   */
  const int down = open_fifo( down_path, error );
  if ( down < 0 ) {
    return false;
  }
  const int up = open_fifo( up_path, error );
  if ( up < 0 ) {
    ::close( down );
    return false;
  }

  if ( !set_nonblocking( down ) || !set_nonblocking( up ) ) {
    *error = "cannot switch the bridge descriptors to non-blocking mode";
    ::close( down );
    ::close( up );
    return false;
  }

  g_down_fd = down;
  g_up_fd = up;
  return true;
}

void close_bridge( void )
{
  if ( g_down_fd >= 0 ) {
    ::close( g_down_fd );
    g_down_fd = -1;
  }
  if ( g_up_fd >= 0 ) {
    ::close( g_up_fd );
    g_up_fd = -1;
  }
}

int bridge_down_fd( void )
{
  return g_down_fd;
}

int bridge_up_fd( void )
{
  return g_up_fd;
}

int poll_fds( const int* fds, const int* events, int* revents, int count, int timeout_ms )
{
  /* Up to two subscriptions per descriptor (read and write) plus one clock. */
  __wasi_subscription_t subscriptions[2 * 8 + 1];
  size_t subscription_count = 0;
  size_t subscription_owner[2 * 8 + 1];

  for ( int i = 0; i < count; i++ ) {
    revents[i] = 0;

    if ( events[i] & kPollIn ) {
      __wasi_subscription_t& s = subscriptions[subscription_count];
      memset( &s, 0, sizeof( s ) );
      s.userdata = static_cast<__wasi_userdata_t>( i );
      s.u.tag = __WASI_EVENTTYPE_FD_READ;
      s.u.u.fd_read.file_descriptor = static_cast<__wasi_fd_t>( fds[i] );
      subscription_owner[subscription_count] = static_cast<size_t>( i );
      subscription_count++;
    }
    if ( events[i] & kPollOut ) {
      __wasi_subscription_t& s = subscriptions[subscription_count];
      memset( &s, 0, sizeof( s ) );
      s.userdata = static_cast<__wasi_userdata_t>( i );
      s.u.tag = __WASI_EVENTTYPE_FD_WRITE;
      s.u.u.fd_write.file_descriptor = static_cast<__wasi_fd_t>( fds[i] );
      subscription_owner[subscription_count] = static_cast<size_t>( i );
      subscription_count++;
    }
  }

  if ( timeout_ms >= 0 ) {
    __wasi_subscription_t& s = subscriptions[subscription_count];
    memset( &s, 0, sizeof( s ) );
    s.userdata = kClockUserdata;
    s.u.tag = __WASI_EVENTTYPE_CLOCK;
    s.u.u.clock.id = __WASI_CLOCKID_MONOTONIC;
    s.u.u.clock.timeout = static_cast<__wasi_timestamp_t>( timeout_ms ) * 1000000ULL;
    s.u.u.clock.precision = 1000000ULL;
    s.u.u.clock.flags = 0; /* relative */
    subscription_owner[subscription_count] = static_cast<size_t>( -1 );
    subscription_count++;
  }

  if ( subscription_count == 0 ) {
    return 0;
  }

  __wasi_event_t results[2 * 8 + 1];
  size_t result_count = 0;
  const __wasi_errno_t err
    = __wasi_poll_oneoff( subscriptions, results, subscription_count, &result_count );
  if ( err != __WASI_ERRNO_SUCCESS ) {
    return -1;
  }

  int count_ready = 0;
  for ( size_t i = 0; i < result_count; i++ ) {
    const __wasi_event_t& event = results[i];
    if ( event.userdata == kClockUserdata ) {
      continue; /* the timeout simply expired */
    }
    const size_t owner = static_cast<size_t>( event.userdata );
    if ( owner >= static_cast<size_t>( count ) ) {
      continue;
    }

    int bits = 0;
    if ( event.error != __WASI_ERRNO_SUCCESS ) {
      bits |= kPollErr;
    } else if ( event.type == __WASI_EVENTTYPE_FD_READ ) {
      bits |= kPollIn;
      if ( event.fd_readwrite.flags & __WASI_EVENTRWFLAGS_FD_READWRITE_HANGUP ) {
        bits |= kPollHup;
      }
    } else if ( event.type == __WASI_EVENTTYPE_FD_WRITE ) {
      bits |= kPollOut;
      if ( event.fd_readwrite.flags & __WASI_EVENTRWFLAGS_FD_READWRITE_HANGUP ) {
        bits |= kPollHup;
      }
    }

    const int before = revents[owner];
    revents[owner] |= bits;
    if ( before == 0 && revents[owner] != 0 ) {
      count_ready++;
    }
  }
  return count_ready;
}

void sleep_ms( int milliseconds )
{
  if ( milliseconds <= 0 ) {
    return;
  }

  __wasi_subscription_t subscription;
  memset( &subscription, 0, sizeof( subscription ) );
  subscription.userdata = kClockUserdata;
  subscription.u.tag = __WASI_EVENTTYPE_CLOCK;
  subscription.u.u.clock.id = __WASI_CLOCKID_MONOTONIC;
  subscription.u.u.clock.timeout = static_cast<__wasi_timestamp_t>( milliseconds ) * 1000000ULL;
  subscription.u.u.clock.precision = 1000000ULL;
  subscription.u.u.clock.flags = 0;

  __wasi_event_t event;
  size_t event_count = 0;
  const __wasi_errno_t ignored = __wasi_poll_oneoff( &subscription, &event, 1, &event_count );
  (void)ignored;
}

void diag( const char* message )
{
  fputs( message, stderr );
  fflush( stderr );
}

} /* namespace platform */

/*
 * wasi-libc declares getrlimit() and setrlimit() but does not implement them.
 * mosh's crypto.cc calls them to disable core dumps; inside an iOS app
 * container there is nothing to disable, so these stubs report success.
 */
extern "C" {

int getrlimit( int resource, struct rlimit* rlp )
{
  (void)resource;
  if ( rlp != nullptr ) {
    rlp->rlim_cur = 0;
    rlp->rlim_max = 0;
  }
  return 0;
}

int setrlimit( int resource, const struct rlimit* rlp )
{
  (void)resource;
  (void)rlp;
  return 0;
}

} /* extern "C" */
