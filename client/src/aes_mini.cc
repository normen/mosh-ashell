/*
 * AES-128 (FIPS-197) behind nettle's API, for mosh's OCB implementation.
 *
 * The S-box and its inverse are derived at start-up from the definition in
 * FIPS-197 §5.1.1 rather than pasted in as tables, so there is nothing to
 * mistype. tests/test_aes.cc checks the implementation against the FIPS-197
 * appendix C vector.
 */

#include "nettle/aes.h"

#include <cstring>

namespace {

uint8_t sbox[256];
uint8_t inv_sbox[256];
bool tables_ready = false;

inline uint8_t rotl8( uint8_t x, int n )
{
  return static_cast<uint8_t>( ( x << n ) | ( x >> ( 8 - n ) ) );
}

/* multiplication by x in GF(2^8) modulo x^8 + x^4 + x^3 + x + 1 */
inline uint8_t xtime( uint8_t x )
{
  return static_cast<uint8_t>( ( x << 1 ) ^ ( ( x & 0x80 ) ? 0x1b : 0 ) );
}

uint8_t gmul( uint8_t a, uint8_t b )
{
  uint8_t result = 0;
  while ( b ) {
    if ( b & 1 ) {
      result ^= a;
    }
    a = xtime( a );
    b >>= 1;
  }
  return result;
}

void build_tables( void )
{
  /* Walk the multiplicative group: p runs over all non-zero elements (times 3),
     q over their inverses. */
  uint8_t p = 1;
  uint8_t q = 1;
  do {
    p = static_cast<uint8_t>( p ^ static_cast<uint8_t>( p << 1 ) ^ ( ( p & 0x80 ) ? 0x1b : 0 ) );
    q ^= static_cast<uint8_t>( q << 1 );
    q ^= static_cast<uint8_t>( q << 2 );
    q ^= static_cast<uint8_t>( q << 4 );
    q ^= static_cast<uint8_t>( ( q & 0x80 ) ? 0x09 : 0 );

    const uint8_t affine
      = static_cast<uint8_t>( q ^ rotl8( q, 1 ) ^ rotl8( q, 2 ) ^ rotl8( q, 3 ) ^ rotl8( q, 4 ) );
    sbox[p] = static_cast<uint8_t>( affine ^ 0x63 );
  } while ( p != 1 );
  sbox[0] = 0x63;

  for ( int i = 0; i < 256; i++ ) {
    inv_sbox[sbox[i]] = static_cast<uint8_t>( i );
  }
  tables_ready = true;
}

void ensure_tables( void )
{
  if ( !tables_ready ) {
    build_tables();
  }
}

uint32_t sub_word( uint32_t w )
{
  return ( static_cast<uint32_t>( sbox[( w >> 24 ) & 0xff] ) << 24 )
         | ( static_cast<uint32_t>( sbox[( w >> 16 ) & 0xff] ) << 16 )
         | ( static_cast<uint32_t>( sbox[( w >> 8 ) & 0xff] ) << 8 ) | static_cast<uint32_t>( sbox[w & 0xff] );
}

void expand_key( const uint8_t* key, uint32_t* rk )
{
  for ( int i = 0; i < 4; i++ ) {
    rk[i] = ( static_cast<uint32_t>( key[4 * i] ) << 24 ) | ( static_cast<uint32_t>( key[4 * i + 1] ) << 16 )
            | ( static_cast<uint32_t>( key[4 * i + 2] ) << 8 ) | static_cast<uint32_t>( key[4 * i + 3] );
  }

  uint8_t rcon = 1;
  for ( int i = 4; i < 44; i++ ) {
    uint32_t t = rk[i - 1];
    if ( ( i % 4 ) == 0 ) {
      t = ( t << 8 ) | ( t >> 24 ); /* RotWord */
      t = sub_word( t );
      t ^= static_cast<uint32_t>( rcon ) << 24;
      rcon = xtime( rcon );
    }
    rk[i] = rk[i - 4] ^ t;
  }
}

/* The state is a column-major 4x4 byte matrix: byte (row r, column c) is s[r + 4c]. */

inline void add_round_key( uint8_t* s, const uint32_t* rk )
{
  for ( int i = 0; i < 16; i++ ) {
    s[i] ^= static_cast<uint8_t>( ( rk[i / 4] >> ( 24 - 8 * ( i % 4 ) ) ) & 0xff );
  }
}

inline void sub_bytes( uint8_t* s )
{
  for ( int i = 0; i < 16; i++ ) {
    s[i] = sbox[s[i]];
  }
}

inline void inv_sub_bytes( uint8_t* s )
{
  for ( int i = 0; i < 16; i++ ) {
    s[i] = inv_sbox[s[i]];
  }
}

inline void shift_rows( uint8_t* s )
{
  uint8_t t[16];
  for ( int r = 0; r < 4; r++ ) {
    for ( int c = 0; c < 4; c++ ) {
      t[r + 4 * c] = s[r + 4 * ( ( c + r ) % 4 )];
    }
  }
  memcpy( s, t, 16 );
}

inline void inv_shift_rows( uint8_t* s )
{
  uint8_t t[16];
  for ( int r = 0; r < 4; r++ ) {
    for ( int c = 0; c < 4; c++ ) {
      t[r + 4 * c] = s[r + 4 * ( ( c + 4 - r ) % 4 )];
    }
  }
  memcpy( s, t, 16 );
}

inline void mix_columns( uint8_t* s )
{
  for ( int c = 0; c < 4; c++ ) {
    uint8_t* col = s + 4 * c;
    const uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
    col[0] = static_cast<uint8_t>( xtime( a0 ) ^ ( xtime( a1 ) ^ a1 ) ^ a2 ^ a3 );
    col[1] = static_cast<uint8_t>( a0 ^ xtime( a1 ) ^ ( xtime( a2 ) ^ a2 ) ^ a3 );
    col[2] = static_cast<uint8_t>( a0 ^ a1 ^ xtime( a2 ) ^ ( xtime( a3 ) ^ a3 ) );
    col[3] = static_cast<uint8_t>( ( xtime( a0 ) ^ a0 ) ^ a1 ^ a2 ^ xtime( a3 ) );
  }
}

inline void inv_mix_columns( uint8_t* s )
{
  for ( int c = 0; c < 4; c++ ) {
    uint8_t* col = s + 4 * c;
    const uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
    col[0] = static_cast<uint8_t>( gmul( a0, 14 ) ^ gmul( a1, 11 ) ^ gmul( a2, 13 ) ^ gmul( a3, 9 ) );
    col[1] = static_cast<uint8_t>( gmul( a0, 9 ) ^ gmul( a1, 14 ) ^ gmul( a2, 11 ) ^ gmul( a3, 13 ) );
    col[2] = static_cast<uint8_t>( gmul( a0, 13 ) ^ gmul( a1, 9 ) ^ gmul( a2, 14 ) ^ gmul( a3, 11 ) );
    col[3] = static_cast<uint8_t>( gmul( a0, 11 ) ^ gmul( a1, 13 ) ^ gmul( a2, 9 ) ^ gmul( a3, 14 ) );
  }
}

void encrypt_block( const uint32_t* rk, const uint8_t* in, uint8_t* out )
{
  uint8_t s[16];
  memcpy( s, in, 16 );

  add_round_key( s, rk );
  for ( int round = 1; round <= 10; round++ ) {
    sub_bytes( s );
    shift_rows( s );
    if ( round != 10 ) {
      mix_columns( s );
    }
    add_round_key( s, rk + 4 * round );
  }
  memcpy( out, s, 16 );
}

void decrypt_block( const uint32_t* rk, const uint8_t* in, uint8_t* out )
{
  uint8_t s[16];
  memcpy( s, in, 16 );

  add_round_key( s, rk + 40 );
  for ( int round = 9; round >= 1; round-- ) {
    inv_shift_rows( s );
    inv_sub_bytes( s );
    add_round_key( s, rk + 4 * round );
    inv_mix_columns( s );
  }
  inv_shift_rows( s );
  inv_sub_bytes( s );
  add_round_key( s, rk );
  memcpy( out, s, 16 );
}

} /* namespace */

extern "C" {

void nettle_aes128_set_encrypt_key( struct aes128_ctx* ctx, const uint8_t* key )
{
  ensure_tables();
  expand_key( key, ctx->rk );
}

void nettle_aes128_set_decrypt_key( struct aes128_ctx* ctx, const uint8_t* key )
{
  /* The inverse cipher uses the same round keys, in reverse order. */
  ensure_tables();
  expand_key( key, ctx->rk );
}

void nettle_aes128_encrypt( const struct aes128_ctx* ctx, size_t length, uint8_t* dst, const uint8_t* src )
{
  ensure_tables();
  for ( size_t offset = 0; offset + AES_BLOCK_SIZE <= length; offset += AES_BLOCK_SIZE ) {
    encrypt_block( ctx->rk, src + offset, dst + offset );
  }
}

void nettle_aes128_decrypt( const struct aes128_ctx* ctx, size_t length, uint8_t* dst, const uint8_t* src )
{
  ensure_tables();
  for ( size_t offset = 0; offset + AES_BLOCK_SIZE <= length; offset += AES_BLOCK_SIZE ) {
    decrypt_block( ctx->rk, src + offset, dst + offset );
  }
}

} /* extern "C" */
