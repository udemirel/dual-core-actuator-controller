# RP2350 Safety-Critical Dual-Core AMP Architecture

A deterministic **Asymmetric Multi-Processing (AMP)** embedded software reference implementation targeting the **Raspberry Pi RP2350 (Dual ARM Cortex-M33)** microcontroller. Designed with safety-critical and aerospace software engineering principles in mind (freedom from interference, deterministic execution, and hardware-enforced synchronization).

## System Architecture

The workload is strictly partitioned across the two Cortex-M33 cores to isolate real-time control loops from non-deterministic system supervision and I/O overhead:

* **Core 1 (Real-Time Execution Domain — Bare-Metal):**
  * Runs a deterministic `100 Hz` (`10 ms`) control loop free of RTOS scheduling jitter or blocking I/O.
  * Acquires simulated sensor data, evaluates fault thresholds, and tracks execution deadlines.
  * Uses an isolated stack located in `SCRATCH_X` SRAM (`0x20080000–0x20080FFF`, `__StackOneTop`).
* **Core 0 (System Supervision Domain — Host/RTOS):**
  * Manages boot sequencing, hardware initialization, fault diagnostics, and USB CDC telemetry.
  * Uses an isolated stack located in `SCRATCH_Y` SRAM (`0x20081000–0x20081FFF`, `__StackTop`).
* **Inter-Processor Communication (IPC):**
  * **Shared Memory:** Statically allocated state structure (`SharedActuatorState_t`) in SRAM (zero dynamic memory allocation / no `malloc`).
  * **Spinlocks:** Guarantee atomic read-modify-write access and prevent data tearing across cores. On RP2350 the Pico SDK implements `spin_lock_*` in software using the Cortex-M33 exclusive-access instructions (`LDAEX`/`STREX`) by default, because the SIO hardware spinlocks are affected by erratum **RP2350-E2** (`PICO_USE_SW_SPIN_LOCKS=1`).
  * **Inter-Core Hardware FIFO:** Acts as a low-latency, lock-free hardware doorbell for event signaling and boot handshaking.

## Repository Structure

```text
├── CMakeLists.txt              # Out-of-source CMake build configuration for RP2350
├── pico_sdk_import.cmake       # Pico SDK CMake integration
├── include/
│   └── shared_ipc.h            # Shared memory data structures and IPC primitives
├── src/
│   └── main.c                  # Core 0 supervisor and Core 1 real-time implementation
├── docs/
│   └── ARCHITECTURE.md         # Deep-dive hardware notes (Boot handshake, FIFO, Spinlocks)
└── external/
    ├── pico-sdk/               # Official Raspberry Pi Pico SDK (Git Submodule)
    └── FreeRTOS-Kernel/        # FreeRTOS Kernel (Git Submodule)
```

## Build

```bash
git clone --recursive https://github.com/udemirel/dual-core-actuator-controller.git
# or, in an existing clone:
git submodule update --init --recursive   # TinyUSB is needed for USB CDC printf

cmake -B build
cmake --build build -j
# flash build/rp2350_safety_multicore.uf2 via BOOTSEL drag-and-drop or picotool
```

Verify the per-core stack placement from the ELF:

```bash
arm-none-eabi-nm build/rp2350_safety_multicore.elf | grep -E "__Stack(One)?Top"
# 20081000 R __StackOneTop   -> Core 1, SCRATCH_X
# 20082000 R __StackTop      -> Core 0, SCRATCH_Y
```
