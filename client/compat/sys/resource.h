/*
 * Minimal <sys/resource.h> for the WebAssembly build.
 *
 * wasi-libc's own header only compiles with the process-clock emulation
 * library, and mosh's crypto.cc uses exactly two things from it: getrlimit()
 * and setrlimit(), to keep a core dump from being written. There is nothing to
 * dump inside an iOS app container, so the port declares the interface and
 * implements it as a no-op in client/src/platform_wasm.cc.
 *
 * This header is found before the sysroot's because the build passes
 * -Iclient/compat first.
 */

#ifndef MOSH_ASHELL_SYS_RESOURCE_H
#define MOSH_ASHELL_SYS_RESOURCE_H

typedef unsigned long long rlim_t;

struct rlimit {
  rlim_t rlim_cur;
  rlim_t rlim_max;
};

#define RLIMIT_CORE 4

#ifdef __cplusplus
extern "C" {
#endif

int getrlimit( int resource, struct rlimit* rlp );
int setrlimit( int resource, const struct rlimit* rlp );

#ifdef __cplusplus
}
#endif

#endif /* MOSH_ASHELL_SYS_RESOURCE_H */
