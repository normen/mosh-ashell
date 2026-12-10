/*
 * mosh-client for a-Shell: command-line entry point.
 *
 * The client speaks mosh's protocol to a mosh-server, but it never touches a
 * socket: datagrams travel over the two channel files of a bridge process (see
 * client/src/bridge.h and runtime/bridge/mosh-bridge.py). The terminal is the
 * process's own stdin and stdout.
 */

#include "src/include/config.h"
#include "src/include/version.h"

#include <climits>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <exception>
#include <string>
#include <vector>

#include "src/crypto/crypto.h"
#include "src/network/network.h"

#include "bridge.h"
#include "platform.h"
#include "stmclient.h"

/*
 * mosh's UTF-8 parser and its cell encoder go through mbrtowc() and wcrtomb(),
 * which only work in a UTF-8 locale; in the C locale the first non-ASCII
 * character kills the session. Adopt the environment's locale the way mosh's
 * own client does, and fall back to a UTF-8 locale when the environment does
 * not provide one (a-Shell does not always set LANG).
 */
static bool locale_handles_utf8( void )
{
  const char sequence[] = "\xe2\x96\xba"; /* U+25BA */

  wchar_t wide = 0;
  mbstate_t state = mbstate_t();
  if ( mbrtowc( &wide, sequence, sizeof( sequence ) - 1, &state ) != 3 || wide != 0x25ba ) {
    return false;
  }

  char encoded[MB_LEN_MAX];
  state = mbstate_t();
  return wcrtomb( encoded, wide, &state ) == 3;
}

static bool adopt_utf8_locale( void )
{
  static const char* const candidates[] = { "", "C.UTF-8", "en_US.UTF-8" };

  for ( const char* candidate : candidates ) {
    if ( setlocale( LC_ALL, candidate ) == nullptr ) {
      continue;
    }
    if ( locale_handles_utf8() ) {
      return true;
    }
  }
  return false;
}

static void print_version( FILE* file )
{
  fputs( "mosh-client (" PACKAGE_STRING ") [build " BUILD_VERSION "]\n"
         "Copyright 2012 Keith Winstein <mosh-devel@mit.edu>\n"
         "License GPLv3+: GNU GPL version 3 or later <http://gnu.org/licenses/gpl.html>.\n"
         "This is free software: you are free to change and redistribute it.\n"
         "There is NO WARRANTY, to the extent permitted by law.\n",
         file );
}

static void print_usage( FILE* file, const char* argv0 )
{
  print_version( file );
  fprintf( file,
           "\nUsage: %s --bridge-down PATH --bridge-up PATH --key KEY [options] [IP PORT]\n"
           "\n"
           "  --bridge-down PATH   file the bridge appends frames to (bridge -> client)\n"
           "  --bridge-up PATH     file the client appends frames to (client -> bridge)\n"
           "  --key KEY            22-character base64 session key (or $MOSH_KEY)\n"
           "  --mtu BYTES          application datagram MTU (default %d)\n"
           "  --rotate-bytes N     move a channel file to its other generation once it\n"
           "                       holds N bytes (default %llu, minimum %llu)\n"
           "  --predict MODE       always, never, adaptive or experimental\n"
           "  --predict-overwrite  yes or no\n"
           "  -v, --verbose        report bridge and protocol activity on stderr\n"
           "  --version, --help\n"
           "\n"
           "IP and PORT are accepted for compatibility with mosh-client. The bridge\n"
           "owns the UDP socket and does the addressing; they are only used in\n"
           "diagnostics.\n",
           argv0,
           1216,
           static_cast<unsigned long long>( bridge::kDefaultRotateBytes ),
           static_cast<unsigned long long>( bridge::kMinRotateBytes ) );
}

int main( int argc, char* argv[] )
{
  if ( !adopt_utf8_locale() ) {
    fprintf( stderr, "%s: no UTF-8 locale is available; mosh needs one to handle non-ASCII text\n", argv[0] );
    return 1;
  }

  unsigned int verbose = 0;
  std::string key;
  std::string down_path;
  std::string up_path;
  std::string predict_mode;
  std::string predict_overwrite;
  int mtu = 0;
  uint64_t rotate_bytes = bridge::kDefaultRotateBytes;
  std::vector<std::string> positional;

  for ( int i = 1; i < argc; i++ ) {
    const std::string arg = argv[i];

    if ( arg == "--help" || arg == "-h" ) {
      print_usage( stdout, argv[0] );
      return 0;
    }
    if ( arg == "--version" ) {
      print_version( stdout );
      return 0;
    }
    if ( arg == "-v" || arg == "--verbose" ) {
      verbose++;
      continue;
    }
    if ( arg == "-#" ) {
      /* mosh's wrapper passes its own arguments here; ignore them. */
      if ( i + 1 < argc ) {
        i++;
      }
      continue;
    }

    const char* name = nullptr;
    std::string* target = nullptr;
    if ( arg == "--key" ) {
      name = "--key";
      target = &key;
    } else if ( arg == "--bridge-down" ) {
      name = "--bridge-down";
      target = &down_path;
    } else if ( arg == "--bridge-up" ) {
      name = "--bridge-up";
      target = &up_path;
    } else if ( arg == "--predict" ) {
      name = "--predict";
      target = &predict_mode;
    } else if ( arg == "--predict-overwrite" ) {
      name = "--predict-overwrite";
      target = &predict_overwrite;
    }

    if ( target != nullptr ) {
      if ( i + 1 >= argc ) {
        fprintf( stderr, "%s: %s needs an argument\n", argv[0], name );
        return 1;
      }
      *target = argv[++i];
      continue;
    }

    if ( arg == "--mtu" ) {
      if ( i + 1 >= argc ) {
        fprintf( stderr, "%s: --mtu needs an argument\n", argv[0] );
        return 1;
      }
      mtu = atoi( argv[++i] );
      continue;
    }

    if ( arg == "--rotate-bytes" ) {
      if ( i + 1 >= argc ) {
        fprintf( stderr, "%s: --rotate-bytes needs an argument\n", argv[0] );
        return 1;
      }
      const char* text = argv[++i];
      char* end = nullptr;
      const unsigned long long value = strtoull( text, &end, 10 );
      if ( end == text || *end != '\0' ) {
        fprintf( stderr, "%s: --rotate-bytes must be a number\n", argv[0] );
        return 1;
      }
      rotate_bytes = value;
      continue;
    }

    if ( arg.size() > 1 && arg[0] == '-' ) {
      fprintf( stderr, "%s: unknown option %s\n", argv[0], arg.c_str() );
      print_usage( stderr, argv[0] );
      return 1;
    }

    positional.push_back( arg );
  }

  if ( key.empty() ) {
    const char* env = getenv( "MOSH_KEY" );
    if ( env != nullptr ) {
      key = env;
    }
  }
  if ( predict_mode.empty() ) {
    const char* env = getenv( "MOSH_PREDICTION_DISPLAY" );
    if ( env != nullptr ) {
      predict_mode = env;
    }
  }
  if ( predict_overwrite.empty() ) {
    const char* env = getenv( "MOSH_PREDICTION_OVERWRITE" );
    if ( env != nullptr ) {
      predict_overwrite = env;
    }
  }

  if ( key.empty() ) {
    fprintf( stderr, "%s: no session key (use --key or $MOSH_KEY)\n", argv[0] );
    return 1;
  }
  if ( key.size() != 22 ) {
    fprintf( stderr, "%s: session key must be 22 characters long\n", argv[0] );
    return 1;
  }
  if ( down_path.empty() || up_path.empty() ) {
    fprintf( stderr, "%s: --bridge-down and --bridge-up are required\n", argv[0] );
    print_usage( stderr, argv[0] );
    return 1;
  }
  if ( positional.size() > 2 ) {
    fprintf( stderr, "%s: too many arguments\n", argv[0] );
    print_usage( stderr, argv[0] );
    return 1;
  }
  if ( mtu < 0 ) {
    fprintf( stderr, "%s: --mtu must not be negative\n", argv[0] );
    return 1;
  }
  if ( mtu > 0 ) {
    Network::set_default_mtu( mtu );
  }

  const std::string ip = positional.size() > 0 ? positional[0] : std::string();
  const std::string port = positional.size() > 1 ? positional[1] : std::string();

  bridge::Channel& channel = bridge::channel();
  if ( !channel.open( down_path, up_path, rotate_bytes ) ) {
    fprintf( stderr, "%s: %s\n", argv[0], channel.error().c_str() );
    return 1;
  }
  channel.queue( bridge::kFrameHello, std::string( "mosh-client " PACKAGE_STRING ) );
  channel.flush();

  bool success = false;
  try {
    STMClient client( ip.c_str(),
                      port.c_str(),
                      key.c_str(),
                      predict_mode.empty() ? nullptr : predict_mode.c_str(),
                      verbose,
                      predict_overwrite.empty() ? nullptr : predict_overwrite.c_str() );
    client.init();

    try {
      success = client.main();
    } catch ( ... ) {
      client.shutdown();
      throw;
    }

    client.shutdown();
  } catch ( const Network::NetworkException& e ) {
    fprintf( stderr, "Network exception: %s\r\n", e.what() );
    success = false;
  } catch ( const Crypto::CryptoException& e ) {
    fprintf( stderr, "Crypto exception: %s\r\n", e.what() );
    success = false;
  } catch ( const std::exception& e ) {
    fprintf( stderr, "Error: %s\r\n", e.what() );
    success = false;
  }

  /* Tell the bridge how the session ended, so that the launcher, which sees
     the bridge's exit status, reports the client's. */
  channel.queue( bridge::kFrameQuit, success ? std::string( "0" ) : std::string( "1" ) );
  channel.flush();
  channel.close();

  if ( verbose ) {
    fprintf( stderr,
             "mosh: %llu datagrams received, %llu sent, %llu channel rotations\n",
             static_cast<unsigned long long>( channel.datagrams_in() ),
             static_cast<unsigned long long>( channel.datagrams_out() ),
             static_cast<unsigned long long>( channel.rotations() ) );
  }

  fprintf( stderr, "[mosh is exiting.]\n" );

  return !success;
}
