/*
 * mosh's STMClient with the terminal and network I/O replaced.
 *
 * Derived from mosh's src/frontend/stmclient.{h,cc} (GPL-3.0-or-later, see
 * client/mosh/COPYING). The state machine is unchanged: same overlays, same
 * prediction engine, same escape-key handling, same shutdown sequence. What
 * differs is how bytes and datagrams get in and out:
 *
 *   - the terminal comes from platform::tty_raw / platform::tty_size instead of
 *     termios and ioctl, and there are no signals: the window size is polled
 *   - datagrams come from the bridge channel instead of a UDP socket
 *   - the event loop uses platform::poll_fds instead of mosh's Select
 */

#ifndef STM_CLIENT_HPP
#define STM_CLIENT_HPP

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "src/frontend/terminaloverlay.h"
#include "src/network/networktransport.h"
#include "src/statesync/completeterminal.h"
#include "src/statesync/user.h"

class STMClient
{
private:
  std::string ip;
  std::string port;
  std::string key;

  int escape_key;
  int escape_pass_key;
  int escape_pass_key2;
  bool escape_requires_lf;
  std::wstring escape_key_help;

  int window_cols;
  int window_rows;
  uint64_t next_resize_check;

  /* Terminal input is read into this buffer. A WebAssembly stack is small, so
     it lives on the heap. */
  std::vector<char> input_buffer_;

  Terminal::Framebuffer local_framebuffer, new_state;
  Overlay::OverlayManager overlays;
  using NetworkType = Network::Transport<Network::UserStream, Terminal::Complete>;
  using NetworkPointer = std::shared_ptr<NetworkType>;
  NetworkPointer network;
  Terminal::Display display;

  std::wstring connecting_notification;
  bool repaint_requested, lf_entered, quit_sequence_started;
  bool clean_shutdown;
  unsigned int verbose;

  /* Set when the bridge reports that it is going away. */
  std::string bridge_error;

  /* Set when writing to the terminal fails, which is how the client learns
     that the bridge relaying its output has gone away. */
  bool terminal_write_failed;

  /* How many loop passes are still traced on stderr with -v. */
  int trace_budget;

  void write_terminal( const char* data, ssize_t len );

  void main_init( void );
  void process_network_input( void );
  bool process_user_input( const char* buf, size_t len );
  bool process_resize( void );
  void process_bridge_control( void );
  void output_new_frame( void );
  void start_shutdown( const std::wstring& message );

  bool still_connecting( void ) const
  {
    /* Initially, network == NULL */
    return network && ( network->get_remote_state_num() == 0 );
  }

public:
  STMClient( const char* s_ip,
             const char* s_port,
             const char* s_key,
             const char* predict_mode,
             unsigned int s_verbose,
             const char* predict_overwrite );

  void init( void );
  void shutdown( void );
  bool main( void );

  /* unused */
  STMClient( const STMClient& );
  STMClient& operator=( const STMClient& );
};

#endif
