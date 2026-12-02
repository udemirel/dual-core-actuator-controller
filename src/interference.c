/*
 * Experiment 2 - Multicore Interference (cf. CAST-32A / AMC 20-193)
 *
 * Core 0 ("victim") runs a fixed memory workload and measures it in CPU cycles
 * with the Cortex-M33 DWT cycle counter. Core 1 ("aggressor") generates traffic
 * on a chosen shared resource. The slowdown vs. the idle baseline is the
 * interference caused through that resource (= an "interference channel").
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

/* ---------------- Buffers, placed in specific SRAM banks ---------------- */
static uint32_t __scratch_y("victim") victim_buf[VICTIM_WORDS];   /* SRAM9 */
static uint32_t __scratch_y("aggr")   aggr_same_bank[AGGR_WORDS]; /* SRAM9 */
static uint32_t __scratch_x("aggr")   aggr_other_bank[AGGR_WORDS];/* SRAM8 */
static uint32_t                       aggr_striped[AGGR_WORDS];   /* SRAM0-7 */

/* 64 KB table in flash (.rodata) - larger than the 16 KB XIP cache */
static const uint32_t flash_table[FLASH_THRASH_WORDS] = { 1U };

typedef enum {
    AGGR_NONE = 0,
    AGGR_WRITE_SAME_BANK,   /* SRAM9: same bank as victim data    */
    AGGR_WRITE_OTHER_BANK,  /* SRAM8: different bank              */
    AGGR_WRITE_STRIPED,     /* SRAM0-7: main RAM                  */
    AGGR_READ_FLASH,        /* thrash the shared XIP cache        */
} aggressor_t;

typedef enum { VICTIM_IN_RAM = 0, VICTIM_IN_FLASH } victim_loc_t;

typedef struct {
    const char  *name;
    aggressor_t  aggr;
    victim_loc_t victim;
} scenario_t;

static const scenario_t scenarios[] = {
    { "S0 baseline        (victim RAM,   core1 idle)        ", AGGR_NONE,             VICTIM_IN_RAM   },
    { "S1 same SRAM bank  (core1 writes SRAM9 = victim)     ", AGGR_WRITE_SAME_BANK,  VICTIM_IN_RAM   },
    { "S2 other SRAM bank (core1 writes SRAM8)              ", AGGR_WRITE_OTHER_BANK, VICTIM_IN_RAM   },
    { "S3 striped SRAM    (core1 writes SRAM0-7)            ", AGGR_WRITE_STRIPED,    VICTIM_IN_RAM   },
    { "S4 baseline        (victim FLASH, core1 idle)        ", AGGR_NONE,             VICTIM_IN_FLASH },
    { "S5 XIP cache thrash(victim FLASH, core1 reads 64 KB) ", AGGR_READ_FLASH,       VICTIM_IN_FLASH },
};
#define NUM_SCENARIOS (sizeof(scenarios) / sizeof(scenarios[0]))

/* ---------------------------- Cycle counter ----------------------------- */
static void dwt_init(void) {
    m33_hw->demcr    |= M33_DEMCR_TRCENA_BITS;     /* enable DWT/ITM block */
    m33_hw->dwt_cyccnt = 0U;
    m33_hw->dwt_ctrl |= M33_DWT_CTRL_CYCCNTENA_BITS;
}

/* ------------------------------ Victim ---------------------------------- */
/* Same workload twice: once executing from SRAM, once from flash (XIP). */
#define VICTIM_BODY()                                                  \
    do {                                                               \
        volatile uint32_t *p = victim_buf;                             \
        for (uint32_t pass = 0; pass < VICTIM_PASSES; pass++) {        \
            for (uint32_t i = 0; i < VICTIM_WORDS; i++) {              \
                p[i] = p[i] + pass + i;                                \
            }                                                          \
        }                                                              \
    } while (0)

static void __not_in_flash_func(victim_ram)(void)            { VICTIM_BODY(); }
static void __attribute__((noinline)) victim_flash(void)     { VICTIM_BODY(); }

/* ----------------------------- Aggressor -------------------------------- */
/* All aggressors run from SRAM so their own instruction fetches do not touch
 * flash. They stop when core 0 puts anything into the FIFO. The FIFO status is
 * read directly from SIO (no flash-resident helper call inside the loop). */
static inline bool stop_requested(void) {
    return (sio_hw->fifo_st & SIO_FIFO_ST_VLD_BITS) != 0U;
}

static void __not_in_flash_func(aggr_write)(volatile uint32_t *buf) {
    uint32_t v = 0U;
    while (!stop_requested()) {
        for (uint32_t i = 0; i < AGGR_WORDS; i += 4U) {
            buf[i + 0U] = v; buf[i + 1U] = v; buf[i + 2U] = v; buf[i + 3U] = v;
        }
        v++;
    }
}

static uint32_t __not_in_flash_func(aggr_read_flash)(void) {
    const volatile uint32_t *t = flash_table;
    uint32_t sum = 0U;
    while (!stop_requested()) {
        /* 8-word stride: touch a new cache line on (nearly) every read */
        for (uint32_t i = 0; i < FLASH_THRASH_WORDS; i += 8U) {
            sum += t[i];
        }
    }
    return sum;
}

static volatile uint32_t g_sink; /* keeps the flash reads from being optimised out */

static void core1_main(void) {
    while (true) {
        aggressor_t cmd = (aggressor_t)multicore_fifo_pop_blocking();
        switch (cmd) {
        case AGGR_WRITE_SAME_BANK:  aggr_write(aggr_same_bank);  break;
        case AGGR_WRITE_OTHER_BANK: aggr_write(aggr_other_bank); break;
        case AGGR_WRITE_STRIPED:    aggr_write(aggr_striped);    break;
        case AGGR_READ_FLASH:       g_sink = aggr_read_flash();  break;
        default:                    break;
        }
        (void)multicore_fifo_pop_blocking();      /* consume CMD_STOP */
        multicore_fifo_push_blocking(CMD_ACK);
    }
}

/* ----------------------------- Measurement ------------------------------ */
typedef struct { uint32_t min, max, mean; } stats_t;

static stats_t measure(victim_loc_t loc) {
    void (*fn)(void) = (loc == VICTIM_IN_RAM) ? victim_ram : victim_flash;
    stats_t s = { UINT32_MAX, 0U, 0U };
    uint64_t sum = 0U;

    for (uint32_t n = 0; n < (SAMPLES + WARMUP_SAMPLES); n++) {
        uint32_t irq = save_and_disable_interrupts();   /* no USB ISR noise */
        uint32_t t0 = m33_hw->dwt_cyccnt;
        fn();
        uint32_t cycles = m33_hw->dwt_cyccnt - t0;
        restore_interrupts(irq);

        if (n < WARMUP_SAMPLES) {
            continue;                                   /* warm caches first */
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
    printf("victim_buf @ %p | same @ %p | other @ %p | striped @ %p | flash @ %p\n",
           (void *)victim_buf, (void *)aggr_same_bank, (void *)aggr_other_bank,
           (void *)aggr_striped, (const void *)flash_table);
    printf("victim_ram() @ %p | victim_flash() @ %p\n\n",
           (void *)victim_ram, (void *)victim_flash);
    printf("%-55s %8s %8s %8s %9s\n", "scenario", "min", "mean", "max", "slowdown");

    uint32_t baseline_mean[2] = { 0U, 0U };

    for (uint32_t k = 0; k < NUM_SCENARIOS; k++) {
        const scenario_t *sc = &scenarios[k];

        if (sc->aggr != AGGR_NONE) {
            multicore_fifo_push_blocking((uint32_t)sc->aggr);
            busy_wait_us(100);                     /* let the aggressor ramp up */
        }

        stats_t s = measure(sc->victim);

        if (sc->aggr != AGGR_NONE) {
            multicore_fifo_push_blocking(CMD_STOP);
            (void)multicore_fifo_pop_blocking();   /* wait for CMD_ACK */
        } else {
            baseline_mean[sc->victim] = s.mean;
        }

        uint32_t base = baseline_mean[sc->victim];
        uint32_t pct_x100 = (base != 0U) ? (uint32_t)(((uint64_t)s.mean * 100U) / base) : 0U;
        printf("%-55s %8lu %8lu %8lu  %3lu.%02lux\n", sc->name,
               (unsigned long)s.min, (unsigned long)s.mean, (unsigned long)s.max,
               (unsigned long)(pct_x100 / 100U), (unsigned long)(pct_x100 % 100U));
    }

    printf("=== done (values in CPU cycles) ===\n");
    while (true) {
        tight_loop_contents();
    }
}
