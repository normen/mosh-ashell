/*
 * Protocol-buffer wire format helpers.
 *
 * The port does not link libprotobuf: mosh's client only needs three tiny
 * proto2 messages, so the headers under client/compat/src/protobufs implement
 * them on top of these helpers. The encoding is standard protobuf, so the peer
 * (a real mosh-server) sees no difference.
 */

#ifndef MOSH_ASHELL_PBMINI_H
#define MOSH_ASHELL_PBMINI_H

#include <cstddef>
#include <cstdint>
#include <string>

namespace pbmini {

enum WireType {
  kWireVarint = 0,
  kWireFixed64 = 1,
  kWireBytes = 2,
  kWireFixed32 = 5,
};

class Writer
{
public:
  explicit Writer( std::string* out ) : out_( out ) {}

  void varint( uint64_t value );
  void tag( uint32_t field, uint32_t wire_type );

  void varint_field( uint32_t field, uint64_t value )
  {
    tag( field, kWireVarint );
    varint( value );
  }

  /* proto2 encodes negative int32 as a sign-extended 64-bit varint. */
  void int32_field( uint32_t field, int32_t value )
  {
    tag( field, kWireVarint );
    varint( static_cast<uint64_t>( static_cast<int64_t>( value ) ) );
  }

  void bytes_field( uint32_t field, const std::string& value );

private:
  std::string* out_;
};

class Reader
{
public:
  Reader( const char* data, size_t size ) : p_( data ), end_( data + size ) {}

  bool at_end( void ) const { return p_ == end_; }

  /* Reads a field key. Returns false at the end of the input or on malformed
     input; a malformed stream latches ok() to false. */
  bool next_tag( uint32_t* field, uint32_t* wire_type );

  bool read_varint( uint64_t* value );
  bool read_bytes( std::string* out );

  /* Skips a field of the given wire type. */
  bool skip( uint32_t wire_type );

  /* A view over the next `length` bytes, for nested messages. */
  bool sub( size_t length, Reader* out );

  bool ok( void ) const { return ok_; }

private:
  const char* p_;
  const char* end_;
  bool ok_ = true;
};

} /* namespace pbmini */

#endif /* MOSH_ASHELL_PBMINI_H */
