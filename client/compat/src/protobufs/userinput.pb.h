/*
 * mosh's userinput.proto, implemented without libprotobuf.
 *
 *   message UserMessage  { repeated Instruction instruction = 1; }
 *   message Instruction  { extensions 2 to max; }
 *   message Keystroke    { optional bytes keys = 4; }
 *   message ResizeMessage{ optional int32 width = 5; optional int32 height = 6; }
 *   extend Instruction   { optional Keystroke keystroke = 2;
 *                          optional ResizeMessage resize = 3; }
 *
 * mosh's statesync/user.cc accesses the extensions through the generated
 * HasExtension / MutableExtension / GetExtension API, so the extension
 * identifiers are modelled as tag types and the accessors as overloads.
 */

#ifndef MOSH_ASHELL_USERINPUT_PB_H
#define MOSH_ASHELL_USERINPUT_PB_H

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>

namespace ClientBuffers {

struct KeystrokeTag {};
struct ResizeTag {};

extern const KeystrokeTag keystroke;
extern const ResizeTag resize;

class Keystroke
{
public:
  const std::string& keys( void ) const { return keys_; }
  void set_keys( const void* data, size_t size )
  {
    keys_.assign( static_cast<const char*>( data ), size );
    has_keys_ = true;
  }
  std::string* mutable_keys( void )
  {
    has_keys_ = true;
    return &keys_;
  }

  bool ParseFromString( const std::string& input );
  std::string SerializeAsString( void ) const;

private:
  std::string keys_;
  bool has_keys_ = false;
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

class Instruction
{
public:
  bool HasExtension( KeystrokeTag ) const { return has_keystroke_; }
  Keystroke* MutableExtension( KeystrokeTag )
  {
    has_keystroke_ = true;
    return &keystroke_;
  }
  const Keystroke& GetExtension( KeystrokeTag ) const { return keystroke_; }

  bool HasExtension( ResizeTag ) const { return has_resize_; }
  ResizeMessage* MutableExtension( ResizeTag )
  {
    has_resize_ = true;
    return &resize_;
  }
  const ResizeMessage& GetExtension( ResizeTag ) const { return resize_; }

  bool ParseFromString( const std::string& input );
  std::string SerializeAsString( void ) const;

private:
  Keystroke keystroke_;
  ResizeMessage resize_;
  bool has_keystroke_ = false;
  bool has_resize_ = false;
};

class UserMessage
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
  /* A deque keeps references stable while instructions are appended. */
  std::deque<Instruction> instructions_;
};

} /* namespace ClientBuffers */

#endif /* MOSH_ASHELL_USERINPUT_PB_H */
