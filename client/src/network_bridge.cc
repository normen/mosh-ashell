/*
 * Network::Connection over the bridge channel.
 *
 * This replaces mosh's src/network/network.cc. The state-synchronisation
 * layer above it (Network::Transport, TransportSender, Fragmenter) is mosh's
 * own code and is compiled unchanged; only the "put this datagram on the wire"
 * and "give me the next datagram" operations differ, because a WebAssembly
 * command has no sockets. The session key, the AES-OCB session, the sequence
 * numbers, the timestamps and the RTT estimate work exactly as upstream.
 */

#include "src/include/config.h"

#include <cerrno>
#include <cstring>

#include "src/crypto/byteorder.h"
#include "src/crypto/crypto.h"
#include "src/network/network.h"
#include "src/util/dos_assert.h"
#include "src/util/timestamp.h"

#include "bridge.h"

using namespace Network;
using namespace Crypto;

const uint64_t DIRECTION_MASK = uint64_t( 1 ) << 63;
const uint64_t SEQUENCE_MASK = uint64_t( -1 ) ^ DIRECTION_MASK;

namespace {
int g_default_mtu = 0;
}

void Network::set_default_mtu( int s_MTU )
{
  g_default_mtu = s_MTU;
}

/* Read in a packet */
Packet::Packet( const Message& message )
  : seq( message.nonce.val() & SEQUENCE_MASK ),
    direction( ( message.nonce.val() & DIRECTION_MASK ) ? TO_CLIENT : TO_SERVER ), timestamp( -1 ),
    timestamp_reply( -1 ), payload()
{
  dos_assert( message.text.size() >= 2 * sizeof( uint16_t ) );

  uint16_t net_timestamps[2];
  memcpy( net_timestamps, message.text.data(), sizeof( net_timestamps ) );
  timestamp = be16toh( net_timestamps[0] );
  timestamp_reply = be16toh( net_timestamps[1] );

  payload = std::string( message.text.begin() + 2 * sizeof( uint16_t ), message.text.end() );
}

/* Output from packet */
Message Packet::toMessage( void )
{
  uint64_t direction_seq = ( uint64_t( direction == TO_CLIENT ) << 63 ) | ( seq & SEQUENCE_MASK );

  uint16_t ts_net[2]
    = { static_cast<uint16_t>( htobe16( timestamp ) ), static_cast<uint16_t>( htobe16( timestamp_reply ) ) };

  std::string timestamps = std::string( (char*)ts_net, 2 * sizeof( uint16_t ) );

  return Message( Nonce( direction_seq ), timestamps + payload );
}

Packet Connection::new_packet( const std::string& s_payload )
{
  uint16_t outgoing_timestamp_reply = -1;

  uint64_t now = timestamp();

  if ( now - saved_timestamp_received_at < 1000 ) { /* we have a recent received timestamp */
    /* send "corrected" timestamp advanced by how long we held it */
    outgoing_timestamp_reply = saved_timestamp + ( now - saved_timestamp_received_at );
    saved_timestamp = -1;
    saved_timestamp_received_at = 0;
  }

  Packet p( direction, timestamp16(), outgoing_timestamp_reply, s_payload );

  return p;
}

void Connection::hop_port( void )
{
  /*
   * Upstream opens a second UDP socket to get a fresh source port, which is
   * what lets a mosh client roam across NAT bindings. The bridge owns the
   * socket, so we ask it to rebind instead; the server sees a new source
   * address and follows it.
   */
  last_port_choice = timestamp();
  bridge::channel().queue( bridge::kFrameRebind, std::string() );
}

Connection::Connection( const char* desired_ip, const char* desired_port ) /* server */
  : MTU( DEFAULT_MTU ), key(), session( key ), direction( TO_CLIENT ), saved_timestamp( -1 ),
    saved_timestamp_received_at( 0 ), expected_receiver_seq( 0 ), last_heard( -1 ), last_port_choice( -1 ),
    last_roundtrip_success( -1 ), RTT_hit( false ), SRTT( 1000 ), RTTVAR( 500 ), send_error(),
    has_remote_addr( false ), peer_ip( desired_ip ? desired_ip : "" ), peer_port( desired_port ? desired_port : "" )
{
  throw NetworkException( "this build has no server mode", ENOTSUP );
}

Connection::Connection( const char* key_str, const char* ip, const char* port ) /* client */
  : MTU( g_default_mtu > 0 ? g_default_mtu : DEFAULT_MTU ), key( key_str ), session( key ),
    direction( TO_SERVER ), saved_timestamp( -1 ), saved_timestamp_received_at( 0 ), expected_receiver_seq( 0 ),
    last_heard( -1 ), last_port_choice( -1 ), last_roundtrip_success( -1 ), RTT_hit( false ), SRTT( 1000 ),
    RTTVAR( 500 ), send_error(), has_remote_addr( true ), peer_ip( ip ? ip : "" ), peer_port( port ? port : "" )
{
  last_port_choice = timestamp();
}

void Connection::send( const std::string& s )
{
  Packet px = new_packet( s );

  std::string p = session.encrypt( px.toMessage() );

  bridge::Channel& channel = bridge::channel();
  if ( channel.take_oversize_warning() ) {
    /* The bridge could not put a datagram on the wire: fall back to mosh's
       payload MTU of last resort. */
    on_oversize();
  }
  if ( !channel.queue( bridge::kFrameDatagram, p ) ) {
    /* Make the failure available to the frontend, like a sendto() error. */
    send_error = "bridge: ";
    send_error += channel.error();
  }

  const uint64_t now = timestamp();
  if ( ( now - last_port_choice > PORT_HOP_INTERVAL ) && ( now - last_roundtrip_success > PORT_HOP_INTERVAL ) ) {
    hop_port();
  }
}

std::string Connection::recv( void )
{
  std::string wire;
  if ( !bridge::channel().pop_datagram( &wire ) ) {
    throw NetworkException( "No packet received", EAGAIN );
  }

  /* Upstream drops datagrams the kernel had to truncate; do the same, because
     the session buffers are sized for Session::RECEIVE_MTU. */
  if ( wire.size() > static_cast<size_t>( Session::RECEIVE_MTU ) ) {
    throw NetworkException( "Received oversize datagram", EMSGSIZE );
  }

  /* Throws CryptoException when the tag does not verify, exactly as upstream:
     a forged or corrupted datagram never reaches the state machine. */
  Packet p( session.decrypt( wire ) );

  dos_assert( p.direction == TO_CLIENT ); /* prevent malicious playback to sender */

  if ( p.seq
       < expected_receiver_seq ) { /* don't use (but do return) out-of-order packets for timestamp or targeting */
    return p.payload;
  }
  expected_receiver_seq = p.seq + 1; /* this is security-sensitive because a replay attack could otherwise
                                        screw up the timestamp and targeting */

  if ( p.timestamp != uint16_t( -1 ) ) {
    saved_timestamp = p.timestamp;
    saved_timestamp_received_at = timestamp();
    /* Upstream also reads the ECN bit here and asks the counterparty to slow
       down. The bridge does not expose control messages, so congestion
       notification is not available to this client. */
  }

  if ( p.timestamp_reply != uint16_t( -1 ) ) {
    uint16_t now = timestamp16();
    double R = timestamp_diff( now, p.timestamp_reply );

    if ( R < 5000 ) {   /* ignore large values, e.g. server was Ctrl-Zed */
      if ( !RTT_hit ) { /* first measurement */
        SRTT = R;
        RTTVAR = R / 2;
        RTT_hit = true;
      } else {
        const double alpha = 1.0 / 8.0;
        const double beta = 1.0 / 4.0;

        RTTVAR = ( 1 - beta ) * RTTVAR + ( beta * fabs( SRTT - R ) );
        SRTT = ( 1 - alpha ) * SRTT + ( alpha * R );
      }
    }
  }

  last_heard = timestamp();

  return p.payload;
}

const std::vector<int> Connection::fds( void ) const
{
  std::vector<int> ret;
  const int fd = bridge::channel().down_fd();
  if ( fd >= 0 ) {
    ret.push_back( fd );
  }
  return ret;
}

const Addr& Connection::get_remote_addr( void ) const
{
  static const Addr unknown = {};
  return unknown;
}

uint64_t Network::timestamp( void )
{
  return frozen_timestamp();
}

uint16_t Network::timestamp16( void )
{
  uint16_t ts = timestamp() % 65536;
  if ( ts == uint16_t( -1 ) ) {
    ts++;
  }
  return ts;
}

uint16_t Network::timestamp_diff( uint16_t tsnew, uint16_t tsold )
{
  int diff = tsnew - tsold;
  if ( diff < 0 ) {
    diff += 65536;
  }

  assert( diff >= 0 );
  assert( diff <= 65535 );

  return diff;
}

uint64_t Connection::timeout( void ) const
{
  uint64_t RTO = lrint( ceil( SRTT + 4 * RTTVAR ) );
  if ( RTO < MIN_RTO ) {
    RTO = MIN_RTO;
  } else if ( RTO > MAX_RTO ) {
    RTO = MAX_RTO;
  }
  return RTO;
}
