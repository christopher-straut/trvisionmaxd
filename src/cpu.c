/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* cpu.c: refuse to start on a processor the program wasn't built for.
 *
 * The Makefile builds for x86-64-v3 (AVX2). On an older processor the
 * program would die at some point with "Illegal instruction", which tells
 * the user nothing. This check runs before main and says what is wrong.
 */
#if defined(__x86_64__) && defined(__AVX2__)

#include <unistd.h>

/* The target attribute compiles this function for any amd64 processor, so
 * the check itself can run on the old ones. */
__attribute__((constructor, target("arch=x86-64")))
static void check_processor(void)
{
    static const char msg[] =
        "trvisionmaxd: this processor has no AVX2, which this build needs.\n"
        "Build the program from source with: make ARCH_FLAGS=\n";
    __builtin_cpu_init();
    if (__builtin_cpu_supports("x86-64-v3"))
        return;
    if (write(STDERR_FILENO, msg, sizeof msg - 1) < 0) {
        /* Nowhere to say it. The exit code still tells. */
    }
    _exit(1);
}

#else
typedef int trvm_cpu_c_is_empty;   /* ISO C wants something in the file */
#endif
