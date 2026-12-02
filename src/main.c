/*
 * Deney: Kilitsiz vs. Spinlock vs. C11 Atomic
 *
 * Iki cekirdek ayni sayaci ITERATIONS kez artirir (beklenen: 2 * ITERATIONS).
 * Her yontem RUNS kez calistirilir; sonuc, kayip artis sayisi ve sure yazdirilir.
 *
 * Senkronizasyon: Core 0 test modunu FIFO ile Core 1'e gonderir,
 * Core 1 bitince FIFO ile "DONE" doner (sleep_ms() ile tahmine dayali bekleme YOK).
 */
#include <stdio.h>
#include <stdint.h>
#include <stdatomic.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/sync.h"

#define ITERATIONS 100000U
#define RUNS       5U
#define FIFO_DONE  0xD0D0D0D0U

typedef enum {
    MODE_NO_LOCK  = 1,
    MODE_SPINLOCK = 2,
    MODE_ATOMIC   = 3,
} test_mode_t;

static volatile uint32_t g_counter_plain;   /* NO_LOCK ve SPINLOCK modlari */
static atomic_uint       g_counter_atomic;  /* ATOMIC modu                 */
static spin_lock_t      *g_lock;

/* --- 1) Kilitsiz: LDR / ADDS / STR -> iki cekirdek arasinda bolunebilir --- */
static void __attribute__((noinline)) inc_no_lock(void) {
    for (uint32_t i = 0; i < ITERATIONS; i++) {
        g_counter_plain++;
    }
}

/* --- 2) Spinlock: kritik bolge + kesmeler kapali --- */
static void __attribute__((noinline)) inc_spinlock(void) {
    for (uint32_t i = 0; i < ITERATIONS; i++) {
        uint32_t irq_status = spin_lock_blocking(g_lock);
        g_counter_plain++;
        spin_unlock(g_lock, irq_status);
    }
}

/* --- 3) C11 atomic: derleyici LDREX / ADDS / STREX dongusu uretir --- */
static void __attribute__((noinline)) inc_atomic(void) {
    for (uint32_t i = 0; i < ITERATIONS; i++) {
        /* relaxed yeterli: sadece "artis kaybolmasin" istiyoruz, baska veriyle
         * siralama iliskisi yok. Sonucun gorunurlugunu FIFO + __dmb() sagliyor. */
        atomic_fetch_add_explicit(&g_counter_atomic, 1U, memory_order_relaxed);
    }
}

static void run_mode(test_mode_t mode) {
    switch (mode) {
    case MODE_NO_LOCK:  inc_no_lock();  break;
    case MODE_SPINLOCK: inc_spinlock(); break;
    case MODE_ATOMIC:   inc_atomic();   break;
    default:            break;
    }
}

/* Core 1: FIFO'dan mod al, calistir, DONE gonder */
static void core1_worker(void) {
    while (true) {
        test_mode_t mode = (test_mode_t)multicore_fifo_pop_blocking();
        run_mode(mode);
        __dmb(); /* Sayac yazmalari, DONE sinyalinden ONCE gorunur olsun */
        multicore_fifo_push_blocking(FIFO_DONE);
    }
}

static const char *mode_name(test_mode_t mode) {
    switch (mode) {
    case MODE_NO_LOCK:  return "NO_LOCK ";
    case MODE_SPINLOCK: return "SPINLOCK";
    case MODE_ATOMIC:   return "ATOMIC  ";
    default:            return "?";
    }
}

int main(void) {
    stdio_init_all();
    while (!stdio_usb_connected()) {
        sleep_ms(50);
    }

    g_lock = spin_lock_init((uint)spin_lock_claim_unused(true));
    multicore_launch_core1(core1_worker);

    const uint32_t expected = 2U * ITERATIONS;
    printf("\n=== Atomic vs Spinlock vs No-Lock | expected = %lu ===\n",
           (unsigned long)expected);

    for (test_mode_t mode = MODE_NO_LOCK; mode <= MODE_ATOMIC; mode++) {
        for (uint32_t run = 1; run <= RUNS; run++) {
            g_counter_plain = 0U;
            atomic_store(&g_counter_atomic, 0U);
            __dmb();

            uint32_t t_start = time_us_32();
            multicore_fifo_push_blocking((uint32_t)mode); /* Core 1'i baslat   */
            run_mode(mode);                                /* Core 0 da calissin */
            (void)multicore_fifo_pop_blocking();           /* Core 1'i bekle     */
            __dmb();                                       /* Core 1'in yazdiklarini gor */
            uint32_t t_us = time_us_32() - t_start;

            uint32_t result = (mode == MODE_ATOMIC) ? atomic_load(&g_counter_atomic)
                                                    : g_counter_plain;
            printf("%s run %lu: %6lu  lost=%6lu  time=%6lu us  %s\n",
                   mode_name(mode), (unsigned long)run, (unsigned long)result,
                   (unsigned long)(expected - result), (unsigned long)t_us,
                   (result == expected) ? "OK" : "FAIL");
        }
    }

    printf("=== done ===\n");
    while (true) {
        tight_loop_contents();
    }
}
