/*
 * mosh's STMClient with the terminal and network I/O replaced.
 * See stmclient.h for what changed and why.
 */

#include "src/include/config.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <unistd.h>

#include "src/statesync/completeterminal.h"
#include "src/statesync/user.h"
#include "src/util/fatal_assert.h"
#include "src/util/swrite.h"
#include "src/util/timestamp.h"
#include "stmclient.h"

#include "src/network/networktransport-impl.h"

#include "bridge.h"
#include "platform.h"

using namespace Network;

/* How often the window size is re-read. a-Shell has no resize signal for
   WebAssembly commands, so the size is polled. */
static const uint64_t RESIZE_POLL_MS = 250;

/* With -v, the first few passes of the event loop announce where they are, so
   that a client which stops making progress says where it stopped. */
#define TRACE_LOOP( ... )                              \
  do {                                                 \
    if ( verbose && trace_budget > 0 ) {                \
      trace_budget--;                                   \
      fprintf( stderr, "[mosh] " __VA_ARGS__ );         \
      fflush( stderr );                                 \
    }                                                   \
  } while ( 0 )

STMClient::STMClient( const char* s_ip,
                      const char* s_port,
                      const char* s_key,
                      const char* predict_mode,
                      unsigned int s_verbose,
                      const char* predict_overwrite )
  : ip( s_ip ? s_ip : "" ), port( s_port ? s_port : "" ), key( s_key ? s_key : "" ), escape_key( 0x1E ),
    escape_pass_key( '^' ), escape_pass_key2( '^' ), escape_requires_lf( false ), escape_key_help( L"?" ),
    window_cols( 80 ), window_rows( 24 ), next_resize_check( 0 ), input_buffer_( 16384 ), local_framebuffer( 1, 1 ),
    new_state( 1, 1 ), overlays(), network(), display( true ) /* use TERM environment var to initialize display */,
    connecting_notification(), repaint_requested( false ), lf_entered( false ), quit_sequence_started( false ),
    clean_shutdown( false ), verbose( s_verbose ), bridge_error(), terminal_write_failed( false ),
    trace_budget( 12 )
{
  if ( predict_mode ) {
    if ( !strcmp( predict_mode, "always" ) ) {
      overlays.get_prediction_engine().set_display_preference( Overlay::PredictionEngine::Always );
    } else if ( !strcmp( predict_mode, "never" ) ) {
      overlays.get_prediction_engine().set_display_preference( Overlay::PredictionEngine::Never );
    } else if ( !strcmp( predict_mode, "adaptive" ) ) {
      overlays.get_prediction_engine().set_display_preference( Overlay::PredictionEngine::Adaptive );
    } else if ( !strcmp( predict_mode, "experimental" ) ) {
      overlays.get_prediction_engine().set_display_preference( Overlay::PredictionEngine::Experimental );
    } else {
      fprintf( stderr, "Unknown prediction mode %s.\n", predict_mode );
      exit( 1 );
    }
  }
  if ( predict_overwrite && !strcmp( predict_overwrite, "yes" ) ) {
    overlays.get_prediction_engine().set_predict_overwrite( true );
  }
}

void STMClient::write_terminal( const char* data, ssize_t len )
{
  /*
   * Terminal output goes to the bridge as frames, not to our own standard
   * output: a-Shell does not hand a command's input to descriptor 0, so the
   * bridge cannot read the pipeline we are part of.
   */
  const std::string payload = ( len >= 0 ) ? std::string( data, static_cast<size_t>( len ) ) : std::string( data );
  if ( !bridge::channel().queue( bridge::kFrameTerminal, payload ) ) {
    terminal_write_failed = true;
  }
}

void STMClient::init( void )
{
  /* Ask for keys without line editing. On hosts that cannot do that (stdin is
     not a terminal) mosh still works once it has switched to the alternate
     screen buffer, which a-Shell treats as "interactive". */
  if ( !platform::tty_raw( true ) ) {
    fprintf( stderr, "mosh: warning: direct key input is not available on this host\n" );
  }

  /* Put terminal in application-cursor-key mode */
  write_terminal( display.open().c_str(), -1 );

  /* Add our name to window title */
  if ( !getenv( "MOSH_TITLE_NOPREFIX" ) ) {
    overlays.set_title_prefix( std::wstring( L"[mosh] " ) );
  }

  /* Set terminal escape key. */
  const char* escape_key_env;
  if ( ( escape_key_env = getenv( "MOSH_ESCAPE_KEY" ) ) != NULL ) {
    if ( strlen( escape_key_env ) == 1 ) {
      escape_key = (int)escape_key_env[0];
      if ( escape_key > 0 && escape_key < 128 ) {
        if ( escape_key < 32 ) {
          /* If escape is ctrl-something, pass it with repeating the key without ctrl. */
          escape_pass_key = escape_key + (int)'@';
        } else {
          /* If escape is something else, pass it with repeating the key itself. */
          escape_pass_key = escape_key;
        }
        if ( escape_pass_key >= 'A' && escape_pass_key <= 'Z' ) {
          /* If escape pass is an upper case character, define optional version
             as lower case of the same. */
          escape_pass_key2 = escape_pass_key + (int)'a' - (int)'A';
        } else {
          escape_pass_key2 = escape_pass_key;
        }
      } else {
        escape_key = 0x1E;
        escape_pass_key = '^';
        escape_pass_key2 = '^';
      }
    } else if ( strlen( escape_key_env ) == 0 ) {
      escape_key = -1;
    } else {
      escape_key = 0x1E;
      escape_pass_key = '^';
      escape_pass_key2 = '^';
    }
  } else {
    escape_key = 0x1E;
    escape_pass_key = '^';
    escape_pass_key2 = '^';
  }

  /* There are so many better ways to shoot oneself into leg than
     setting escape key to Ctrl-C, Ctrl-D, NewLine, Ctrl-L or CarriageReturn
     that we just won't allow that. */
  if ( escape_key == 0x03 || escape_key == 0x04 || escape_key == 0x0A || escape_key == 0x0C
       || escape_key == 0x0D ) {
    escape_key = 0x1E;
    escape_pass_key = '^';
    escape_pass_key2 = '^';
  }

  /* Adjust escape help differently if escape is a control character. */
  if ( escape_key > 0 ) {
    char escape_pass_name_buf[16];
    char escape_key_name_buf[16];
    snprintf( escape_pass_name_buf, sizeof escape_pass_name_buf, "\"%c\"", escape_pass_key );
    if ( escape_key < 32 ) {
      snprintf( escape_key_name_buf, sizeof escape_key_name_buf, "Ctrl-%c", escape_pass_key );
      escape_requires_lf = false;
    } else {
      snprintf( escape_key_name_buf, sizeof escape_key_name_buf, "%c", escape_key );
      escape_requires_lf = true;
    }
    std::string tmp;
    tmp = std::string( escape_pass_name_buf );
    std::wstring escape_pass_name = std::wstring( tmp.begin(), tmp.end() );
    tmp = std::string( escape_key_name_buf );
    std::wstring escape_key_name = std::wstring( tmp.begin(), tmp.end() );
    /* Suspending the client is not possible without signals, so it is not
       advertised here. */
    escape_key_help = L"Commands: \".\" quits, " + escape_pass_name + L" gives literal " + escape_key_name;
    overlays.get_notification_engine().set_escape_key_string( tmp );
  }

  wchar_t tmp[160];
  swprintf( tmp, 160, L"Nothing received from server on UDP port %s.", port.c_str() );
  connecting_notification = std::wstring( tmp );
}

void STMClient::shutdown( void )
{
  /* Restore screen state */
  overlays.get_notification_engine().set_notification_string( std::wstring( L"" ) );
  overlays.get_notification_engine().server_heard( timestamp() );
  overlays.set_title_prefix( std::wstring( L"" ) );
  output_new_frame();

  /* Restore terminal and terminal-driver state */
  write_terminal( display.close().c_str(), -1 );
  platform::tty_raw( false );

  if ( still_connecting() ) {
    fprintf( stderr,
             "\nmosh did not make a successful connection to %s:%s.\n"
             "Please verify that UDP port %s is not firewalled and can reach the server.\n\n"
             "(By default, mosh uses a UDP port between 60000 and 61000. The -p option\n"
             "selects a specific UDP port number.)\n",
             ip.c_str(),
             port.c_str(),
             port.c_str() );
  } else if ( network && !clean_shutdown ) {
    fputs( "\n\nmosh did not shut down cleanly. Please note that the\n"
           "mosh-server process may still be running on the server.\n",
           stderr );
  }
}

void STMClient::main_init( void )
{
  /* get initial window size */
  if ( !platform::tty_size( &window_cols, &window_rows ) || window_cols <= 0 || window_rows <= 0 ) {
    window_cols = 80;
    window_rows = 24;
    fprintf( stderr, "mosh: warning: terminal size is unknown, assuming %dx%d\n", window_cols, window_rows );
  }
  next_resize_check = timestamp() + RESIZE_POLL_MS;

  /* local state */
  local_framebuffer = Terminal::Framebuffer( window_cols, window_rows );
  new_state = Terminal::Framebuffer( 1, 1 );

  /* initialize screen */
  std::string init = display.new_frame( false, local_framebuffer, local_framebuffer );
  write_terminal( init.data(), init.size() );

  /* open network */
  Network::UserStream blank;
  Terminal::Complete local_terminal( window_cols, window_rows );
  network = NetworkPointer( new NetworkType( blank, local_terminal, key.c_str(), ip.c_str(), port.c_str() ) );

  network->set_send_delay( 1 ); /* minimal delay on outgoing keystrokes */

  /* tell server the size of the terminal */
  network->get_current_state().push_back( Parser::Resize( window_cols, window_rows ) );

  /* be noisy as necessary */
  network->set_verbose( verbose );
}

void STMClient::output_new_frame( void )
{
  if ( !network ) { /* clean shutdown even when not initialized */
    return;
  }

  /* fetch target state */
  new_state = network->get_latest_remote_state().state.get_fb();

  /* apply local overlays */
  overlays.apply( new_state );

  /* calculate minimal difference from where we are */
  const std::string diff( display.new_frame( !repaint_requested, local_framebuffer, new_state ) );
  write_terminal( diff.data(), diff.size() );

  repaint_requested = false;

  local_framebuffer = new_state;
}

void STMClient::process_network_input( void )
{
  network->recv();

  /* Now give hints to the overlays */
  overlays.get_notification_engine().server_heard( network->get_latest_remote_state().timestamp );
  overlays.get_notification_engine().server_acked( network->get_sent_state_acked_timestamp() );

  overlays.get_prediction_engine().set_local_frame_acked( network->get_sent_state_acked() );
  overlays.get_prediction_engine().set_send_interval( network->send_interval() );
  overlays.get_prediction_engine().set_local_frame_late_acked(
    network->get_latest_remote_state().state.get_echo_ack() );
}

void STMClient::process_bridge_control( void )
{
  bridge::Frame frame;
  while ( bridge::channel().pop_control( &frame ) ) {
    switch ( frame.type ) {
      case bridge::kFrameError:
        /* The bridge is terminating. */
        if ( bridge_error.empty() ) {
          bridge_error = frame.payload.empty() ? std::string( "bridge exited" ) : frame.payload;
        }
        break;

      case bridge::kFrameWarning:
        overlays.get_notification_engine().set_network_error( frame.payload );
        break;

      case bridge::kFrameHello:
        if ( verbose ) {
          fprintf( stderr, "mosh: bridge: %s\n", frame.payload.c_str() );
        }
        break;

      default:
        if ( verbose ) {
          fprintf( stderr, "mosh: ignoring bridge frame type 0x%02x\n", frame.type );
        }
        break;
    }
  }
}

bool STMClient::process_user_input( const char* buf, size_t len )
{
  if ( len == 0 ) { /* EOF */
    return false;
  }

  NetworkType& net = *network;

  if ( net.shutdown_in_progress() ) {
    return true;
  }
  overlays.get_prediction_engine().set_local_frame_sent( net.get_sent_state_last() );

  /* Don't predict for bulk data. */
  bool paste = len > 100;
  if ( paste ) {
    overlays.get_prediction_engine().reset();
  }

  for ( size_t i = 0; i < len; i++ ) {
    char the_byte = buf[i];

    if ( !paste ) {
      overlays.get_prediction_engine().new_user_byte( the_byte, local_framebuffer );
    }

    if ( quit_sequence_started ) {
      if ( the_byte == '.' ) { /* Quit sequence is Ctrl-^ . */
        if ( net.has_remote_addr() && ( !net.shutdown_in_progress() ) ) {
          overlays.get_notification_engine().set_notification_string( std::wstring( L"Exiting on user request..." ),
                                                                      true );
          net.start_shutdown();
          return true;
        }
        return false;
      } else if ( the_byte == 0x1a ) { /* Suspend sequence is escape_key Ctrl-Z */
        /* There is no way to suspend a WebAssembly command, and no signals on
           a native build of this port either. Say so instead of sending the
           keystroke on. */
        overlays.get_notification_engine().set_notification_string(
          std::wstring( L"Suspending is not supported on this platform." ), true, false );
      } else if ( ( the_byte == escape_pass_key ) || ( the_byte == escape_pass_key2 ) ) {
        /* Emulation sequence to type escape_key is escape_key +
           escape_pass_key (that is escape key without Ctrl) */
        net.get_current_state().push_back( Parser::UserByte( escape_key ) );
      } else {
        /* Escape key followed by anything other than . and ^ gets sent literally */
        net.get_current_state().push_back( Parser::UserByte( escape_key ) );
        net.get_current_state().push_back( Parser::UserByte( the_byte ) );
      }

      quit_sequence_started = false;

      if ( overlays.get_notification_engine().get_notification_string() == escape_key_help ) {
        overlays.get_notification_engine().set_notification_string( L"" );
      }

      continue;
    }

    quit_sequence_started
      = ( escape_key > 0 ) && ( the_byte == escape_key ) && ( lf_entered || ( !escape_requires_lf ) );
    if ( quit_sequence_started ) {
      lf_entered = false;
      overlays.get_notification_engine().set_notification_string( escape_key_help, true, false );
      continue;
    }

    lf_entered = ( ( the_byte == 0x0A )
                   || ( the_byte == 0x0D ) ); /* LineFeed, Ctrl-J, '\n' or CarriageReturn, Ctrl-M, '\r' */

    if ( the_byte == 0x0C ) { /* Ctrl-L */
      repaint_requested = true;
    }

    net.get_current_state().push_back( Parser::UserByte( the_byte ) );
  }

  return true;
}

bool STMClient::process_resize( void )
{
  next_resize_check = timestamp() + RESIZE_POLL_MS;

  int cols = 0;
  int rows = 0;
  if ( !platform::tty_size( &cols, &rows ) || cols <= 0 || rows <= 0 ) {
    return true; /* size unknown, try again later */
  }
  if ( cols == window_cols && rows == window_rows ) {
    return true;
  }

  window_cols = cols;
  window_rows = rows;

  /* tell remote emulator */
  Parser::Resize res( window_cols, window_rows );

  if ( !network->shutdown_in_progress() ) {
    network->get_current_state().push_back( res );
  }

  /* note remote emulator will probably reply with its own Resize to adjust our state */

  /* tell prediction engine */
  overlays.get_prediction_engine().reset();

  return true;
}

void STMClient::start_shutdown( const std::wstring& message )
{
  if ( !network->has_remote_addr() ) {
    return;
  }
  if ( !network->shutdown_in_progress() ) {
    overlays.get_notification_engine().set_notification_string( message, true );
    network->start_shutdown();
  }
}

bool STMClient::main( void )
{
  /* initialize structures */
  main_init();

  bridge::Channel& channel = bridge::channel();
  const int stdin_fd = STDIN_FILENO;
  const int down_fd = channel.down_fd();
  const int up_fd = channel.up_fd();
  uint64_t pending_since = 0;

  /*
   * Reading the terminal is the same story as reading the bridge: try it on
   * every pass when we can do so without blocking, and otherwise wait for
   * poll. Without this the client would miss keystrokes on hosts whose poll
   * does not report a pipe as ready.
   */
  const bool stdin_nonblocking = platform::set_nonblocking( stdin_fd );
  if ( verbose ) {
    fprintf( stderr, "mosh: terminal input is %s\n", stdin_nonblocking ? "non-blocking" : "polled" );
  }

  enum { kStdin = 0, kDown = 1, kUp = 2 };

  while ( 1 ) {
    try {
      output_new_frame();

      if ( terminal_write_failed ) {
        /* The bridge carries our output to the terminal; if it is gone, there
           is nobody left to talk to. */
        bridge_error = "the UDP bridge is gone";
        break;
      }

      /* A queue that never drains means the bridge stopped reading. */
      if ( channel.has_pending() ) {
        if ( pending_since == 0 ) {
          pending_since = timestamp();
        } else if ( timestamp() - pending_since > 10000 ) {
          bridge_error = "the UDP bridge stopped reading";
          break;
        }
      } else {
        pending_since = 0;
      }

      int wait_time = std::min( network->wait_time(), overlays.wait_time() );

      /* Handle startup "Connecting..." message */
      if ( still_connecting() ) {
        wait_time = std::min( 250, wait_time );
      }

      /* poll for events */
      int fds[3];
      int events[3];
      int revents[3] = { 0, 0, 0 };
      int count = 0;

      fds[kStdin] = stdin_fd;
      events[kStdin] = platform::kPollIn;
      count++;

      fds[kDown] = down_fd;
      events[kDown] = platform::kPollIn;
      count++;

      /* The bridge's read end is only polled while we have frames queued. */
      const bool polling_up = channel.has_pending();
      if ( polling_up ) {
        fds[kUp] = up_fd;
        events[kUp] = platform::kPollOut;
        count++;
      }

      const uint64_t now = timestamp();
      const int until_resize = ( next_resize_check > now ) ? static_cast<int>( next_resize_check - now ) : 0;
      wait_time = std::min( wait_time, until_resize );

      const int active_fds = platform::poll_fds( fds, events, revents, count, wait_time );
      if ( active_fds < 0 ) {
        perror( "poll" );
        break;
      }
      TRACE_LOOP( "poll returned %d (stdin=%d down=%d up=%d)\n", active_fds, revents[kStdin],
                  revents[kDown], polling_up ? revents[kUp] : -1 );

      /* mosh's timestamp is a cache that Select refreshes once per wait. */
      freeze_timestamp();

      /*
       * Datagrams and control messages from the bridge. The FIFO is read on
       * every pass, not only when poll reports it readable: a-Shell's host
       * does not always report a FIFO as ready, and a missed wake-up here
       * means the client never acknowledges the server.
       */
      if ( !channel.fill() ) {
        bridge_error = channel.error();
        break;
      }
      TRACE_LOOP( "fill done, datagram waiting: %d\n", channel.has_datagram() ? 1 : 0 );
      process_bridge_control();
      if ( !bridge_error.empty() ) {
        break;
      }

      while ( channel.has_datagram() ) {
        process_network_input();
      }

      /* input from the user needs to be fed to the network */
      if ( stdin_nonblocking || ( revents[kStdin] & ( platform::kPollIn | platform::kPollHup ) ) ) {
        TRACE_LOOP( "reading the terminal\n" );
        const ssize_t bytes_read = ::read( stdin_fd, input_buffer_.data(), input_buffer_.size() );
        TRACE_LOOP( "terminal read %zd\n", bytes_read );
        if ( bytes_read == 0 ) { /* EOF */
          if ( !network->has_remote_addr() ) {
            break;
          } else if ( !network->shutdown_in_progress() ) {
            overlays.get_notification_engine().set_notification_string( std::wstring( L"Exiting..." ), true );
            network->start_shutdown();
          }
        } else if ( bytes_read < 0 ) {
          if ( errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR ) {
            perror( "read" );
            break;
          }
        } else if ( !process_user_input( input_buffer_.data(), static_cast<size_t>( bytes_read ) ) ) {
          if ( !network->has_remote_addr() ) {
            break;
          } else if ( !network->shutdown_in_progress() ) {
            overlays.get_notification_engine().set_notification_string( std::wstring( L"Exiting..." ), true );
            network->start_shutdown();
          }
        }
      }

      if ( polling_up && ( revents[kUp] & ( platform::kPollErr | platform::kPollHup ) ) ) {
        bridge_error = "bridge closed the connection";
        break;
      }

      /* resize */
      if ( timestamp() >= next_resize_check ) {
        process_resize();
      }

      /* quit if our shutdown has been acknowledged */
      if ( network->shutdown_in_progress() && network->shutdown_acknowledged() ) {
        clean_shutdown = true;
        break;
      }

      /* quit after shutdown acknowledgement timeout */
      if ( network->shutdown_in_progress() && network->shutdown_ack_timed_out() ) {
        break;
      }

      /* quit if we received and acknowledged a shutdown request */
      if ( network->counterparty_shutdown_ack_sent() ) {
        clean_shutdown = true;
        break;
      }

      /* write diagnostic message if can't reach server */
      if ( still_connecting() && ( !network->shutdown_in_progress() )
           && ( timestamp() - network->get_latest_remote_state().timestamp > 250 ) ) {
        if ( timestamp() - network->get_latest_remote_state().timestamp > 15000 ) {
          if ( !network->shutdown_in_progress() ) {
            overlays.get_notification_engine().set_notification_string(
              std::wstring( L"Timed out waiting for server..." ), true );
            network->start_shutdown();
          }
        } else {
          overlays.get_notification_engine().set_notification_string( connecting_notification );
        }
      } else if ( ( network->get_remote_state_num() != 0 )
                  && ( overlays.get_notification_engine().get_notification_string() == connecting_notification ) ) {
        overlays.get_notification_engine().set_notification_string( L"" );
      }

      TRACE_LOOP( "tick\n" );
      network->tick();
      TRACE_LOOP( "tick done, %llu frames queued\n",
                  static_cast<unsigned long long>( channel.datagrams_out() ) );

      std::string& send_error = network->get_send_error();
      if ( !send_error.empty() ) {
        overlays.get_notification_engine().set_network_error( send_error );
        send_error.clear();
      } else {
        overlays.get_notification_engine().clear_network_error();
      }

      /* hand the queued frames to the bridge */
      TRACE_LOOP( "flush, %zu bytes queued\n", channel.pending_bytes() );
      if ( !channel.flush() ) {
        bridge_error = channel.error();
        break;
      }
      TRACE_LOOP( "flush done\n" );
    } catch ( const Network::NetworkException& e ) {
      if ( !network->shutdown_in_progress() ) {
        overlays.get_notification_engine().set_network_error( e.what() );
      }

      platform::sleep_ms( 200 );
      freeze_timestamp();
    } catch ( const Crypto::CryptoException& e ) {
      if ( e.fatal ) {
        throw;
      } else {
        wchar_t tmp[128];
        swprintf( tmp, 128, L"Crypto exception: %s", e.what() );
        overlays.get_notification_engine().set_notification_string( std::wstring( tmp ) );
      }
    }
  }

  if ( !bridge_error.empty() ) {
    fprintf( stderr, "\nmosh: %s\n", bridge_error.c_str() );
  }

  return clean_shutdown;
}
