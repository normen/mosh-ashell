/*
 * Native implementation of the platform layer.
 *
 * Used for the desktop builds that tests/e2e.sh runs against a real
 * mosh-server. The WebAssembly build compiles platform_wasm.cc instead.
 */

#include "platform.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

namespace platform {

namespace {

int g_down_fd = -1;
int g_up_fd = -1;

struct termios g_saved_termios;
bool g_termios_saved = false;
bool g_raw_active = false;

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
  if ( enable ) {
    if ( g_raw_active ) {
      return true;
    }
    struct termios raw;
    if ( tcgetattr( STDIN_FILENO, &g_saved_termios ) < 0 ) {
      return false;
    }
    g_termios_saved = true;
    raw = g_saved_termios;
#ifdef IUTF8
    raw.c_iflag |= IUTF8;
#endif
    cfmakeraw( &raw );
    if ( tcsetattr( STDIN_FILENO, TCSANOW, &raw ) < 0 ) {
      return false;
    }
    g_raw_active = true;
    return true;
  }

  if ( g_raw_active && g_termios_saved ) {
    tcsetattr( STDIN_FILENO, TCSANOW, &g_saved_termios );
  }
  g_raw_active = false;
  return true;
}

bool tty_size( int* columns, int* rows )
{
  struct winsize ws;
  if ( ioctl( STDIN_FILENO, TIOCGWINSZ, &ws ) == 0 && ws.ws_col > 0 && ws.ws_row > 0 ) {
    *columns = ws.ws_col;
    *rows = ws.ws_row;
    return true;
  }

  /* Fall back to the environment, which is what a-Shell and the test harness
     set when there is no terminal to ask. */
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

  for ( int fd : { down, up } ) {
    const int flags = fcntl( fd, F_GETFL, 0 );
    if ( flags < 0 || fcntl( fd, F_SETFL, flags | O_NONBLOCK ) < 0 ) {
      *error = std::string( "cannot set O_NONBLOCK: " ) + strerror( errno );
      ::close( down );
      ::close( up );
      return false;
    }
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

bool set_nonblocking( int fd )
{
  const int flags = fcntl( fd, F_GETFL, 0 );
  if ( flags < 0 ) {
    return false;
  }
  return fcntl( fd, F_SETFL, flags | O_NONBLOCK ) == 0;
}

int poll_fds( const int* fds, const int* events, int* revents, int count, int timeout_ms )
{
  struct pollfd pollfds[8];
  if ( count > static_cast<int>( sizeof( pollfds ) / sizeof( pollfds[0] ) ) ) {
    return -1;
  }

  for ( int i = 0; i < count; i++ ) {
    pollfds[i].fd = fds[i];
    pollfds[i].events = 0;
    pollfds[i].revents = 0;
    if ( events[i] & kPollIn ) {
      pollfds[i].events |= POLLIN;
    }
    if ( events[i] & kPollOut ) {
      pollfds[i].events |= POLLOUT;
    }
    revents[i] = 0;
  }

  const int ready = ::poll( pollfds, static_cast<nfds_t>( count ), timeout_ms );
  if ( ready < 0 ) {
    return ( errno == EINTR ) ? 0 : -1;
  }

  int count_ready = 0;
  for ( int i = 0; i < count; i++ ) {
    int bits = 0;
    if ( pollfds[i].revents & POLLIN ) {
      bits |= kPollIn;
    }
    if ( pollfds[i].revents & POLLOUT ) {
      bits |= kPollOut;
    }
    if ( pollfds[i].revents & POLLHUP ) {
      bits |= kPollHup;
    }
    if ( pollfds[i].revents & ( POLLERR | POLLNVAL ) ) {
      bits |= kPollErr;
    }
    revents[i] = bits;
    if ( bits != 0 ) {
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
  struct timespec request;
  request.tv_sec = milliseconds / 1000;
  request.tv_nsec = static_cast<long>( milliseconds % 1000 ) * 1000000L;
  while ( nanosleep( &request, &request ) != 0 && errno == EINTR ) {
    /* keep sleeping */
  }
}

void diag( const char* message )
{
  fputs( message, stderr );
  fflush( stderr );
}

} /* namespace platform */
