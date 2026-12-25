#ifdef LZ4T_BENCH

/**
 * SummerCart64 remote reload, lets 'sc64deployer upload --reboot' replace a running benchmark.
 * PC sends Halt, uploads the ROM and sends Reboot, each message has to be echoed back.
 * Protocol: https://github.com/Polprzewodnikowy/SummerCart64/blob/main/docs/01_memory_map.md
 * Reboot sequence follows the SC64 bootloader (sw/bootloader/src/boot.c and reboot.S).
 */

#include <ultra64.h>
#include <PR/os_internal.h>

#include "sm64.h"
#include "lz4t_bench.h"

#define SC64_SCR        0x1FFF0000
#define SC64_IDENTIFIER 0x1FFF000C
#define SC64_KEY        0x1FFF0010
#define SC64_IRQ        0x1FFF0014
#define SC64_AUX        0x1FFF0018

#define SC64_SCR_AUX_IRQ_PENDING (1 << 23)
#define SC64_IRQ_AUX_CLEAR       (1 << 28)
#define SC64_V2_IDENTIFIER       0x53437632 // SCv2
#define SC64_KEY_RESET           0x00000000
#define SC64_KEY_UNLOCK_1        0x5F554E4C
#define SC64_KEY_UNLOCK_2        0x4F434B5F

#define AUX_HALT   0xFF000001
#define AUX_REBOOT 0xFF000002

#define ROM_BASE   0x10000000
#define IPL3_START 0x40
#define IPL3_END   0x1000

static void pi_wait(void) {
    while (IO_READ(PI_STATUS_REG) & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY)) { }
}

static u32 pi_read(u32 addr) {
    pi_wait();
    return IO_READ(addr);
}

static void pi_write(u32 addr, u32 data) {
    pi_wait();
    IO_WRITE(addr, data);
    pi_wait();
}

u32 bench_rom_checksum(void) {
    return pi_read(ROM_BASE + 0x10);
}

// Runs from IMEM because RDRAM is not usable after RI is reset.
// s3-s7 and the registers below are what IPL2 passes to IPL3.
extern u32 sc64RebootStub[];
extern u32 sc64RebootStubEnd[];
__asm__(
    ".pushsection .text\n"
    ".set push\n"
    ".set noreorder\n"
    ".set noat\n"
    ".balign 4\n"
    "sc64RebootStub:\n"
    "    lui   $t0, 0xA470\n"
    "    sw    $zero, 0x10($t0)\n" // RI_REFRESH
    "    sw    $zero, 0x0C($t0)\n" // RI_SELECT, IPL3 will do full RDRAM init
    "    lui   $sp, 0xA400\n"
    "    ori   $sp, $sp, 0x1FF0\n"
    "    lui   $ra, 0xA400\n"
    "    ori   $ra, $ra, 0x1550\n"
    "    lui   $t3, 0xA400\n"
    "    ori   $t3, $t3, 0x0040\n"
    "    jr    $t3\n"
    "     nop\n"
    "sc64RebootStubEnd:\n"
    ".set pop\n"
    ".popsection\n"
);

static void NORETURN reboot(void) {
    u32 tvType = osTvType;

    __osDisableInt();
    // CU1 | CU0 | FR, interrupts are disabled
    __osSetSR(0x34000000);

    while (!(IO_READ(SP_STATUS_REG) & SP_STATUS_HALT)) { }
    while (IO_READ(SP_DMA_BUSY_REG)) { }
    IO_WRITE(SP_PC_REG, 0);

    pi_wait();
    IO_WRITE(PI_STATUS_REG, PI_STATUS_CLR_INTR | PI_STATUS_RESET);
    IO_WRITE(VI_INTR_REG, 0x3FF);
    IO_WRITE(VI_H_START_REG, 0);
    IO_WRITE(VI_CURRENT_REG, 0);
    IO_WRITE(AI_DRAM_ADDR_REG, 0);
    IO_WRITE(AI_LEN_REG, 0);

    for (u32 i = 0; i < (u32) (sc64RebootStubEnd - sc64RebootStub); i++) {
        IO_WRITE(SP_IMEM_START + i * 4, sc64RebootStub[i]);
    }
    for (u32 i = IPL3_START; i < IPL3_END; i += 4) {
        IO_WRITE(SP_DMEM_START + i, pi_read(ROM_BASE + i));
    }

    register u32 romType   __asm__("s3") = 0;
    register u32 tv        __asm__("s4") = tvType;
    register u32 resetType __asm__("s5") = 0;
    register u32 cicSeed   __asm__("s6") = 0x3F; // 6102, both for the game and for the SC64 bootloader
    register u32 version   __asm__("s7") = (tvType == OS_TV_PAL) ? 6 : (tvType == OS_TV_NTSC) ? 1 : 4;
    __asm__ volatile(
        "jr %0\n"
        :: "r" (0xA4001000), "r" (romType), "r" (tv), "r" (resetType), "r" (cicSeed), "r" (version)
    );
    __builtin_unreachable();
}

/**
 * Checks for a request from the PC. Must not be called while something is being timed.
 * Never returns if a new ROM is going to be uploaded. Does nothing on other flashcarts and emulators.
 */
void bench_poll_reload(void) {
    s32 isHalted = FALSE;

    do {
        // State reset during the upload locks the registers, so unlock every time
        pi_write(SC64_KEY, SC64_KEY_RESET);
        pi_write(SC64_KEY, SC64_KEY_UNLOCK_1);
        pi_write(SC64_KEY, SC64_KEY_UNLOCK_2);
        if (pi_read(SC64_IDENTIFIER) != SC64_V2_IDENTIFIER) continue;
        if (!(pi_read(SC64_SCR) & SC64_SCR_AUX_IRQ_PENDING)) continue;

        pi_write(SC64_IRQ, SC64_IRQ_AUX_CLEAR);
        u32 message = pi_read(SC64_AUX);
        pi_write(SC64_AUX, message);

        if (message == AUX_HALT) isHalted = TRUE;
        if (message == AUX_REBOOT) reboot();
    } while (isHalted);
}

#endif
