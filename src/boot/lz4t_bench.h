#pragma once

#include <PR/ultratypes.h>

// Runs the LZ4T benchmark, never returns. Must be called before audio and game threads are created.
void lz4t_bench_start(void);

// SummerCart64 support, see lz4t_bench_sc64.c
void bench_poll_reload(void);
u32 bench_rom_checksum(void);
