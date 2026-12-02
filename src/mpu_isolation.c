/*
 * Experiment 3 - Enforcing spatial partitioning with the Cortex-M33 MPU
 *
 * Experiment 2 showed that isolating core 0's code, data and stack in SRAM9
 * removes interference - but only as long as core 1 never touches SRAM9.
 * Here that rule is ENFORCED in hardware:
 *
 *   Phase 1 (MPU off): core 1 performs a "stray pointer" write into SRAM9
 *                      -> core 0's data is silently corrupted.
 *   Phase 2 (MPU on) : core 1's MPU uses an ALLOWLIST (PRIVDEFENA = 0) that
 *                      does not include SRAM9. The same write -> MemManage
 *                      fault on core 1, core 0's data stays intact. A read
 *                      is blocked as well.
 *
 * Each core has its own MPU (it lives in the core-private PPB), so core 1's
 * restrictions do not affect core 0.
 */
#include <stdio.h>
#include <stdint.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/sync.h"
#include "hardware/exception.h"
#include "hardware/structs/m33.h"
#include "hardware/regs/m33.h"

#define VICTIM_WORDS   32U
#define CORE1_WORDS    32U
#define ROGUE_INDEX    5U
#define CANARY(i)      (0xC0DE0000U | (uint32_t)(i))

/* ---------------------------- Memory layout ----------------------------- */
static uint32_t __scratch_y("victim") victim_buf[VICTIM_WORDS]; /* SRAM9: core 0 only */
static uint32_t __scratch_x("core1")  core1_buf[CORE1_WORDS];   /* SRAM8: core 1 data */

/* Fault report written by core 1's handler, read by core 0 (striped SRAM). */
typedef struct {
    volatile uint32_t count;
    volatile uint32_t cfsr;
    volatile uint32_t mmfar;
    volatile uint32_t pc;
} fault_report_t;
static fault_report_t g_fault;

/* ------------------------- Core 0 <-> Core 1 ---------------------------- */
enum {
    CMD_LEGIT_WRITE = 1, /* write own SRAM8 buffer                     */
    CMD_ROGUE_WRITE,     /* "stray pointer": write into SRAM9           */
    CMD_ROGUE_READ,      /* read from SRAM9                             */
    CMD_ENABLE_MPU,      /* configure and enable core 1's MPU           */
};
#define ACK_OK     0xA0A0A0A0U
#define ACK_FAULT  0xFA17FA17U

/* ----------------------------- MPU (ARMv8-M) ---------------------------- */
/* RBAR: [31:5] base | [4:3] SH | [2:1] AP | [0] XN
 * RLAR: [31:5] limit (inclusive, 32-byte granule) | [3:1] AttrIndx | [0] EN */
#define AP_RW_PRIV      0U   /* read/write, privileged only */
#define AP_RO_PRIV      2U   /* read-only,  privileged only */
#define XN              1U   /* execute never               */
#define ATTR_NORMAL     0U   /* MAIR attr index 0           */
#define ATTR_DEVICE     1U   /* MAIR attr index 1           */
#define MAIR0_VALUE     ((0x44U << 0) | (0x04U << 8)) /* Attr0: Normal non-cacheable, Attr1: Device-nGnRE */

typedef struct {
    const char *name;
    uint32_t base, limit;
    uint32_t ap, xn, attr;
} mpu_region_t;

/* Allowlist for core 1. Anything NOT listed here faults (PRIVDEFENA = 0).
 * SRAM9 (0x20081000-0x20081FFF) is deliberately absent. PPB (0xE0000000+)
 * is always accessible and not governed by the MPU. */
static const mpu_region_t core1_regions[] = {
    { "Boot ROM        ", 0x00000000U, 0x00007FFFU, AP_RO_PRIV, 0U, ATTR_NORMAL },
    { "Flash (XIP)     ", 0x10000000U, 0x1FFFFFFFU, AP_RO_PRIV, 0U, ATTR_NORMAL },
    { "SRAM0-8         ", 0x20000000U, 0x20080FFFU, AP_RW_PRIV, 0U, ATTR_NORMAL },
    { "Peripherals     ", 0x40000000U, 0x5FFFFFFFU, AP_RW_PRIV, XN, ATTR_DEVICE },
    { "SIO             ", 0xD0000000U, 0xDFFFFFFFU, AP_RW_PRIV, XN, ATTR_DEVICE },
};
#define NUM_REGIONS (sizeof(core1_regions) / sizeof(core1_regions[0]))

static void mpu_enable_allowlist(void) {
    __dmb();
    m33_hw->mpu_ctrl    = 0U;                      /* disable while programming */
    m33_hw->mpu_mair[0] = MAIR0_VALUE;

    for (uint32_t r = 0; r < NUM_REGIONS; r++) {
        const mpu_region_t *g = &core1_regions[r];
        m33_hw->mpu_rnr  = r;
        m33_hw->mpu_rbar = (g->base & ~0x1FU) | (g->ap << 1) | g->xn;
        m33_hw->mpu_rlar = (g->limit & ~0x1FU) | (g->attr << 1) | 1U;
    }

    m33_hw->shcsr   |= M33_SHCSR_MEMFAULTENA_BITS; /* MemManage instead of HardFault */
    m33_hw->mpu_ctrl = M33_MPU_CTRL_ENABLE_BITS;   /* PRIVDEFENA = 0 -> allowlist   */
    __dsb();
    __isb();
}

/* --------------------------- MemManage handler -------------------------- */
/* Records the fault and skips the faulting instruction so the demo can go on.
 * A real system would instead isolate or restart the faulty partition and
 * report the event to a health monitor. */
void __attribute__((used)) memmanage_c(uint32_t *frame) {
    uint32_t cfsr = m33_hw->cfsr;

    g_fault.cfsr  = cfsr;
    g_fault.mmfar = m33_hw->mmfar;
    g_fault.pc    = frame[6];                      /* stacked PC */
    g_fault.count = g_fault.count + 1U;

    m33_hw->cfsr = cfsr & 0xFFU;                   /* clear MMFSR (write-1-to-clear) */

    /* Thumb: first halfword 0b11101/0b11110/0b11111 xxx -> 32-bit instruction */
    uint16_t hw = *(const uint16_t *)frame[6];
    frame[6] += ((hw & 0xF800U) >= 0xE800U) ? 4U : 2U;
    __dsb();
}

static void __attribute__((naked)) memmanage_entry(void) {
    __asm volatile(
        "tst   lr, #4      \n"   /* which stack was in use? */
        "ite   eq          \n"
        "mrseq r0, msp     \n"
        "mrsne r0, psp     \n"
        "b     memmanage_c \n");
}

/* -------------------------------- Core 1 -------------------------------- */
static void __attribute__((noinline)) core1_legit_write(void) {
    volatile uint32_t *p = core1_buf;
    for (uint32_t i = 0; i < CORE1_WORDS; i++) {
        p[i] = 0x11110000U | i;
    }
}

/* Simulates a software defect: a pointer that ends up pointing into SRAM9. */
static void __attribute__((noinline)) core1_rogue_write(volatile uint32_t *stray) {
    *stray = 0xDEADBEEFU;
}

static uint32_t __attribute__((noinline)) core1_rogue_read(const volatile uint32_t *stray) {
    return *stray;
}

static volatile uint32_t g_core1_sink;

static void core1_main(void) {
    while (true) {
        uint32_t cmd    = multicore_fifo_pop_blocking();
        uint32_t before = g_fault.count;
        __dmb();

        switch (cmd) {
        case CMD_LEGIT_WRITE: core1_legit_write();                                    break;
        case CMD_ROGUE_WRITE: core1_rogue_write(&victim_buf[ROGUE_INDEX]);            break;
        case CMD_ROGUE_READ:  g_core1_sink = core1_rogue_read(&victim_buf[0]);         break;
        case CMD_ENABLE_MPU:  mpu_enable_allowlist();                                 break;
        default:                                                                      break;
        }

        __dmb();
        multicore_fifo_push_blocking((g_fault.count != before) ? ACK_FAULT : ACK_OK);
    }
}

/* -------------------------------- Core 0 -------------------------------- */
static void fill_canary(void) {
    for (uint32_t i = 0; i < VICTIM_WORDS; i++) {
        victim_buf[i] = CANARY(i);
    }
    __dmb();
}

/* Returns the number of corrupted words and reports the first one. */
static uint32_t check_canary(void) {
    uint32_t bad = 0U;
    __dmb();
    for (uint32_t i = 0; i < VICTIM_WORDS; i++) {
        if (victim_buf[i] != CANARY(i)) {
            if (bad == 0U) {
                printf("      victim_buf[%lu] @ %p = 0x%08lX (expected 0x%08lX)\n",
                       (unsigned long)i, (void *)&victim_buf[i],
                       (unsigned long)victim_buf[i], (unsigned long)CANARY(i));
            }
            bad++;
        }
    }
    return bad;
}

static uint32_t send(uint32_t cmd) {
    multicore_fifo_push_blocking(cmd);
    return multicore_fifo_pop_blocking();
}

static void print_fault(void) {
    uint32_t c = g_fault.cfsr;
    printf("      MemManage on core 1: CFSR=0x%08lX [%s%s%s] MMFAR=0x%08lX PC=0x%08lX\n",
           (unsigned long)c,
           (c & 0x02U) ? "DACCVIOL " : "",            /* data access violation      */
           (c & 0x01U) ? "IACCVIOL " : "",            /* instruction access viol.   */
           (c & 0x80U) ? "MMARVALID" : "",            /* MMFAR holds the address    */
           (unsigned long)g_fault.mmfar, (unsigned long)g_fault.pc);
}

static void result(const char *what, uint32_t ack, bool expect_fault) {
    bool fault = (ack == ACK_FAULT);
    printf("  %-44s -> %-6s %s\n", what, fault ? "FAULT" : "ok",
           (fault == expect_fault) ? "(as expected)" : "(UNEXPECTED)");
    if (fault) {
        print_fault();
    }
}

int main(void) {
    stdio_init_all();
    while (!stdio_usb_connected()) {
        sleep_ms(50);
    }

    uint32_t dregion = (m33_hw->mpu_type & M33_MPU_TYPE_DREGION_BITS) >> M33_MPU_TYPE_DREGION_LSB;
    printf("\n=== MPU partition enforcement | MPU regions per core: %lu ===\n", (unsigned long)dregion);
    printf("victim_buf (SRAM9, core 0 only) @ %p | core1_buf (SRAM8) @ %p\n",
           (void *)victim_buf, (void *)core1_buf);
    printf("core1_rogue_write() @ %p | core1_rogue_read() @ %p\n\n",
           (void *)core1_rogue_write, (void *)core1_rogue_read);

    /* Vector table is shared by both cores: install the handler once. */
    exception_set_exclusive_handler(MEMMANAGE_EXCEPTION, memmanage_entry);
    multicore_launch_core1(core1_main);

    /* ---------------- Phase 1: no MPU ---------------- */
    printf("--- Phase 1: core 1 MPU OFF ---\n");
    fill_canary();
    result("core 1 writes its own SRAM8 buffer", send(CMD_LEGIT_WRITE), false);
    result("core 1 stray write into SRAM9 (victim_buf[5])", send(CMD_ROGUE_WRITE), false);
    uint32_t bad = check_canary();
    printf("  core 0 data check: %s (%lu word(s) corrupted)\n\n",
           bad ? "CORRUPTED - silent failure!" : "intact", (unsigned long)bad);

    /* ---------------- Phase 2: MPU allowlist ---------------- */
    printf("--- Phase 2: core 1 MPU ON (allowlist, PRIVDEFENA=0) ---\n");
    for (uint32_t r = 0; r < NUM_REGIONS; r++) {
        const mpu_region_t *g = &core1_regions[r];
        printf("  R%lu %s 0x%08lX-0x%08lX %s%s\n", (unsigned long)r, g->name,
               (unsigned long)g->base, (unsigned long)g->limit,
               (g->ap == AP_RO_PRIV) ? "RO" : "RW", g->xn ? " XN" : "");
    }
    printf("  (SRAM9 0x20081000-0x20081FFF not listed -> no access)\n");

    fill_canary();
    result("enable MPU on core 1", send(CMD_ENABLE_MPU), false);
    result("core 1 writes its own SRAM8 buffer", send(CMD_LEGIT_WRITE), false);
    result("core 1 stray write into SRAM9 (victim_buf[5])", send(CMD_ROGUE_WRITE), true);
    result("core 1 read from SRAM9 (victim_buf[0])", send(CMD_ROGUE_READ), true);
    bad = check_canary();
    printf("  core 0 data check: %s (%lu word(s) corrupted)\n",
           bad ? "CORRUPTED" : "intact - partition enforced", (unsigned long)bad);
    printf("  core 0 can still write SRAM9 (its own MPU is off): ");
    victim_buf[0] = CANARY(0);
    printf("ok\n");
    printf("  MemManage faults recorded on core 1: %lu\n", (unsigned long)g_fault.count);

    printf("=== done ===\n");
    while (true) {
        tight_loop_contents();
    }
}
