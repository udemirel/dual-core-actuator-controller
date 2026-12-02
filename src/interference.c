/*
 * Experiment 2 - Multicore Interference (cf. CAST-32A / AMC 20-193)
 *
 * Core 0 ("victim") runs a fixed memory workload and measures it in CPU cycles
 * with the Cortex-M33 DWT cycle counter. Core 1 ("aggressor") generates traffic
 * on a chosen shared resource. The slowdown vs. the idle baseline is the
 * interference caused through that resource (= an "interference channel").
 *
 * Part A (S0-S5): victim and aggressor code both live in striped SRAM0-7
 *                 (or flash) -> shows which channels exist.
 * Part B (S6-S10): MITIGATION - victim code + data + stack in SRAM9 (SCRATCH_Y),
 *                 aggressor code in SRAM8 (SCRATCH_X) -> do the channels close?
 *
 * Memory map used (RP2350):
 *   SRAM0-7  0x20000000  main RAM, word-striped across 8 banks
 *   SRAM8    0x20080000  SCRATCH_X, 4 KB, own bank (core 1 stack lives here)
 *   SRAM9    0x20081000  SCRATCH_Y, 4 KB, own bank (core 0 stack lives here)
 *   XIP      0x10000000  flash via a 16 KB cache SHARED by both cores
 */
#include <stdio.h>
#include <stdint.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/sync.h"
#include "hardware/clocks.h"
#include "hardware/structs/sio.h"
#include "hardware/structs/m33.h"
#include "hardware/regs/m33.h"

#define VICTIM_WORDS        128U                  /* 512 B working set          */
#define VICTIM_PASSES       16U                   /* 2048 RMW per sample        */
#define SAMPLES             200U
#define WARMUP_SAMPLES      8U
#define AGGR_WORDS          128U
#define FLASH_THRASH_WORDS  ((64U * 1024U) / 4U)  /* 64 KB  >  16 KB XIP cache  */

#define CMD_STOP            0xFFFFFFFFU
#define CMD_ACK             0xAC0AC0ACU

/* Place a function's code in a given SRAM bank (copied there at boot by crt0) */
#define IN_SCRATCH_X(name)  __attribute__((noinline, section(".scratch_x." #name))) name
#define IN_SCRATCH_Y(name)  __attribute__((noinline, section(".scratch_y." #name))) name

/* ---------------- Buffers, placed in specific SRAM banks ---------------- */
static uint32_t __scratch_y("victim") victim_buf[VICTIM_WORDS];   /* SRAM9 */
static uint32_t __scratch_y("aggr")   aggr_same_bank[AGGR_WORDS]; /* SRAM9 */
static uint32_t __scratch_x("aggr")   aggr_other_bank[AGGR_WORDS];/* SRAM8 */
static uint32_t                       aggr_striped[AGGR_WORDS];   /* SRAM0-7 */

/* 64 KB table in flash (.rodata) - larger than the 16 KB XIP cache */
static const uint32_t flash_table[FLASH_THRASH_WORDS] = { 1U };

/* ------------------------------ Victim ---------------------------------- */
/* The SAME workload in three code locations. The cycle counter is read inside
 * the function, so every timed instruction is fetched from that location. */
#define VICTIM_TIMED_BODY()                                            \
    do {                                                               \
        volatile uint32_t *p = victim_buf;                             \
        uint32_t t0 = m33_hw->dwt_cyccnt;                              \
        for (uint32_t pass = 0; pass < VICTIM_PASSES; pass++) {        \
            for (uint32_t i = 0; i < VICTIM_WORDS; i++) {              \
                p[i] = p[i] + pass + i;                                \
            }                                                          \
        }                                                              \
        return m33_hw->dwt_cyccnt - t0;                                \
    } while (0)

static uint32_t __not_in_flash_func(victim_striped)(void)   { VICTIM_TIMED_BODY(); } /* SRAM0-7 */
static uint32_t __attribute__((noinline)) victim_flash(void) { VICTIM_TIMED_BODY(); } /* XIP     */
static uint32_t IN_SCRATCH_Y(victim_scratch_y)(void)         { VICTIM_TIMED_BODY(); } /* SRAM9   */

typedef enum { V_STRIPED = 0, V_FLASH, V_SCRATCH_Y, V_COUNT } victim_loc_t;
static uint32_t (*const victim_fn[V_COUNT])(void) = { victim_striped, victim_flash, victim_scratch_y };

/* ----------------------------- Aggressor -------------------------------- */
/* Aggressors stop when core 0 puts anything into the FIFO. The FIFO status is
 * read directly from SIO, so the loop makes no calls into flash. */
static inline bool stop_requested(void) {
    return (sio_hw->fifo_st & SIO_FIFO_ST_VLD_BITS) != 0U;
}

#define AGGR_WRITE_BODY(buf)                                                   \
    do {                                                                       \
        volatile uint32_t *b = (buf);                                          \
        uint32_t v = 0U;                                                       \
        while (!stop_requested()) {                                            \
            for (uint32_t i = 0; i < AGGR_WORDS; i += 4U) {                    \
                b[i + 0U] = v; b[i + 1U] = v; b[i + 2U] = v; b[i + 3U] = v;    \
            }                                                                  \
            v++;                                                               \
        }                                                                      \
    } while (0)

#define AGGR_READ_FLASH_BODY()                                                 \
    do {                                                                       \
        const volatile uint32_t *t = flash_table;                              \
        uint32_t sum = 0U;                                                     \
        while (!stop_requested()) {                                            \
            for (uint32_t i = 0; i < FLASH_THRASH_WORDS; i += 8U) {            \
                sum += t[i];                                                   \
            }                                                                  \
        }                                                                      \
        return sum;                                                            \
    } while (0)

/* Aggressor code in striped SRAM0-7 (Part A) */
static void     __not_in_flash_func(aggr_write_striped)(volatile uint32_t *buf) { AGGR_WRITE_BODY(buf); }
static uint32_t __not_in_flash_func(aggr_flash_striped)(void)                   { AGGR_READ_FLASH_BODY(); }
/* Aggressor code in SRAM8 / SCRATCH_X (Part B) */
static void     IN_SCRATCH_X(aggr_write_scratch_x)(volatile uint32_t *buf)       { AGGR_WRITE_BODY(buf); }
static uint32_t IN_SCRATCH_X(aggr_flash_scratch_x)(void)                         { AGGR_READ_FLASH_BODY(); }

typedef enum {
    AGGR_NONE = 0,
    AGGR_WRITE_SRAM9,       /* same bank as victim data           */
    AGGR_WRITE_SRAM8,       /* different bank                     */
    AGGR_WRITE_STRIPED,     /* main RAM SRAM0-7                   */
    AGGR_READ_FLASH,        /* thrash the shared XIP cache        */
} aggressor_t;

typedef enum { A_CODE_STRIPED = 0, A_CODE_SCRATCH_X = 1 } aggr_code_t;

/* FIFO command = aggressor type | (code location << 8) */
#define MAKE_CMD(aggr, code)  ((uint32_t)(aggr) | ((uint32_t)(code) << 8))

static volatile uint32_t g_sink; /* keeps the flash reads from being optimised out */

static void run_aggressor(aggressor_t aggr, aggr_code_t code) {
    const bool x = (code == A_CODE_SCRATCH_X);
    switch (aggr) {
    case AGGR_WRITE_SRAM9:   x ? aggr_write_scratch_x(aggr_same_bank)  : aggr_write_striped(aggr_same_bank);  break;
    case AGGR_WRITE_SRAM8:   x ? aggr_write_scratch_x(aggr_other_bank) : aggr_write_striped(aggr_other_bank); break;
    case AGGR_WRITE_STRIPED: x ? aggr_write_scratch_x(aggr_striped)    : aggr_write_striped(aggr_striped);    break;
    case AGGR_READ_FLASH:    g_sink = x ? aggr_flash_scratch_x() : aggr_flash_striped();                      break;
    default:                 break;
    }
}

static void core1_main(void) {
    while (true) {
        uint32_t cmd = multicore_fifo_pop_blocking();
        run_aggressor((aggressor_t)(cmd & 0xFFU), (aggr_code_t)(cmd >> 8));
        (void)multicore_fifo_pop_blocking();      /* consume CMD_STOP */
        multicore_fifo_push_blocking(CMD_ACK);
    }
}

/* ----------------------------- Scenarios -------------------------------- */
typedef struct {
    const char   *name;
    aggressor_t   aggr;
    aggr_code_t   aggr_code;
    victim_loc_t  victim;
} scenario_t;

static const scenario_t scenarios[] = {
    /* Part A - where are the channels? (all code in shared striped RAM / flash) */
    { "S0  baseline       victim SRAM0-7, core1 idle          ", AGGR_NONE,          A_CODE_STRIPED,   V_STRIPED   },
    { "S1  core1 writes SRAM9 (victim data bank)              ", AGGR_WRITE_SRAM9,   A_CODE_STRIPED,   V_STRIPED   },
    { "S2  core1 writes SRAM8 (other bank)                    ", AGGR_WRITE_SRAM8,   A_CODE_STRIPED,   V_STRIPED   },
    { "S3  core1 writes SRAM0-7 (victim code banks)           ", AGGR_WRITE_STRIPED, A_CODE_STRIPED,   V_STRIPED   },
    { "S4  baseline       victim FLASH, core1 idle            ", AGGR_NONE,          A_CODE_STRIPED,   V_FLASH     },
    { "S5  core1 reads 64 KB flash (XIP cache thrash)         ", AGGR_READ_FLASH,    A_CODE_STRIPED,   V_FLASH     },
    /* Part B - mitigation: victim code+data+stack in SRAM9, aggressor code in SRAM8 */
    { "S6  baseline       victim SRAM9, core1 idle            ", AGGR_NONE,          A_CODE_SCRATCH_X, V_SCRATCH_Y },
    { "S7  core1 writes SRAM9 (SAME bank as victim)           ", AGGR_WRITE_SRAM9,   A_CODE_SCRATCH_X, V_SCRATCH_Y },
    { "S8  core1 writes SRAM8 (other bank)                    ", AGGR_WRITE_SRAM8,   A_CODE_SCRATCH_X, V_SCRATCH_Y },
    { "S9  core1 writes SRAM0-7                               ", AGGR_WRITE_STRIPED, A_CODE_SCRATCH_X, V_SCRATCH_Y },
    { "S10 core1 reads 64 KB flash (XIP cache thrash)         ", AGGR_READ_FLASH,    A_CODE_SCRATCH_X, V_SCRATCH_Y },
};
#define NUM_SCENARIOS (sizeof(scenarios) / sizeof(scenarios[0]))

/* ---------------------------- Measurement ------------------------------- */
static void dwt_init(void) {
    m33_hw->demcr      |= M33_DEMCR_TRCENA_BITS;     /* enable DWT/ITM block */
    m33_hw->dwt_cyccnt  = 0U;
    m33_hw->dwt_ctrl   |= M33_DWT_CTRL_CYCCNTENA_BITS;
}

typedef struct { uint32_t min, max, mean; } stats_t;

static stats_t measure(victim_loc_t loc) {
    stats_t  s   = { UINT32_MAX, 0U, 0U };
    uint64_t sum = 0U;

    for (uint32_t n = 0; n < (SAMPLES + WARMUP_SAMPLES); n++) {
        uint32_t irq    = save_and_disable_interrupts();   /* no USB ISR noise */
        uint32_t cycles = victim_fn[loc]();
        restore_interrupts(irq);

        if (n < WARMUP_SAMPLES) {
            continue;                                      /* warm caches first */
        }
        if (cycles < s.min) { s.min = cycles; }
        if (cycles > s.max) { s.max = cycles; }
        sum += cycles;
    }
    s.mean = (uint32_t)(sum / SAMPLES);
    return s;
}

int main(void) {
    stdio_init_all();
    while (!stdio_usb_connected()) {
        sleep_ms(50);
    }

    dwt_init();
    multicore_launch_core1(core1_main);

    printf("\n=== Multicore interference | %lu samples x %lu RMW | clk %lu MHz ===\n",
           (unsigned long)SAMPLES, (unsigned long)(VICTIM_PASSES * VICTIM_WORDS),
           (unsigned long)(clock_get_hz(clk_sys) / 1000000U));
    printf("data : victim_buf %p | SRAM9 %p | SRAM8 %p | striped %p | flash %p\n",
           (void *)victim_buf, (void *)aggr_same_bank, (void *)aggr_other_bank,
           (void *)aggr_striped, (const void *)flash_table);
    printf("code : victim striped %p | flash %p | scratch_y %p\n",
           (void *)victim_striped, (void *)victim_flash, (void *)victim_scratch_y);
    printf("       aggr   striped %p | scratch_x %p\n\n",
           (void *)aggr_write_striped, (void *)aggr_write_scratch_x);
    printf("%-56s %8s %8s %8s %9s\n", "scenario", "min", "mean", "max", "slowdown");

    uint32_t baseline_mean[V_COUNT] = { 0U };

    for (uint32_t k = 0; k < NUM_SCENARIOS; k++) {
        const scenario_t *sc = &scenarios[k];

        if (k == 6U) {
            printf("--- Part B: mitigation (victim isolated in SRAM9, aggressor code in SRAM8) ---\n");
        }

        if (sc->aggr != AGGR_NONE) {
            multicore_fifo_push_blocking(MAKE_CMD(sc->aggr, sc->aggr_code));
            busy_wait_us(100);                     /* let the aggressor ramp up */
        }

        stats_t s = measure(sc->victim);

        if (sc->aggr != AGGR_NONE) {
            multicore_fifo_push_blocking(CMD_STOP);
            (void)multicore_fifo_pop_blocking();   /* wait for CMD_ACK */
        } else {
            baseline_mean[sc->victim] = s.mean;
        }

        uint32_t base     = baseline_mean[sc->victim];
        uint32_t pct_x100 = (base != 0U) ? (uint32_t)(((uint64_t)s.mean * 100U) / base) : 0U;
        printf("%-56s %8lu %8lu %8lu  %3lu.%02lux\n", sc->name,
               (unsigned long)s.min, (unsigned long)s.mean, (unsigned long)s.max,
               (unsigned long)(pct_x100 / 100U), (unsigned long)(pct_x100 % 100U));
    }

    printf("=== done (values in CPU cycles) ===\n");
    while (true) {
        tight_loop_contents();
    }
}
