/*
 * mosh's transportinstruction.proto, implemented without libprotobuf.
 *
 *   message Instruction {
 *     optional uint32 protocol_version = 1;
 *     optional uint64 old_num = 2;
 *     optional uint64 new_num = 3;
 *     optional uint64 ack_num = 4;
 *     optional uint64 throwaway_num = 5;
 *     optional bytes  diff = 6;
 *     optional bytes  chaff = 7;
 *   }
 *
 * Only the accessors that mosh's transport code uses are provided. Absent
 * fields read as the proto2 default (0 / empty) and are not written back.
 */

#ifndef MOSH_ASHELL_TRANSPORTINSTRUCTION_PB_H
#define MOSH_ASHELL_TRANSPORTINSTRUCTION_PB_H

#include <cstdint>
#include <string>

namespace TransportBuffers {

class Instruction
{
public:
  Instruction() = default;

  uint32_t protocol_version( void ) const { return protocol_version_; }
  void set_protocol_version( uint32_t value )
  {
    protocol_version_ = value;
    has_protocol_version_ = true;
  }

  uint64_t old_num( void ) const { return old_num_; }
  void set_old_num( uint64_t value )
  {
    old_num_ = value;
    has_old_num_ = true;
  }

  uint64_t new_num( void ) const { return new_num_; }
  void set_new_num( uint64_t value )
  {
    new_num_ = value;
    has_new_num_ = true;
  }

  uint64_t ack_num( void ) const { return ack_num_; }
  void set_ack_num( uint64_t value )
  {
    ack_num_ = value;
    has_ack_num_ = true;
  }

  uint64_t throwaway_num( void ) const { return throwaway_num_; }
  void set_throwaway_num( uint64_t value )
  {
    throwaway_num_ = value;
    has_throwaway_num_ = true;
  }

  const std::string& diff( void ) const { return diff_; }
  void set_diff( const std::string& value )
  {
    diff_ = value;
    has_diff_ = true;
  }

  const std::string& chaff( void ) const { return chaff_; }
  void set_chaff( const std::string& value )
  {
    chaff_ = value;
    has_chaff_ = true;
  }

  bool ParseFromString( const std::string& input );
  std::string SerializeAsString( void ) const;

private:
  void clear( void );

  uint32_t protocol_version_ = 0;
  uint64_t old_num_ = 0;
  uint64_t new_num_ = 0;
  uint64_t ack_num_ = 0;
  uint64_t throwaway_num_ = 0;
  std::string diff_;
  std::string chaff_;

  bool has_protocol_version_ = false;
  bool has_old_num_ = false;
  bool has_new_num_ = false;
  bool has_ack_num_ = false;
  bool has_throwaway_num_ = false;
  bool has_diff_ = false;
  bool has_chaff_ = false;
};

} /* namespace TransportBuffers */

#endif /* MOSH_ASHELL_TRANSPORTINSTRUCTION_PB_H */
