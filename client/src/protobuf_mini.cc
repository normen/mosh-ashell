/*
 * Implementation of the three mosh protobuf messages on top of pbmini.h.
 *
 * The wire format is plain protobuf, so a real mosh-server interoperates with
 * this client unchanged; tests/e2e.sh exercises that against mosh-server.
 */

#include "pbmini.h"

#include "src/protobufs/hostinput.pb.h"
#include "src/protobufs/transportinstruction.pb.h"
#include "src/protobufs/userinput.pb.h"

namespace pbmini {

void Writer::varint( uint64_t value )
{
  while ( value >= 0x80 ) {
    out_->push_back( static_cast<char>( ( value & 0x7f ) | 0x80 ) );
    value >>= 7;
  }
  out_->push_back( static_cast<char>( value ) );
}

void Writer::tag( uint32_t field, uint32_t wire_type )
{
  varint( ( static_cast<uint64_t>( field ) << 3 ) | wire_type );
}

void Writer::bytes_field( uint32_t field, const std::string& value )
{
  tag( field, kWireBytes );
  varint( value.size() );
  out_->append( value );
}

bool Reader::read_varint( uint64_t* value )
{
  uint64_t result = 0;
  for ( int shift = 0; shift < 64; shift += 7 ) {
    if ( p_ == end_ ) {
      ok_ = false;
      return false;
    }
    const uint8_t byte = static_cast<uint8_t>( *p_++ );
    if ( shift == 63 && byte > 1 ) { /* would overflow 64 bits */
      ok_ = false;
      return false;
    }
    result |= static_cast<uint64_t>( byte & 0x7f ) << shift;
    if ( ( byte & 0x80 ) == 0 ) {
      *value = result;
      return true;
    }
  }
  ok_ = false; /* more than ten bytes */
  return false;
}

bool Reader::next_tag( uint32_t* field, uint32_t* wire_type )
{
  uint64_t key = 0;
  if ( !read_varint( &key ) ) {
    return false;
  }
  *field = static_cast<uint32_t>( key >> 3 );
  *wire_type = static_cast<uint32_t>( key & 0x7 );
  if ( *field == 0 ) {
    ok_ = false;
    return false;
  }
  return true;
}

bool Reader::read_bytes( std::string* out )
{
  uint64_t length = 0;
  if ( !read_varint( &length ) ) {
    return false;
  }
  if ( length > static_cast<uint64_t>( end_ - p_ ) ) {
    ok_ = false;
    return false;
  }
  out->assign( p_, static_cast<size_t>( length ) );
  p_ += length;
  return true;
}

bool Reader::sub( size_t length, Reader* out )
{
  if ( length > static_cast<size_t>( end_ - p_ ) ) {
    ok_ = false;
    return false;
  }
  *out = Reader( p_, length );
  p_ += length;
  return true;
}

bool Reader::skip( uint32_t wire_type )
{
  uint64_t scratch = 0;
  std::string discarded;

  switch ( wire_type ) {
    case kWireVarint:
      return read_varint( &scratch );
    case kWireFixed64:
      if ( end_ - p_ < 8 ) {
        ok_ = false;
        return false;
      }
      p_ += 8;
      return true;
    case kWireBytes:
      return read_bytes( &discarded );
    case kWireFixed32:
      if ( end_ - p_ < 4 ) {
        ok_ = false;
        return false;
      }
      p_ += 4;
      return true;
    default: /* groups are not used by mosh's messages */
      ok_ = false;
      return false;
  }
}

} /* namespace pbmini */

namespace {

/* Reads a length-delimited submessage and hands it to a nested parser. */
template<class Message>
bool parse_submessage( pbmini::Reader& reader, uint32_t wire_type, Message* message )
{
  if ( wire_type != pbmini::kWireBytes ) {
    return false;
  }
  std::string encoded;
  if ( !reader.read_bytes( &encoded ) ) {
    return false;
  }
  return message->ParseFromString( encoded );
}

template<class Message>
bool parse_repeated( pbmini::Reader& reader, uint32_t wire_type, Message* container )
{
  if ( wire_type != pbmini::kWireBytes ) {
    return false;
  }
  std::string encoded;
  if ( !reader.read_bytes( &encoded ) ) {
    return false;
  }
  return container->add_instruction()->ParseFromString( encoded );
}

} /* namespace */

/* ------------------------------------------------------------------ */
/* TransportBuffers::Instruction                                      */
/* ------------------------------------------------------------------ */

namespace TransportBuffers {

void Instruction::clear( void )
{
  protocol_version_ = 0;
  old_num_ = new_num_ = ack_num_ = throwaway_num_ = 0;
  diff_.clear();
  chaff_.clear();
  has_protocol_version_ = has_old_num_ = has_new_num_ = false;
  has_ack_num_ = has_throwaway_num_ = has_diff_ = has_chaff_ = false;
}

bool Instruction::ParseFromString( const std::string& input )
{
  clear();

  pbmini::Reader reader( input.data(), input.size() );
  uint32_t field = 0;
  uint32_t wire_type = 0;
  uint64_t number = 0;

  while ( !reader.at_end() ) {
    if ( !reader.next_tag( &field, &wire_type ) ) {
      return false;
    }
    switch ( field ) {
      case 1:
        if ( wire_type != pbmini::kWireVarint || !reader.read_varint( &number ) ) {
          return false;
        }
        set_protocol_version( static_cast<uint32_t>( number ) );
        break;
      case 2:
        if ( wire_type != pbmini::kWireVarint || !reader.read_varint( &number ) ) {
          return false;
        }
        set_old_num( number );
        break;
      case 3:
        if ( wire_type != pbmini::kWireVarint || !reader.read_varint( &number ) ) {
          return false;
        }
        set_new_num( number );
        break;
      case 4:
        if ( wire_type != pbmini::kWireVarint || !reader.read_varint( &number ) ) {
          return false;
        }
        set_ack_num( number );
        break;
      case 5:
        if ( wire_type != pbmini::kWireVarint || !reader.read_varint( &number ) ) {
          return false;
        }
        set_throwaway_num( number );
        break;
      case 6: {
        std::string value;
        if ( wire_type != pbmini::kWireBytes || !reader.read_bytes( &value ) ) {
          return false;
        }
        set_diff( value );
        break;
      }
      case 7: {
        std::string value;
        if ( wire_type != pbmini::kWireBytes || !reader.read_bytes( &value ) ) {
          return false;
        }
        set_chaff( value );
        break;
      }
      default:
        if ( !reader.skip( wire_type ) ) {
          return false;
        }
        break;
    }
  }
  return reader.ok();
}

std::string Instruction::SerializeAsString( void ) const
{
  std::string out;
  pbmini::Writer writer( &out );

  if ( has_protocol_version_ ) {
    writer.varint_field( 1, protocol_version_ );
  }
  if ( has_old_num_ ) {
    writer.varint_field( 2, old_num_ );
  }
  if ( has_new_num_ ) {
    writer.varint_field( 3, new_num_ );
  }
  if ( has_ack_num_ ) {
    writer.varint_field( 4, ack_num_ );
  }
  if ( has_throwaway_num_ ) {
    writer.varint_field( 5, throwaway_num_ );
  }
  if ( has_diff_ ) {
    writer.bytes_field( 6, diff_ );
  }
  if ( has_chaff_ ) {
    writer.bytes_field( 7, chaff_ );
  }
  return out;
}

} /* namespace TransportBuffers */

/* ------------------------------------------------------------------ */
/* ClientBuffers                                                      */
/* ------------------------------------------------------------------ */

namespace ClientBuffers {

const KeystrokeTag keystroke;
const ResizeTag resize;

bool Keystroke::ParseFromString( const std::string& input )
{
  keys_.clear();
  has_keys_ = false;

  pbmini::Reader reader( input.data(), input.size() );
  uint32_t field = 0;
  uint32_t wire_type = 0;

  while ( !reader.at_end() ) {
    if ( !reader.next_tag( &field, &wire_type ) ) {
      return false;
    }
    if ( field == 4 ) {
      std::string value;
      if ( wire_type != pbmini::kWireBytes || !reader.read_bytes( &value ) ) {
        return false;
      }
      set_keys( value.data(), value.size() );
    } else if ( !reader.skip( wire_type ) ) {
      return false;
    }
  }
  return reader.ok();
}

std::string Keystroke::SerializeAsString( void ) const
{
  std::string out;
  pbmini::Writer writer( &out );
  if ( has_keys_ ) {
    writer.bytes_field( 4, keys_ );
  }
  return out;
}

bool ResizeMessage::ParseFromString( const std::string& input )
{
  width_ = height_ = 0;
  has_width_ = has_height_ = false;

  pbmini::Reader reader( input.data(), input.size() );
  uint32_t field = 0;
  uint32_t wire_type = 0;
  uint64_t number = 0;

  while ( !reader.at_end() ) {
    if ( !reader.next_tag( &field, &wire_type ) ) {
      return false;
    }
    if ( field == 5 || field == 6 ) {
      if ( wire_type != pbmini::kWireVarint || !reader.read_varint( &number ) ) {
        return false;
      }
      const int32_t value = static_cast<int32_t>( static_cast<uint32_t>( number ) );
      if ( field == 5 ) {
        set_width( value );
      } else {
        set_height( value );
      }
    } else if ( !reader.skip( wire_type ) ) {
      return false;
    }
  }
  return reader.ok();
}

std::string ResizeMessage::SerializeAsString( void ) const
{
  std::string out;
  pbmini::Writer writer( &out );
  if ( has_width_ ) {
    writer.int32_field( 5, width_ );
  }
  if ( has_height_ ) {
    writer.int32_field( 6, height_ );
  }
  return out;
}

bool Instruction::ParseFromString( const std::string& input )
{
  has_keystroke_ = has_resize_ = false;
  keystroke_ = Keystroke();
  resize_ = ResizeMessage();

  pbmini::Reader reader( input.data(), input.size() );
  uint32_t field = 0;
  uint32_t wire_type = 0;

  while ( !reader.at_end() ) {
    if ( !reader.next_tag( &field, &wire_type ) ) {
      return false;
    }
    switch ( field ) {
      case 2:
        if ( !parse_submessage( reader, wire_type, MutableExtension( keystroke ) ) ) {
          return false;
        }
        break;
      case 3:
        if ( !parse_submessage( reader, wire_type, MutableExtension( resize ) ) ) {
          return false;
        }
        break;
      default:
        if ( !reader.skip( wire_type ) ) {
          return false;
        }
        break;
    }
  }
  return reader.ok();
}

std::string Instruction::SerializeAsString( void ) const
{
  std::string out;
  pbmini::Writer writer( &out );
  if ( has_keystroke_ ) {
    writer.bytes_field( 2, keystroke_.SerializeAsString() );
  }
  if ( has_resize_ ) {
    writer.bytes_field( 3, resize_.SerializeAsString() );
  }
  return out;
}

bool UserMessage::ParseFromString( const std::string& input )
{
  instructions_.clear();

  pbmini::Reader reader( input.data(), input.size() );
  uint32_t field = 0;
  uint32_t wire_type = 0;

  while ( !reader.at_end() ) {
    if ( !reader.next_tag( &field, &wire_type ) ) {
      return false;
    }
    if ( field == 1 ) {
      if ( !parse_repeated( reader, wire_type, this ) ) {
        return false;
      }
    } else if ( !reader.skip( wire_type ) ) {
      return false;
    }
  }
  return reader.ok();
}

std::string UserMessage::SerializeAsString( void ) const
{
  std::string out;
  pbmini::Writer writer( &out );
  for ( const Instruction& instruction : instructions_ ) {
    writer.bytes_field( 1, instruction.SerializeAsString() );
  }
  return out;
}

} /* namespace ClientBuffers */

/* ------------------------------------------------------------------ */
/* HostBuffers                                                        */
/* ------------------------------------------------------------------ */

namespace HostBuffers {

const HostBytesTag hostbytes;
const ResizeTag resize;
const EchoAckTag echoack;

bool HostBytes::ParseFromString( const std::string& input )
{
  hoststring_.clear();
  has_hoststring_ = false;

  pbmini::Reader reader( input.data(), input.size() );
  uint32_t field = 0;
  uint32_t wire_type = 0;

  while ( !reader.at_end() ) {
    if ( !reader.next_tag( &field, &wire_type ) ) {
      return false;
    }
    if ( field == 4 ) {
      std::string value;
      if ( wire_type != pbmini::kWireBytes || !reader.read_bytes( &value ) ) {
        return false;
      }
      set_hoststring( value );
    } else if ( !reader.skip( wire_type ) ) {
      return false;
    }
  }
  return reader.ok();
}

std::string HostBytes::SerializeAsString( void ) const
{
  std::string out;
  pbmini::Writer writer( &out );
  if ( has_hoststring_ ) {
    writer.bytes_field( 4, hoststring_ );
  }
  return out;
}

bool ResizeMessage::ParseFromString( const std::string& input )
{
  width_ = height_ = 0;
  has_width_ = has_height_ = false;

  pbmini::Reader reader( input.data(), input.size() );
  uint32_t field = 0;
  uint32_t wire_type = 0;
  uint64_t number = 0;

  while ( !reader.at_end() ) {
    if ( !reader.next_tag( &field, &wire_type ) ) {
      return false;
    }
    if ( field == 5 || field == 6 ) {
      if ( wire_type != pbmini::kWireVarint || !reader.read_varint( &number ) ) {
        return false;
      }
      const int32_t value = static_cast<int32_t>( static_cast<uint32_t>( number ) );
      if ( field == 5 ) {
        set_width( value );
      } else {
        set_height( value );
      }
    } else if ( !reader.skip( wire_type ) ) {
      return false;
    }
  }
  return reader.ok();
}

std::string ResizeMessage::SerializeAsString( void ) const
{
  std::string out;
  pbmini::Writer writer( &out );
  if ( has_width_ ) {
    writer.int32_field( 5, width_ );
  }
  if ( has_height_ ) {
    writer.int32_field( 6, height_ );
  }
  return out;
}

bool EchoAck::ParseFromString( const std::string& input )
{
  echo_ack_num_ = 0;
  has_echo_ack_num_ = false;

  pbmini::Reader reader( input.data(), input.size() );
  uint32_t field = 0;
  uint32_t wire_type = 0;
  uint64_t number = 0;

  while ( !reader.at_end() ) {
    if ( !reader.next_tag( &field, &wire_type ) ) {
      return false;
    }
    if ( field == 8 ) {
      if ( wire_type != pbmini::kWireVarint || !reader.read_varint( &number ) ) {
        return false;
      }
      set_echo_ack_num( number );
    } else if ( !reader.skip( wire_type ) ) {
      return false;
    }
  }
  return reader.ok();
}

std::string EchoAck::SerializeAsString( void ) const
{
  std::string out;
  pbmini::Writer writer( &out );
  if ( has_echo_ack_num_ ) {
    writer.varint_field( 8, echo_ack_num_ );
  }
  return out;
}

bool Instruction::ParseFromString( const std::string& input )
{
  has_hostbytes_ = has_resize_ = has_echoack_ = false;
  hostbytes_ = HostBytes();
  resize_ = ResizeMessage();
  echoack_ = EchoAck();

  pbmini::Reader reader( input.data(), input.size() );
  uint32_t field = 0;
  uint32_t wire_type = 0;

  while ( !reader.at_end() ) {
    if ( !reader.next_tag( &field, &wire_type ) ) {
      return false;
    }
    switch ( field ) {
      case 2:
        if ( !parse_submessage( reader, wire_type, MutableExtension( hostbytes ) ) ) {
          return false;
        }
        break;
      case 3:
        if ( !parse_submessage( reader, wire_type, MutableExtension( resize ) ) ) {
          return false;
        }
        break;
      case 7:
        if ( !parse_submessage( reader, wire_type, MutableExtension( echoack ) ) ) {
          return false;
        }
        break;
      default:
        if ( !reader.skip( wire_type ) ) {
          return false;
        }
        break;
    }
  }
  return reader.ok();
}

std::string Instruction::SerializeAsString( void ) const
{
  std::string out;
  pbmini::Writer writer( &out );
  if ( has_hostbytes_ ) {
    writer.bytes_field( 2, hostbytes_.SerializeAsString() );
  }
  if ( has_resize_ ) {
    writer.bytes_field( 3, resize_.SerializeAsString() );
  }
  if ( has_echoack_ ) {
    writer.bytes_field( 7, echoack_.SerializeAsString() );
  }
  return out;
}

bool HostMessage::ParseFromString( const std::string& input )
{
  instructions_.clear();

  pbmini::Reader reader( input.data(), input.size() );
  uint32_t field = 0;
  uint32_t wire_type = 0;

  while ( !reader.at_end() ) {
    if ( !reader.next_tag( &field, &wire_type ) ) {
      return false;
    }
    if ( field == 1 ) {
      if ( !parse_repeated( reader, wire_type, this ) ) {
        return false;
      }
    } else if ( !reader.skip( wire_type ) ) {
      return false;
    }
  }
  return reader.ok();
}

std::string HostMessage::SerializeAsString( void ) const
{
  std::string out;
  pbmini::Writer writer( &out );
  for ( const Instruction& instruction : instructions_ ) {
    writer.bytes_field( 1, instruction.SerializeAsString() );
  }
  return out;
}

} /* namespace HostBuffers */
