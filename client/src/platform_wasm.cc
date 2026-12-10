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

const uint64_t kClockUserdata = ~static_cast<uint64_t>( 0 );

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

int open_channel( const std::string& path, ChannelMode mode, bool wait, std::string* error )
{
  /*
   * Regular files, not FIFOs: reading one never blocks and needs no
   * non-blocking mode, neither of which a-Shell's host provides for a FIFO.
   * The client reads the down file from its own offset and appends to the up
   * file; the bridge does the mirror image.
   */
  const int flags = ( mode == kChannelAppend ) ? ( O_WRONLY | O_APPEND | O_CREAT ) : O_RDONLY;
  const int attempts = wait ? 50 : 1;

  for ( int attempt = 0; attempt < attempts; attempt++ ) {
    const int fd = ::open( path.c_str(), flags, 0644 );
    if ( fd >= 0 ) {
      return fd;
    }
    if ( errno != ENOENT || !wait ) {
      break;
    }
    sleep_ms( 100 );
  }

  *error = "cannot open " + path + ": " + strerror( errno );
  return -1;
}

void close_channel( int fd )
{
  if ( fd >= 0 ) {
    ::close( fd );
  }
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
