/*
 * Load test for the channel between the mosh client and the UDP bridge.
 *
 * The client's own channel code (client/src/bridge.cc) is driven against a real
 * runtime/bridge/mosh-bridge.py, and megabytes of datagrams travel through both
 * directions while the channel files are watched: nothing may be lost,
 * reordered or corrupted, and the files must stay small even though far more
 * than their size has passed through them.
 *
 *   build/test_channel runtime/bridge/mosh-bridge.py [workdir] [rotate-bytes]
 */

#include "bridge.h"
#include "platform.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

const size_t kPayloadSize = 1000;
uint64_t rotate_bytes = 4096;
const int kUpFrames = 2000;   /* 2 MB from the client to the bridge */
const int kDownFrames = 200;  /* 200 kB from the bridge to the client */

/* The bridge reads one datagram per pass of its loop, so feeding it faster
   than this only fills its socket buffer. */
const uint64_t kDownIntervalMs = 30;

/* A file holds at most the threshold plus whatever one pass appends; the
   queue is capped well below this. */
const uint64_t kFileBound = 256 * 1024;

const uint64_t kDeadlineMs = 180000;

std::string make_payload( uint64_t seq )
{
  std::string payload( kPayloadSize, '\0' );
  for ( size_t i = 0; i < kPayloadSize; i++ ) {
    payload[i] = static_cast<char>( 'a' + ( ( seq + i ) % 26 ) );
  }
  /* The sequence number goes first, so a frame can be identified on its own. */
  for ( int i = 0; i < 8; i++ ) {
    payload[i] = static_cast<char>( ( seq >> ( 8 * ( 7 - i ) ) ) & 0xff );
  }
  return payload;
}

bool payload_matches( const std::string& payload, uint64_t seq )
{
  return payload.size() == kPayloadSize && payload == make_payload( seq );
}

int bind_udp( uint16_t* port )
{
  const int fd = ::socket( AF_INET, SOCK_DGRAM, 0 );
  if ( fd < 0 ) {
    return -1;
  }

  int buffer_size = 4 * 1024 * 1024;
  ::setsockopt( fd, SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof( buffer_size ) );

  struct sockaddr_in addr;
  memset( &addr, 0, sizeof( addr ) );
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
  addr.sin_port = 0;
  if ( ::bind( fd, reinterpret_cast<struct sockaddr*>( &addr ), sizeof( addr ) ) < 0 ) {
    ::close( fd );
    return -1;
  }

  socklen_t length = sizeof( addr );
  if ( ::getsockname( fd, reinterpret_cast<struct sockaddr*>( &addr ), &length ) < 0 ) {
    ::close( fd );
    return -1;
  }
  *port = ntohs( addr.sin_port );

  const int flags = ::fcntl( fd, F_GETFL, 0 );
  ::fcntl( fd, F_SETFL, flags | O_NONBLOCK );
  return fd;
}

pid_t spawn_bridge( const std::string& script,
                    const std::string& down,
                    const std::string& up,
                    uint16_t port,
                    uint64_t rotate_bytes,
                    const std::string& log_path )
{
  const pid_t pid = ::fork();
  if ( pid < 0 ) {
    return -1;
  }
  if ( pid > 0 ) {
    return pid;
  }

  const int log = ::open( log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644 );
  if ( log >= 0 ) {
    ::dup2( log, STDOUT_FILENO );
    ::dup2( log, STDERR_FILENO );
    ::close( log );
  }

  const std::string port_text = std::to_string( port );
  const std::string rotate_text = std::to_string( rotate_bytes );
  ::execlp( "python3",
            "python3",
            script.c_str(),
            "--host",
            "127.0.0.1",
            "--port",
            port_text.c_str(),
            "--down",
            down.c_str(),
            "--up",
            up.c_str(),
            "--rotate-bytes",
            rotate_text.c_str(),
            "--connect-timeout",
            "20",
            "-v",
            static_cast<char*>( nullptr ) );
  ::_exit( 127 );
}

uint64_t file_size( const std::string& path )
{
  struct stat info;
  if ( ::stat( path.c_str(), &info ) != 0 ) {
    return 0;
  }
  return static_cast<uint64_t>( info.st_size );
}

std::string read_file( const std::string& path )
{
  std::string contents;
  FILE* file = fopen( path.c_str(), "rb" );
  if ( file == nullptr ) {
    return contents;
  }
  char buffer[4096];
  size_t got = 0;
  while ( ( got = fread( buffer, 1, sizeof( buffer ), file ) ) > 0 ) {
    contents.append( buffer, got );
  }
  fclose( file );
  return contents;
}

/* Reads the number in front of `label` in the bridge's closing summary. */
long summary_number( const std::string& log, const char* label )
{
  const size_t at = log.find( label );
  if ( at == std::string::npos ) {
    return -1;
  }

  size_t end = at;
  while ( end > 0 && log[end - 1] == ' ' ) {
    end--;
  }
  size_t start = end;
  while ( start > 0 && log[start - 1] >= '0' && log[start - 1] <= '9' ) {
    start--;
  }
  if ( start == end ) {
    return -1;
  }
  return strtol( log.substr( start, end - start ).c_str(), nullptr, 10 );
}

int fail( const char* message )
{
  fprintf( stderr, "FAILED: %s\n", message );
  return 1;
}

} /* namespace */

int main( int argc, char* argv[] )
{
  if ( argc < 2 ) {
    fprintf( stderr, "usage: %s <mosh-bridge.py> [workdir] [rotate-bytes]\n", argv[0] );
    return 2;
  }
  const std::string script = argv[1];
  if ( argc > 3 ) {
    rotate_bytes = strtoull( argv[3], nullptr, 10 );
  }

  std::string workdir = ( argc > 2 ) ? argv[2] : std::string();
  if ( workdir.empty() ) {
    char tmpl[] = "/tmp/mosh-channel-XXXXXX";
    if ( ::mkdtemp( tmpl ) == nullptr ) {
      perror( "mkdtemp" );
      return 1;
    }
    workdir = tmpl;
  }

  const std::string down = workdir + "/down.channel";
  const std::string up = workdir + "/up.channel";
  const std::vector<std::string> files = { down + ".0", down + ".1", up + ".0", up + ".1" };
  for ( const std::string& path : files ) {
    const int fd = ::open( path.c_str(), O_WRONLY | O_CREAT, 0644 );
    if ( fd < 0 ) {
      perror( path.c_str() );
      return 1;
    }
    ::close( fd );
  }

  uint16_t port = 0;
  const int udp = bind_udp( &port );
  if ( udp < 0 ) {
    perror( "socket" );
    return 1;
  }

  const std::string log_path = workdir + "/bridge.log";
  const pid_t bridge_pid = spawn_bridge( script, down, up, port, rotate_bytes, log_path );
  if ( bridge_pid < 0 ) {
    perror( "fork" );
    return 1;
  }

  bridge::Channel& channel = bridge::channel();
  if ( !channel.open( down, up, rotate_bytes ) ) {
    fprintf( stderr, "cannot open the channel: %s\n", channel.error().c_str() );
    return 1;
  }
  channel.queue( bridge::kFrameHello, std::string( "test-channel" ) );
  channel.flush();

  int up_sent = 0;
  int up_received = 0;
  int down_sent = 0;
  int down_received = 0;
  bool have_peer = false;
  struct sockaddr_in peer;
  socklen_t peer_length = sizeof( peer );
  memset( &peer, 0, sizeof( peer ) );
  uint64_t last_down_send = 0;
  std::vector<uint64_t> peak( files.size(), 0 );

  const uint64_t deadline = platform::now_ms() + kDeadlineMs;
  int result = 0;

  while ( result == 0 && ( up_received < kUpFrames || down_received < kDownFrames ) ) {
    if ( platform::now_ms() > deadline ) {
      result = fail( "timed out" );
      break;
    }

    while ( up_sent < kUpFrames && channel.pending_bytes() < 16 * 1024 ) {
      if ( !channel.queue( bridge::kFrameDatagram, make_payload( up_sent ) ) ) {
        fprintf( stderr, "queue failed: %s\n", channel.error().c_str() );
        result = 1;
        break;
      }
      up_sent++;
    }
    if ( result != 0 ) {
      break;
    }

    if ( !channel.flush() ) {
      fprintf( stderr, "flush failed: %s\n", channel.error().c_str() );
      result = 1;
      break;
    }
    if ( !channel.fill() ) {
      fprintf( stderr, "fill failed: %s\n", channel.error().c_str() );
      result = 1;
      break;
    }

    bridge::Frame frame;
    while ( channel.pop_control( &frame ) ) {
      if ( frame.type == bridge::kFrameError ) {
        fprintf( stderr, "the bridge reported: %s\n", frame.payload.c_str() );
        result = 1;
      }
    }
    if ( result != 0 ) {
      break;
    }

    std::string datagram;
    while ( channel.pop_datagram( &datagram ) ) {
      if ( !payload_matches( datagram, static_cast<uint64_t>( down_received ) ) ) {
        fprintf( stderr, "frame %d from the bridge is not the one that was sent\n", down_received );
        result = 1;
        break;
      }
      down_received++;
    }
    if ( result != 0 ) {
      break;
    }

    for ( ;; ) {
      char buffer[65536];
      struct sockaddr_in from;
      socklen_t from_length = sizeof( from );
      const ssize_t got
        = ::recvfrom( udp, buffer, sizeof( buffer ), 0, reinterpret_cast<struct sockaddr*>( &from ), &from_length );
      if ( got < 0 ) {
        break; /* nothing more */
      }
      if ( !have_peer ) {
        peer = from;
        peer_length = from_length;
        have_peer = true;
      }
      const std::string payload( buffer, static_cast<size_t>( got ) );
      if ( !payload_matches( payload, static_cast<uint64_t>( up_received ) ) ) {
        fprintf( stderr, "datagram %d from the bridge is not the one that was sent\n", up_received );
        result = 1;
        break;
      }
      up_received++;
    }
    if ( result != 0 ) {
      break;
    }

    if ( have_peer && down_sent < kDownFrames && platform::now_ms() - last_down_send >= kDownIntervalMs ) {
      const std::string payload = make_payload( static_cast<uint64_t>( down_sent ) );
      if ( ::sendto( udp, payload.data(), payload.size(), 0, reinterpret_cast<struct sockaddr*>( &peer ), peer_length )
           < 0 ) {
        perror( "sendto" );
        result = 1;
        break;
      }
      down_sent++;
      last_down_send = platform::now_ms();
    }

    for ( size_t i = 0; i < files.size(); i++ ) {
      const uint64_t size = file_size( files[i] );
      if ( size > peak[i] ) {
        peak[i] = size;
      }
    }

    platform::sleep_ms( 1 );
  }

  channel.queue( bridge::kFrameQuit, std::string( "0" ) );
  channel.flush();
  channel.close();

  int status = 0;
  ::waitpid( bridge_pid, &status, 0 );
  ::close( udp );

  if ( result == 0 && !WIFEXITED( status ) ) {
    result = fail( "the bridge did not exit normally" );
  }
  if ( result == 0 && WEXITSTATUS( status ) != 0 ) {
    fprintf( stderr, "the bridge exited with status %d\n", WEXITSTATUS( status ) );
    result = 1;
  }

  const std::string log = read_file( log_path );
  const long from_client = summary_number( log, "datagrams from the client" );
  const long rotations = summary_number( log, "channel rotations" );

  if ( result == 0 && from_client != kUpFrames ) {
    fprintf( stderr, "the bridge read %ld datagrams from the client, %d were sent\n", from_client, kUpFrames );
    result = 1;
  }
  if ( result == 0 && ( rotations < 2 || channel.rotations() < 2 ) ) {
    fprintf( stderr, "too few rotations: bridge %ld, client %llu\n", rotations,
             static_cast<unsigned long long>( channel.rotations() ) );
    result = 1;
  }

  uint64_t largest = 0;
  for ( const uint64_t size : peak ) {
    if ( size > largest ) {
      largest = size;
    }
  }
  if ( result == 0 && largest > kFileBound ) {
    fprintf( stderr, "a channel file grew to %llu bytes\n", static_cast<unsigned long long>( largest ) );
    result = 1;
  }

  if ( result == 0 ) {
    printf( "ok: %d frames to the bridge and %d back, all intact; %llu rotations on the client, "
            "%ld on the bridge; largest file %llu bytes\n",
            up_received,
            down_received,
            static_cast<unsigned long long>( channel.rotations() ),
            rotations,
            static_cast<unsigned long long>( largest ) );
  } else {
    fprintf( stderr, "--- bridge log ---\n%s\n", log.c_str() );
  }

  for ( const std::string& path : files ) {
    ::unlink( path.c_str() );
  }
  ::unlink( log_path.c_str() );
  ::rmdir( workdir.c_str() );

  return result;
}
