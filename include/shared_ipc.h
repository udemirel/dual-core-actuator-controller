#ifndef SHARED_IPC_H
#define SHARED_IPC_H

#include <stdint.h>
#include <stdbool.h>
#include "hardware/sync.h"

/**
 * @brief Safety-critical telemetry and actuator state shared between Core 0 and Core 1.
 *        Protected by a spinlock to prevent data tearing and race conditions.
 *        NOTE: on RP2350 the SDK implements spin_lock_* in software (LDAEX/STREX)
 *        by default, because of erratum RP2350-E2 (see PICO_USE_SW_SPIN_LOCKS).
 */
typedef struct {
    uint32_t raw_sensor_adc;
    uint32_t control_loop_cycles;
    uint32_t missed_deadlines;
    bool     overlimit_fault;
} SharedActuatorState_t;

/* Global IPC synchronization primitives */
extern volatile SharedActuatorState_t g_shared_state;
extern spin_lock_t *g_ipc_spinlock;

// IPC ring buffer size for multicore FIFO notifications (must be a power of 2)
#define IPC_RING_BUFFER_SIZE 16U

_Static_assert((IPC_RING_BUFFER_SIZE & (IPC_RING_BUFFER_SIZE - 1U)) == 0U,
               "IPC_RING_BUFFER_SIZE must be a power of 2");

/**
 * @brief Single-producer / single-consumer ring buffer.
 *        head is written only by the producer core, tail only by the consumer core,
 *        so no lock is needed - but __dmb() is required around index updates.
 */
typedef struct {
    volatile uint32_t head;                          /* next write slot (producer only) */
    volatile uint32_t tail;                          /* next read slot  (consumer only) */
    uint32_t          buffer[IPC_RING_BUFFER_SIZE];
} IpcRingBuffer_t;

#endif /* SHARED_IPC_H */