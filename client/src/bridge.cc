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

std::string make_frame( uint8_t type, const std::string& payload )
{
  std::string frame;
  append_header( &frame, type, static_cast<uint32_t>( payload.size() ) );
  frame.append( payload );
  return frame;
}

std::string epoch_payload( uint64_t epoch )
{
  return std::to_string( epoch );
}

/* Reads the epoch out of an 'A' or 'C' payload: decimal digits and nothing
   else, so a malformed frame cannot be mistaken for a valid one. */
bool parse_epoch( const std::string& payload, uint64_t* epoch )
{
  if ( payload.empty() || payload.size() > 19 ) {
    return false;
  }
  uint64_t value = 0;
  for ( const char c : payload ) {
    if ( c < '0' || c > '9' ) {
      return false;
    }
    value = value * 10 + static_cast<uint64_t>( c - '0' );
  }
  *epoch = value;
  return true;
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

std::string Channel::generation_path( const std::string& base, uint64_t epoch ) const
{
  return base + ( ( epoch % 2 ) == 0 ? ".0" : ".1" );
}

bool Channel::open( const std::string& down_path, const std::string& up_path, uint64_t rotate_bytes )
{
  close();

  down_base_ = down_path;
  up_base_ = up_path;
  rotate_bytes_ = ( rotate_bytes < kMinRotateBytes ) ? kMinRotateBytes : rotate_bytes;
  down_epoch_ = 0;
  up_epoch_ = 0;
  up_acked_ = false;
  up_written_ = 0;
  quit_queued_ = false;
  rotations_ = 0;

  std::string error;
  down_fd_ = platform::open_channel( generation_path( down_base_, down_epoch_ ), platform::kChannelRead, true, &error );
  if ( down_fd_ < 0 ) {
    fail( error );
    return false;
  }
  up_fd_ = platform::open_channel( generation_path( up_base_, up_epoch_ ), platform::kChannelAppend, true, &error );
  if ( up_fd_ < 0 ) {
    platform::close_channel( down_fd_ );
    down_fd_ = -1;
    fail( error );
    return false;
  }

  dead_ = false;
  error_.clear();
  in_.clear();
  in_offset_ = 0;
  out_.clear();
  out_offset_ = 0;
  urgent_.clear();
  datagrams_.clear();
  control_.clear();
  scratch_.assign( kReadChunk, 0 );
  last_progress_ms_ = platform::now_ms();

  /* Say which generation of the down file we are reading, so that the bridge
     may reuse the other one. */
  return queue( kFrameAck, epoch_payload( down_epoch_ ) );
}

void Channel::close( void )
{
  platform::close_channel( down_fd_ );
  platform::close_channel( up_fd_ );
  down_fd_ = -1;
  up_fd_ = -1;
  in_.clear();
  in_offset_ = 0;
  out_.clear();
  out_offset_ = 0;
  urgent_.clear();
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

  /* Acknowledgements go out ahead of the data they would otherwise wait
     behind: the bridge cannot move its own file without them. */
  std::string* queue = ( type == kFrameAck ) ? &urgent_ : &out_;

  append_header( queue, type, static_cast<uint32_t>( payload.size() ) );
  queue->append( payload );
  if ( type == kFrameDatagram ) {
    datagrams_out_++;
  }
  if ( type == kFrameQuit ) {
    quit_queued_ = true;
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

/*
 * The bridge has written a 'C' frame: it now writes the other generation of
 * the down file. Move there and read it from the start.
 */
bool Channel::rotate_down( uint64_t epoch )
{
  const std::string path = generation_path( down_base_, epoch );

  platform::close_channel( down_fd_ );
  down_fd_ = -1;

  std::string error;
  down_fd_ = platform::open_channel( path, platform::kChannelRead, false, &error );
  if ( down_fd_ < 0 ) {
    fail( error );
    return false;
  }

  down_epoch_ = epoch;
  in_.clear();
  in_offset_ = 0;
  rotations_++;

  /* Only now may the bridge reuse the generation we have left. */
  return queue( kFrameAck, epoch_payload( down_epoch_ ) );
}

/*
 * The up file we are writing has grown past the threshold and the bridge has
 * said it is reading it. Write the 'C' frame that ends this generation, then
 * carry on in the other one.
 */
bool Channel::rotate_up( void )
{
  const uint64_t next = up_epoch_ + 1;
  const std::string frame = make_frame( kFrameRotate, epoch_payload( next ) );

  size_t offset = 0;
  while ( offset < frame.size() ) {
    const ssize_t written = ::write( up_fd_, frame.data() + offset, frame.size() - offset );
    if ( written > 0 ) {
      offset += static_cast<size_t>( written );
      continue;
    }
    if ( written < 0 && errno == EINTR ) {
      continue;
    }
    if ( written < 0 && ( errno == EAGAIN || errno == EWOULDBLOCK ) ) {
      /* A regular file does not refuse a write; if it ever does, wait rather
         than leave half a frame behind. */
      platform::sleep_ms( 1 );
      continue;
    }
    fail( std::string( "bridge write failed: " ) + strerror( errno ) );
    return false;
  }

  platform::close_channel( up_fd_ );
  up_fd_ = -1;

  std::string error;
  up_fd_ = platform::open_channel( generation_path( up_base_, next ), platform::kChannelAppend, false, &error );
  if ( up_fd_ < 0 ) {
    fail( error );
    return false;
  }

  up_epoch_ = next;
  up_acked_ = false;
  up_written_ = 0;
  rotations_++;
  return true;
}

void Channel::note_ack( const std::string& payload )
{
  uint64_t epoch = 0;
  if ( !parse_epoch( payload, &epoch ) ) {
    return;
  }
  if ( epoch == up_epoch_ ) {
    up_acked_ = true;
  }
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

  /* Acknowledgements are never held back. */
  while ( !urgent_.empty() ) {
    const ssize_t written = ::write( up_fd_, urgent_.data(), urgent_.size() );
    if ( written > 0 ) {
      urgent_.erase( 0, static_cast<size_t>( written ) );
      up_written_ += static_cast<size_t>( written );
      last_progress_ms_ = platform::now_ms();
      continue;
    }
    if ( written < 0 && errno == EINTR ) {
      continue;
    }
    if ( written < 0 && ( errno == EAGAIN || errno == EWOULDBLOCK ) ) {
      break;
    }
    fail( std::string( "bridge write failed: " ) + strerror( errno ) );
    return false;
  }

  /*
   * Nothing more goes into a file that has grown past the threshold until the
   * bridge has acknowledged this generation: the file must not keep growing
   * while we wait for permission to move to the other one. The frames wait in
   * the queue, which is where a slow bridge is absorbed anyway. The frame that
   * ends the session is exempt, so that the bridge is told we are leaving.
   */
  if ( up_written_ >= rotate_bytes_ && !up_acked_ && !quit_queued_ ) {
    return true;
  }

  while ( out_offset_ < out_.size() ) {
    const ssize_t written = ::write( up_fd_, out_.data() + out_offset_, out_.size() - out_offset_ );
    if ( written > 0 ) {
      out_offset_ += static_cast<size_t>( written );
      up_written_ += static_cast<size_t>( written );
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

  /* Move to the other generation only at a frame boundary, which is where the
     queue is empty. */
  if ( !has_pending() && up_acked_ && up_written_ >= rotate_bytes_ ) {
    if ( !rotate_up() ) {
      return false;
    }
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
    /* Read whatever the bridge has appended to the generation we are on. */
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
    bool rotated = false;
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
      } else if ( type == kFrameAck ) {
        note_ack( payload );
      } else if ( type == kFrameRotate ) {
        uint64_t epoch = 0;
        if ( !parse_epoch( payload, &epoch ) || epoch != down_epoch_ + 1 ) {
          fail( "the bridge moved to a generation we are not reading" );
          return false;
        }
        if ( in_offset_ != in_.size() ) {
          /* 'C' is the last frame of a generation, so anything after it would
             have to be carried into the next file, where it does not belong. */
          fail( "the bridge wrote a frame after moving to another generation" );
          return false;
        }
        if ( !rotate_down( epoch ) ) {
          return false;
        }
        rotated = true;
        break;
      } else {
        Frame frame;
        frame.type = type;
        frame.payload = std::move( payload );
        control_.push_back( std::move( frame ) );
      }
    }

    if ( !rotated ) {
      break;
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
