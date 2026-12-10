/*
 * Stand-in for the autoconf-generated src/include/config.h.
 *
 * Only the macros that the vendored mosh sources consult are defined here; see
 * scripts/vendor-mosh.sh for the list of files that are compiled unchanged.
 */

#ifndef MOSH_ASHELL_CONFIG_H
#define MOSH_ASHELL_CONFIG_H

#define PACKAGE_STRING "mosh 1.4.0"
#define PACKAGE_VERSION "1.4.0"
#define BUILD_VERSION "a-shell"

/*
 * src/crypto/ocb_internal.cc needs an AES backend. We supply a small AES-128
 * implementation behind nettle's API (client/compat/nettle/aes.h).
 */
#define USE_NETTLE_AES 1

/* Compiler builtins used by ocb_internal.cc (clang and gcc both have them). */
#define HAVE_DECL___BUILTIN_BSWAP64 1
#define HAVE_DECL___BUILTIN_CTZ 1

/* src/util/timestamp.cc. mosh insists on gettimeofday() as the timer of last
   resort; wasi-libc provides it. */
#define HAVE_CLOCK_GETTIME 1
#define HAVE_GETTIMEOFDAY 1

/*
 * src/crypto/prng.h: seed from getentropy(), which wasi-libc, glibc, musl and
 * Apple's libc all provide. Without it mosh falls back to /dev/urandom, which
 * does not exist inside an iOS app container.
 */
#define HAVE_GETENTROPY 1

#if defined( __wasm__ )

/*
 * wasi-libc: let mosh use its own endian-independent byte-order helpers and its
 * malloc-based aligned allocator, so we do not depend on libc details.
 */
#define HAVE_STRINGS_H 1

#elif defined( __APPLE__ )

#define HAVE_SYS_ENDIAN_H 1
#define HAVE_DECL_BE64TOH 1
#define HAVE_DECL_BETOH64 0
#define HAVE_POSIX_MEMALIGN 1
#define HAVE_STRINGS_H 1

#else /* Linux and friends */

#define HAVE_ENDIAN_H 1
#define HAVE_DECL_BE64TOH 1
#define HAVE_DECL_BETOH64 0
#define HAVE_POSIX_MEMALIGN 1
#define HAVE_STRINGS_H 1

#endif

#endif /* MOSH_ASHELL_CONFIG_H */
