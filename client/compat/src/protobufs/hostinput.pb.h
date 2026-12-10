/*
 * mosh's hostinput.proto, implemented without libprotobuf.
 *
 *   message HostMessage   { repeated Instruction instruction = 1; }
 *   message Instruction   { extensions 2 to max; }
 *   message HostBytes     { optional bytes hoststring = 4; }
 *   message ResizeMessage { optional int32 width = 5; optional int32 height = 6; }
 *   message EchoAck       { optional uint64 echo_ack_num = 8; }
 *   extend Instruction    { optional HostBytes hostbytes = 2;
 *                           optional ResizeMessage resize = 3;
 *                           optional EchoAck echoack = 7; }
 *
 * Used by statesync/completeterminal.cc, which the client shares with the
 * server: the client applies the server's diffs and sends back echo
 * acknowledgements.
 */

#ifndef MOSH_ASHELL_HOSTINPUT_PB_H
#define MOSH_ASHELL_HOSTINPUT_PB_H

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>

namespace HostBuffers {

struct HostBytesTag {};
struct ResizeTag {};
struct EchoAckTag {};

extern const HostBytesTag hostbytes;
extern const ResizeTag resize;
extern const EchoAckTag echoack;

class HostBytes
{
public:
  const std::string& hoststring( void ) const { return hoststring_; }
  void set_hoststring( const std::string& value )
  {
    hoststring_ = value;
    has_hoststring_ = true;
  }
  std::string* mutable_hoststring( void )
  {
    has_hoststring_ = true;
    return &hoststring_;
  }

  bool ParseFromString( const std::string& input );
  std::string SerializeAsString( void ) const;

private:
  std::string hoststring_;
  bool has_hoststring_ = false;
};

class ResizeMessage
{
public:
  int32_t width( void ) const { return width_; }
  void set_width( int32_t value )
  {
    width_ = value;
    has_width_ = true;
  }

  int32_t height( void ) const { return height_; }
  void set_height( int32_t value )
  {
    height_ = value;
    has_height_ = true;
  }

  bool ParseFromString( const std::string& input );
  std::string SerializeAsString( void ) const;

private:
  int32_t width_ = 0;
  int32_t height_ = 0;
  bool has_width_ = false;
  bool has_height_ = false;
};

class EchoAck
{
public:
  uint64_t echo_ack_num( void ) const { return echo_ack_num_; }
  void set_echo_ack_num( uint64_t value )
  {
    echo_ack_num_ = value;
    has_echo_ack_num_ = true;
  }

  bool ParseFromString( const std::string& input );
  std::string SerializeAsString( void ) const;

private:
  uint64_t echo_ack_num_ = 0;
  bool has_echo_ack_num_ = false;
};

class Instruction
{
public:
  bool HasExtension( HostBytesTag ) const { return has_hostbytes_; }
  HostBytes* MutableExtension( HostBytesTag )
  {
    has_hostbytes_ = true;
    return &hostbytes_;
  }
  const HostBytes& GetExtension( HostBytesTag ) const { return hostbytes_; }

  bool HasExtension( ResizeTag ) const { return has_resize_; }
  ResizeMessage* MutableExtension( ResizeTag )
  {
    has_resize_ = true;
    return &resize_;
  }
  const ResizeMessage& GetExtension( ResizeTag ) const { return resize_; }

  bool HasExtension( EchoAckTag ) const { return has_echoack_; }
  EchoAck* MutableExtension( EchoAckTag )
  {
    has_echoack_ = true;
    return &echoack_;
  }
  const EchoAck& GetExtension( EchoAckTag ) const { return echoack_; }

  bool ParseFromString( const std::string& input );
  std::string SerializeAsString( void ) const;

private:
  HostBytes hostbytes_;
  ResizeMessage resize_;
  EchoAck echoack_;
  bool has_hostbytes_ = false;
  bool has_resize_ = false;
  bool has_echoack_ = false;
};

class HostMessage
{
public:
  int instruction_size( void ) const { return static_cast<int>( instructions_.size() ); }
  const Instruction& instruction( int index ) const { return instructions_[index]; }
  Instruction* mutable_instruction( int index ) { return &instructions_[index]; }
  Instruction* add_instruction( void )
  {
    instructions_.emplace_back();
    return &instructions_.back();
  }

  bool ParseFromString( const std::string& input );
  std::string SerializeAsString( void ) const;

private:
  std::deque<Instruction> instructions_;
};

} /* namespace HostBuffers */

#endif /* MOSH_ASHELL_HOSTINPUT_PB_H */
