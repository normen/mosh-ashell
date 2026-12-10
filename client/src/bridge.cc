#include "bridge.h"

#include <cerrno>
#include <cstring>

#include <unistd.h>

#include "platform.h"

namespace bridge {

namespace {

const size_t kHeaderLength = 5;             /* type + 32-bit length */
const size_t kMaxFrameLength = 1024 * 1024; /* a datagram is at most 64 KiB */
const size_t kMaxQueuedBytes = 1024 * 1024; /* give up on a bridge that stalls */
const size_t kReadChunk = 65536;            /* read size per syscall */

void append_header( std::string* out, uint8_t type, uint32_t length )
{
  out->push_back( static_cast<char>( type ) );
  out->push_back( static_cast<char>( ( length >> 24 ) & 0xff ) );
  out->push_back( static_cast<char>( ( length >> 16 ) & 0xff ) );
  out->push_back( static_cast<char>( ( length >> 8 ) & 0xff ) );
  out->push_back( static_cast<char>( length & 0xff ) );
}

} /* namespace */

Channel& channel( void )
{
  static Channel instance;
  return instance;
}

void Channel::fail( const std::string& why )
{
  if ( !dead_ ) {
    dead_ = true;
    error_ = why;
  }
}

bool Channel::open( const std::string& down_path, const std::string& up_path )
{
  close();

  std::string error;
  if ( !platform::open_bridge( down_path, up_path, &error ) ) {
    fail( error );
    return false;
  }

  down_fd_ = platform::bridge_down_fd();
  up_fd_ = platform::bridge_up_fd();
  dead_ = false;
  error_.clear();
  in_.clear();
  in_offset_ = 0;
  out_.clear();
  out_offset_ = 0;
  datagrams_.clear();
  control_.clear();
  scratch_.assign( kReadChunk, 0 );
  last_progress_ms_ = platform::now_ms();
  return true;
}

void Channel::close( void )
{
  platform::close_bridge();
  down_fd_ = -1;
  up_fd_ = -1;
  in_.clear();
  in_offset_ = 0;
  out_.clear();
  out_offset_ = 0;
  datagrams_.clear();
  control_.clear();
  scratch_.clear();
  oversize_ = false;
}

bool Channel::queue( uint8_t type, const std::string& payload )
{
  if ( dead_ ) {
    return false;
  }
  if ( !is_open() ) {
    fail( "bridge is not open" );
    return false;
  }
  if ( payload.size() > kMaxFrameLength ) {
    fail( "frame too large" );
    return false;
  }
  if ( pending_bytes() + payload.size() + kHeaderLength > kMaxQueuedBytes ) {
    /* The bridge is not draining. Drop the datagram, the way mosh drops a
       datagram that the network refuses; the state will be resent. */
    fail( "bridge is not reading (outbound queue full)" );
    return false;
  }

  if ( !has_pending() ) {
    /* The clock for "has this queue moved" starts when it stops being empty. */
    last_progress_ms_ = platform::now_ms();
  }

  append_header( &out_, type, static_cast<uint32_t>( payload.size() ) );
  out_.append( payload );
  if ( type == kFrameDatagram ) {
    datagrams_out_++;
  }
  return true;
}

bool Channel::stalled( uint64_t timeout_ms ) const
{
  if ( !has_pending() ) {
    return false;
  }
  const uint64_t now = platform::now_ms();
  return now > last_progress_ms_ && ( now - last_progress_ms_ ) > timeout_ms;
}

bool Channel::flush( void )
{
  if ( dead_ ) {
    return false;
  }
  if ( !is_open() ) {
    fail( "bridge is not open" );
    return false;
  }

  while ( out_offset_ < out_.size() ) {
    const ssize_t written = ::write( up_fd_, out_.data() + out_offset_, out_.size() - out_offset_ );
    if ( written > 0 ) {
      out_offset_ += static_cast<size_t>( written );
      last_progress_ms_ = platform::now_ms();
      continue;
    }
    if ( written < 0 && ( errno == EAGAIN || errno == EWOULDBLOCK ) ) {
      break;
    }
    if ( written < 0 && errno == EINTR ) {
      continue;
    }
    fail( std::string( "bridge write failed: " ) + strerror( errno ) );
    return false;
  }

  if ( out_offset_ == out_.size() ) {
    out_.clear();
    out_offset_ = 0;
  } else if ( out_offset_ > 0 && out_offset_ >= out_.size() / 2 ) {
    out_.erase( 0, out_offset_ );
    out_offset_ = 0;
  }
  return true;
}

bool Channel::fill( void )
{
  if ( dead_ ) {
    return false;
  }
  if ( !is_open() ) {
    fail( "bridge is not open" );
    return false;
  }

  char* buffer = scratch_.data();
  const size_t buffer_size = scratch_.size();
  for ( ;; ) {
    const ssize_t got = ::read( down_fd_, buffer, buffer_size );
    if ( got > 0 ) {
      in_.append( buffer, static_cast<size_t>( got ) );
      continue;
    }
    if ( got == 0 ) {
      /* End of the file: nothing has been written since the last pass. */
      break;
    }
    if ( errno == EAGAIN || errno == EWOULDBLOCK ) {
      break;
    }
    if ( errno == EINTR ) {
      continue;
    }
    fail( std::string( "bridge read failed: " ) + strerror( errno ) );
    return false;
  }

  /* Decode as many complete frames as we have. */
  while ( in_.size() - in_offset_ >= kHeaderLength ) {
    const char* header = in_.data() + in_offset_;
    const uint8_t type = static_cast<uint8_t>( header[0] );
    const uint32_t length = ( static_cast<uint32_t>( static_cast<uint8_t>( header[1] ) ) << 24 )
                            | ( static_cast<uint32_t>( static_cast<uint8_t>( header[2] ) ) << 16 )
                            | ( static_cast<uint32_t>( static_cast<uint8_t>( header[3] ) ) << 8 )
                            | static_cast<uint32_t>( static_cast<uint8_t>( header[4] ) );

    if ( length > kMaxFrameLength ) {
      fail( "bridge sent an oversized frame" );
      return false;
    }
    if ( in_.size() - in_offset_ - kHeaderLength < length ) {
      break; /* wait for the rest */
    }

    std::string payload( in_.data() + in_offset_ + kHeaderLength, length );
    in_offset_ += kHeaderLength + length;

    if ( type == kFrameDatagram ) {
      datagrams_.push_back( std::move( payload ) );
      datagrams_in_++;
    } else if ( type == kFrameOversize ) {
      oversize_ = true;
    } else {
      Frame frame;
      frame.type = type;
      frame.payload = std::move( payload );
      control_.push_back( std::move( frame ) );
    }
  }

  if ( in_offset_ == in_.size() ) {
    in_.clear();
    in_offset_ = 0;
  } else if ( in_offset_ > 0 && in_offset_ >= in_.size() / 2 ) {
    in_.erase( 0, in_offset_ );
    in_offset_ = 0;
  }
  return true;
}

bool Channel::pop_datagram( std::string* out )
{
  if ( datagrams_.empty() ) {
    return false;
  }
  *out = std::move( datagrams_.front() );
  datagrams_.pop_front();
  return true;
}

bool Channel::pop_control( Frame* out )
{
  if ( control_.empty() ) {
    return false;
  }
  *out = std::move( control_.front() );
  control_.pop_front();
  return true;
}

bool Channel::take_oversize_warning( void )
{
  const bool reported = oversize_;
  oversize_ = false;
  return reported;
}

} /* namespace bridge */
