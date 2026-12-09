/*
 * Force-included into every C file of the malisx2 build (shell/h700/nextui-aarch64.ini): what glibc gained after
 * 2.28, the tg5040 sysroot's, that malisx2 and Mesa call. The H700's own glibc (2.35) is not linked against, so
 * these go to the kernel directly. No system header is included here (Mesa's C11 shim declares struct timespec
 * itself when a file has not seen it yet).
 */
#pragma once
#include <features.h>
#include <asm/unistd.h>
#if !defined(__cplusplus) && !__GLIBC_PREREQ(2, 30)
long syscall(long number, ...);
static inline int gettid(void)
{
   return (int)syscall(__NR_gettid);
}
#endif
