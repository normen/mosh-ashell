/*
 * mosh's src/network/network.h without the socket layer.
 *
 * The a-Shell port cannot open UDP sockets from WebAssembly, so Network::Connection
 * carries datagrams over a bridge process instead (client/src/network_bridge.cc,
 * client/src/bridge.h). Everything above this file - the state-synchronisation
 * transport, the fragmenter, the sender - is mosh's own code and is unchanged,
 * so this header keeps the interface those files expect:
 *
 *   src/network/networktransport.h, networktransport-impl.h,
 *   src/network/transportsender.h, transportsender-impl.h,
 *   src/frontend/terminaloverlay.h
 */

#ifndef NETWORK_HPP
#define NETWORK_HPP

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <string>
#include <vector>

/* socklen_t, used by Transport's peer-address accessors. */
#include <sys/socket.h>

#include "src/crypto/crypto.h"

using namespace Crypto;

namespace Network {
static const unsigned int MOSH_PROTOCOL_VERSION = 2; /* bumped for echo-ack */

uint64_t timestamp( void );
uint16_t timestamp16( void );
uint16_t timestamp_diff( uint16_t tsnew, uint16_t tsold );

/* Overrides the application datagram MTU of connections created afterwards.
   Zero restores the default. */
void set_default_mtu( int s_MTU );

class NetworkException : public std::exception
{
public:
  std::string function;
  int the_errno;

private:
  std::string my_what;

public:
  NetworkException( std::string s_function = "<none>", int s_errno = 0 )
    : function( s_function ), the_errno( s_errno ), my_what( function + ": " + strerror( the_errno ) )
  {}
  const char* what() const throw() { return my_what.c_str(); }
  ~NetworkException() throw() {}
};

enum Direction
{
  TO_SERVER = 0,
  TO_CLIENT = 1
};

class Packet
{
public:
  const uint64_t seq;
  Direction direction;
  uint16_t timestamp, timestamp_reply;
  std::string payload;

  Packet( Direction s_direction, uint16_t s_timestamp, uint16_t s_timestamp_reply, const std::string& s_payload )
    : seq( Crypto::unique() ), direction( s_direction ), timestamp( s_timestamp ),
      timestamp_reply( s_timestamp_reply ), payload( s_payload )
  {}

  Packet( const Message& message );

  Message toMessage( void );
};

/*
 * The bridge owns the UDP socket, so the client never learns the peer's
 * address. Transport still exposes it (mosh-server uses it), so an opaque
 * placeholder keeps that interface intact.
 */
struct Addr {
  unsigned char opaque[32];
};

class Connection
{
private:
  static const uint64_t MIN_RTO = 50;   /* ms */
  static const uint64_t MAX_RTO = 1000; /* ms */

  /* Application datagram MTU. mosh derives it from the address family
     (1252 for IPv4, 1216 for IPv6); the bridge hides the family, so the
     port uses the smaller, always-safe value unless told otherwise. */
  static const int DEFAULT_MTU = 1216;
  /* Payload MTU of last resort, as in mosh. */
  static const int FALLBACK_MTU = 500;

  static const unsigned int PORT_HOP_INTERVAL = 10000;

  int MTU; /* application datagram MTU */

  Base64Key key;
  Session session;

  Direction direction;
  uint16_t saved_timestamp;
  uint64_t saved_timestamp_received_at;
  uint64_t expected_receiver_seq;

  uint64_t last_heard;
  uint64_t last_port_choice;
  uint64_t last_roundtrip_success; /* transport layer needs to tell us this */

  bool RTT_hit;
  double SRTT;
  double RTTVAR;

  /* Error from the bridge. */
  std::string send_error;

  bool has_remote_addr;

  /* Kept for diagnostics only; the bridge does the addressing. */
  std::string peer_ip;
  std::string peer_port;

  Packet new_packet( const std::string& s_payload );

  void hop_port( void );

public:
  /* Network transport overhead. */
  static const int ADDED_BYTES = 8 /* seqno/nonce */ + 4 /* timestamps */;

  Connection( const char* key_str, const char* ip, const char* port ); /* client */

  /*
   * mosh's Transport also has a server constructor. The port has no server
   * mode; this declaration exists only so that the template definition
   * parses (clang checks the non-dependent mem-initializer at definition
   * time) and it throws if it is ever called.
   */
  Connection( const char* desired_ip, const char* desired_port ); /* server */

  void send( const std::string& s );
  std::string recv( void );
  const std::vector<int> fds( void ) const;
  int get_MTU( void ) const { return MTU; }
  void set_MTU( int s_MTU ) { MTU = s_MTU; }

  std::string port( void ) const { return peer_port; }
  const std::string& ip( void ) const { return peer_ip; }
  std::string get_key( void ) const { return key.printable_key(); }
  bool get_has_remote_addr( void ) const { return has_remote_addr; }

  uint64_t timeout( void ) const;
  double get_SRTT( void ) const { return SRTT; }

  const Addr& get_remote_addr( void ) const;
  socklen_t get_remote_addr_len( void ) const { return 0; }

  std::string& get_send_error( void ) { return send_error; }

  void set_last_roundtrip_success( uint64_t s_success ) { last_roundtrip_success = s_success; }

  /* Called when the bridge reports that a datagram did not fit. */
  void on_oversize( void ) { MTU = FALLBACK_MTU; }
};
}

#endif
