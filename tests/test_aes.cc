/*
 * Known-answer test for the AES-128 implementation behind nettle's API
 * (client/src/aes_mini.cc).
 *
 * The vectors are the AES-128 example from FIPS-197, appendix C.1, plus a
 * multi-block and an in-place case, because mosh's OCB mode calls
 * nettle_aes128_encrypt() with src == dst and with several blocks at a time.
 */

#include <cstdio>
#include <cstring>

#include "nettle/aes.h"

static int failures = 0;

static void check( const char* what, const uint8_t* got, const uint8_t* want, size_t length )
{
  if ( memcmp( got, want, length ) == 0 ) {
    printf( "ok: %s\n", what );
    return;
  }
  failures++;
  printf( "FAILED: %s\n  got: ", what );
  for ( size_t i = 0; i < length; i++ ) {
    printf( "%02x", got[i] );
  }
  printf( "\n  want: " );
  for ( size_t i = 0; i < length; i++ ) {
    printf( "%02x", want[i] );
  }
  printf( "\n" );
}

int main( void )
{
  /* FIPS-197 C.1 */
  const uint8_t key[16] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                            0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f };
  const uint8_t plaintext[16] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                  0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
  const uint8_t ciphertext[16] = { 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
                                   0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a };

  struct aes128_ctx ctx;
  uint8_t buffer[32];

  nettle_aes128_set_encrypt_key( &ctx, key );
  nettle_aes128_encrypt( &ctx, 16, buffer, plaintext );
  check( "encrypt one block", buffer, ciphertext, 16 );

  nettle_aes128_set_decrypt_key( &ctx, key );
  nettle_aes128_decrypt( &ctx, 16, buffer, ciphertext );
  check( "decrypt one block", buffer, plaintext, 16 );

  /* Two blocks in one call, as OCB does. */
  uint8_t two_blocks[32];
  memcpy( two_blocks, plaintext, 16 );
  memcpy( two_blocks + 16, plaintext, 16 );
  nettle_aes128_encrypt( &ctx, 32, two_blocks, two_blocks );
  check( "encrypt two blocks in place", two_blocks, ciphertext, 16 );
  check( "encrypt two blocks in place (second)", two_blocks + 16, ciphertext, 16 );

  nettle_aes128_decrypt( &ctx, 32, two_blocks, two_blocks );
  check( "decrypt two blocks in place", two_blocks, plaintext, 16 );
  check( "decrypt two blocks in place (second)", two_blocks + 16, plaintext, 16 );

  /* Every byte value survives a round trip, which catches table mistakes that
     the single vector would miss. */
  uint8_t all[256];
  for ( int i = 0; i < 256; i++ ) {
    all[i] = static_cast<uint8_t>( i );
  }
  uint8_t round_trip[256];
  nettle_aes128_encrypt( &ctx, 256, round_trip, all );
  nettle_aes128_decrypt( &ctx, 256, round_trip, round_trip );
  check( "round trip of all byte values", round_trip, all, 256 );

  if ( failures != 0 ) {
    printf( "%d test(s) failed\n", failures );
    return 1;
  }
  printf( "all AES tests passed\n" );
  return 0;
}
