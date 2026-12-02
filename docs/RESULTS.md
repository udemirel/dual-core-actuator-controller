# Experiment 1 — Shared Counter: No Lock vs. Spinlock vs. C11 Atomic

**Branch:** `atomic-vs-spinlock` · **Source:** [`src/main.c`](../src/main.c)

## Goal

Measure the correctness and the timing cost of three ways to let both Cortex-M33 cores update one shared variable:

| Mode | Mechanism |
|---|---|
| `NO_LOCK` | Plain `volatile uint32_t` increment |
| `SPINLOCK` | Pico SDK `spin_lock_blocking()` / `spin_unlock()` around the increment |
| `ATOMIC` | C11 `atomic_fetch_add_explicit(..., memory_order_relaxed)` |

## Setup

| Item | Value |
|---|---|
| Board | Waveshare RP2350 Pico 2 (dual Cortex-M33, ARM mode) |
| System clock | 150 MHz (SDK default) |
| SDK | Pico SDK 2.3.1 (pinned submodule) |
| Toolchain | Arm GNU Toolchain (`arm-none-eabi-gcc`) |
| Build type | `Debug` (`-Og -g`) |
| Code location | Flash (XIP, cached) |
| Timer | `time_us_32()`, 1 µs resolution |

## Method

- Each core performs `ITERATIONS = 100 000` increments, so the expected result is **200 000**.
- Core 0 sends the test mode to core 1 over the **SIO inter-core FIFO**, runs its own loop, then blocks on the FIFO until core 1 replies `DONE`. There is no `sleep_ms()` timing assumption.
- `__dmb()` is placed before core 1's `DONE` push and after core 0's pop, so core 0 sees all of core 1's writes.
- Each mode runs 5 times. The time is the wall-clock time from dispatch to `DONE` on core 0.

## Results

### Raw data

| Mode | Run | Result | Lost updates | Time (µs) | Status |
|---|---:|---:|---:|---:|---|
| NO_LOCK  | 1 | 199 647 | 353    | 9 349  | FAIL |
| NO_LOCK  | 2 | 110 523 | 89 477 | 8 116  | FAIL |
| NO_LOCK  | 3 | 111 160 | 88 840 | 8 076  | FAIL |
| NO_LOCK  | 4 | 100 371 | 99 629 | 8 037  | FAIL |
| NO_LOCK  | 5 | 100 484 | 99 516 | 8 036  | FAIL |
| SPINLOCK | 1 | 200 000 | 0 | 26 703 | OK |
| SPINLOCK | 2 | 200 000 | 0 | 26 696 | OK |
| SPINLOCK | 3 | 200 000 | 0 | 26 697 | OK |
| SPINLOCK | 4 | 200 000 | 0 | 26 695 | OK |
| SPINLOCK | 5 | 200 000 | 0 | 26 700 | OK |
| ATOMIC   | 1 | 200 000 | 0 | 16 536 | OK |
| ATOMIC   | 2 | 200 000 | 0 | 16 525 | OK |
| ATOMIC   | 3 | 200 000 | 0 | 11 036 | OK |
| ATOMIC   | 4 | 200 000 | 0 | 16 662 | OK |
| ATOMIC   | 5 | 200 000 | 0 | 16 176 | OK |

### Summary

| Mode | Correct | Min (µs) | Max (µs) | Mean (µs) | Spread (max − min) | ≈ ns / iteration / core |
|---|---|---:|---:|---:|---:|---:|
| NO_LOCK  | ❌ 0 / 5 | 8 036  | 9 349  | 8 323  | 1 313 µs | ~80 |
| SPINLOCK | ✅ 5 / 5 | 26 695 | 26 703 | 26 698 | **8 µs (0.03 %)** | ~267 (≈ 40 cycles) |
| ATOMIC   | ✅ 5 / 5 | 11 036 | 16 662 | 15 387 | **5 626 µs (51 % of min)** | ~110–167 |

## Generated code (Debug build, `arm-none-eabi-objdump -d`)

**NO_LOCK**: a plain read-modify-write in three separate instructions. Another core can run between them:

```asm
ldr   r3, [r1, #0]      ; load
adds  r3, #1            ; modify
str   r3, [r1, #0]      ; store
```

**ATOMIC**: a load-exclusive / store-exclusive retry loop using the Cortex-M33 exclusive monitor:

```asm
1: ldrex  r0, [r2]       ; load + mark address exclusive
   adds   r0, #1
   strex  r1, r0, [r2]   ; store only if still exclusive, r1 = 0 on success
   cmp    r1, #0
   bne    1b             ; another core intervened -> retry
```

**SPINLOCK**: the SDK's **software** spinlock. This is not the SIO hardware spinlock (see the RP2350-E2 note below):

```asm
mrs     ip, PRIMASK      ; save interrupt state
cpsid   i                ; disable interrupts on this core
1: ldaexb lr, [r3]       ; load-acquire exclusive (lock byte)
   cmp.w  lr, #0
   bne    1b             ; lock taken -> spin
   strexb lr, r0, [r3]   ; try to take the lock
   cmp.w  lr, #0
   bne    1b
dmb     sy
ldr / adds / str         ; critical section: g_counter_plain++
stlb    r3, [r1]         ; store-release: unlock
msr     PRIMASK, ip      ; restore interrupts
```

## Analysis

### 1. Unsynchronised access gives a wrong and non-deterministic result
`g_counter++` compiles to a separate load, add and store. When both cores interleave these steps, one core's store overwrites the other's, which loses an update. `volatile` does not prevent this: it only stops the compiler from caching or removing the accesses. It does not make the three steps indivisible.

The number of lost updates ranged from **353 to 99 629** across identical runs. In runs 4 and 5 almost one full core's worth of increments was lost. This happens when the cores run nearly in lock-step and almost every pair of increments collides. A test can pass or fail by chance, so this class of defect has to be ruled out **by design and review**. Testing alone cannot rule it out.

> **Run 1 outlier (hypothesis, not yet verified):** run 1 lost only 353 updates. The likely cause is that core 1 executes its loop from flash for the first time, so XIP cache misses delay its start and the two loops barely overlap. In later runs the code is cached and the overlap is almost complete.

### 2. The spinlock is the slowest method, but it is extremely deterministic
Taking the lock costs ≈ 40 cycles per iteration: it saves and restores PRIMASK, runs an exclusive acquire loop, a `dmb`, and a store-release. The run-to-run spread, however, was only **8 µs over 26.7 ms**. The two cores effectively take turns, and interrupts are disabled inside the critical section, so nothing can lengthen it.

### 3. The C11 atomic is faster on average, but has high jitter
The atomic needs no interrupt masking and no separate lock variable, so its mean time is ≈ 42 % lower than the spinlock's. However, its duration varied by **51 %**. Each `strex` that fails because the other core touched the address forces a retry, and the number of retries depends on how the two cores happen to align in that run. In principle the retry count is **not bounded**.

### 4. Confirmation of erratum RP2350-E2
The disassembly shows that the SDK's `spin_lock_blocking()` is implemented with `ldaexb`/`strexb` on a lock byte in SRAM, not with the SIO hardware spinlock registers. This matches `PICO_USE_SW_SPIN_LOCKS=1`, the RP2350 default chosen because of erratum **RP2350-E2**. The API is the same as on RP2040; the mechanism is not.

## Takeaways for safety-critical multicore design

1. **Never share mutable data without a defined protocol.** The failure is silent and its rate depends on timing.
2. **Atomics protect one word; locks protect an invariant.** A multi-field structure such as `SharedActuatorState_t` needs a lock, or a single-writer / double-buffer scheme. Making each field atomic is not enough, because a reader can still see a mix of old and new fields (tearing).
3. **For WCET, predictability matters more than average speed.** Here the faster mechanism, the atomic, had the larger timing variation. In an aerospace context the bounded and repeatable behaviour of the spinlock can be preferable, even though it is slower.
4. **The best synchronisation is the one you do not need.** In an AMP architecture, minimise shared state and prefer single-producer / single-consumer channels, each with exactly one writer per variable. This removes most contention, and it is the approach used in `main` and `dual-core-actuator-demo`.
5. **Verify assumptions against the silicon.** Reading the errata and the generated code showed that "hardware spinlock" was not what actually runs on RP2350.

## Limitations

- Debug build (`-Og`). An optimised build changes the absolute numbers but not the conclusions.
- The code executes from flash through the XIP cache, so the first run includes cache warm-up.
- Only 5 runs per mode; the timer has 1 µs resolution.
- Core 0 also services USB interrupts, which can add noise to its loop. The spinlock mode masks these inside the critical section.
- The measured time includes the FIFO dispatch and handshake overhead, which is the same for all modes.

## Reproduce

```bash
git checkout atomic-vs-spinlock
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
picotool load -f -x build/rp2350_safety_multicore.uf2   # or copy the .uf2 in BOOTSEL mode
tio /dev/tty.usbmodem*                                  # output starts once the port is opened

# inspect the generated loops
arm-none-eabi-objdump -d build/rp2350_safety_multicore.elf | grep -A14 -E "<inc_(no_lock|spinlock|atomic)>:"
```

---

# Experiment 2 — Multicore Interference Channels (cf. CAST-32A / AMC 20-193)

**Branch:** `interference` · **Source:** [`src/interference.c`](../src/interference.c) · **Firmware:** `build/interference.uf2`

## Goal

Find out **through which shared hardware resources** activity on core 1 changes the execution time of a fixed workload on core 0, **measure** each of these *interference channels*, then apply a **mitigation** (spatial partitioning of memory banks) and **verify** that it works.

## Hardware model (RP2350)

```
   Core 0 (victim)          Core 1 (aggressor)
          \                      /
           +--- AHB crossbar ---+        one port per target; two masters
          /      |       |       \       hitting the SAME target arbitrate
   SRAM0-7    SRAM8    SRAM9   XIP cache (16 KB, shared) --- QSPI flash
   striped   SCRATCH_X SCRATCH_Y
   512 KB      4 KB      4 KB
```

| Region | Address | Notes |
|---|---|---|
| SRAM0–7 | `0x20000000` | Main RAM, word-striped across 8 banks. Default location for `.data`, `.bss` and `__not_in_flash_func` code |
| SRAM8 = SCRATCH_X | `0x20080000` | Single 4 KB bank. Core 1 stack by default |
| SRAM9 = SCRATCH_Y | `0x20081000` | Single 4 KB bank. Core 0 stack by default |
| Flash (XIP) | `0x10000000` | Accessed through a 16 KB cache that **both cores share** |
| DWT, NVIC, SysTick | `0xE0000000` | Private to each core (PPB), so the cycle counter itself is not a shared resource |

## Method

**Victim (core 0).** A fixed workload of 16 passes × 128 words, i.e. 2048 read-modify-writes (`p[i] = p[i] + pass + i`) on a 512-byte buffer in SRAM9. The DWT cycle counter (`DWT_CYCCNT`, 1 count = 1 CPU cycle = 6.67 ns at 150 MHz) is read **inside** the victim function, so every timed instruction is fetched from the location under test. Interrupts are masked during each sample. The first 8 samples are discarded as warm-up, then 200 samples give min / mean / max.

**Aggressor (core 1).** A tight loop that does one of the following until core 0 posts a stop command to the SIO FIFO:
- writes a 512-byte buffer in SRAM9, SRAM8 or SRAM0–7, or
- reads a 64 KB table in flash with a 32-byte stride, which repeatedly evicts the shared 16 KB XIP cache.

The aggressor polls the FIFO status register directly, so its loop never calls into flash. The placement of every function and buffer was checked with `arm-none-eabi-nm`, and the absence of calls in the hot loops with `objdump`.

**Part A** places the victim and aggressor code in the default locations (striped SRAM or flash). **Part B** applies the mitigation: the victim's **code, data and stack** all live in SRAM9, and the aggressor's **code** lives in SRAM8.

## Results (Pico 2, 150 MHz, Debug build, values in CPU cycles)

### Part A — identifying the channels

| # | Victim code | Core 1 activity | Min | Mean | Max | Slowdown |
|---|---|---|---:|---:|---:|---:|
| S0 | SRAM0–7 | idle | 22 634 | 22 634 | 22 634 | 1.00x |
| S1 | SRAM0–7 | writes SRAM9 (victim data bank) | 23 163 | 23 168 | 23 173 | 1.02x |
| S2 | SRAM0–7 | writes SRAM8 (other bank) | 23 057 | 23 074 | 23 094 | 1.01x |
| S3 | SRAM0–7 | writes SRAM0–7 (victim **code** banks) | 24 539 | 24 541 | 24 546 | 1.08x |
| S4 | Flash | idle | 22 634 | 22 634 | 22 634 | 1.00x |
| S5 | Flash | reads 64 KB of flash (XIP cache thrash) | 265 355 | 266 582 | 267 753 | **11.77x** |

### Part B — mitigation: victim fully isolated in SRAM9, aggressor code in SRAM8

| # | Core 1 activity | Min | Mean | Max | Slowdown |
|---|---|---:|---:|---:|---:|
| S6 | idle (baseline) | 22 650 | 22 650 | 22 650 | 1.00x |
| S7 | writes SRAM9 (**same bank** as victim) | 28 879 | 28 894 | 28 913 | **1.27x** |
| S8 | writes SRAM8 | 22 650 | 22 650 | 22 650 | **1.00x, zero jitter** |
| S9 | writes SRAM0–7 | 22 650 | 22 650 | 22 650 | **1.00x, zero jitter** |
| S10 | reads 64 KB of flash (XIP cache thrash) | 22 650 | 22 650 | 22 650 | **1.00x, zero jitter** |

## Analysis

### 1. Single-core execution is fully deterministic
In every baseline (S0, S4, S6), min = mean = max: all 200 samples took exactly the same number of cycles. A Cortex-M33 without caches in the data path is cycle-exact, so **all** of the variation in the other rows comes from the second core.

### 2. The shared XIP cache is by far the largest channel (≈ 8–12x)
When the victim executes from flash, its instructions are normally served from the XIP cache, and it runs exactly as fast as code in SRAM (S4 = S0). Core 1 never touches the victim's code or data. It only reads its own data from flash. Even so, it evicts the victim's cache lines, so every victim instruction fetch becomes a QSPI flash access.

The magnitude depends on the link layout. An earlier build, with only a small code change that moved the victim to a different flash address, measured **7.92x** for the same scenario. With a shared cache, the WCET of a critical function depends on *where unrelated code is linked*. This is the main reason shared caches are hard to bound in certification.

### 3. Instruction fetch is an interference channel too
In Part A, writing to a *different* bank (S2) slowed the victim down about as much as writing to *its own data bank* (S1). Both cores fetched their instructions from striped SRAM0–7, and the Cortex-M33 has no instruction cache, so the dominant contention was on **code fetch**, not on data. S3, where core 1 writes directly into those code banks, shows the largest SRAM effect (8 %). Where the code lives matters as much as where the data lives.

### 4. Spatial partitioning closes the channels completely
Once the victim's code, data and stack were moved to SRAM9 (Part B), the aggressor patterns that previously cost 1–12x (S8, S9, S10) had **no measurable effect**: identical cycle counts and zero jitter, indistinguishable from the idle baseline. This includes the cache-thrash case, because the victim no longer uses flash at all.

### 5. A partition holds only while nobody else uses it
When core 1 writes into the victim's own bank (S7), the slowdown rises to **1.27x**. Now every victim instruction fetch, data access and stack access competes with core 1. Bank isolation is therefore only valid together with a **rule that no other bus master accesses that bank**. In a real system this rule has to be **enforced**, for example with the MPU and with DMA channel restrictions. It cannot simply be assumed.

## Takeaways for safety-critical multicore design

1. **Identify the channels, then measure them.** The intuitive model ("different data bank = no interference") was wrong. The measurement exposed instruction fetch as a channel.
2. **Shared caches are the dominant risk**, both because of their magnitude and because the effect depends on the link layout.
3. **Spatial partitioning works, and it can be verified.** Core-private memory for the critical partition's code, data and stack removed interference down to zero cycles.
4. **Partitions must be enforced.** Isolation is a property of the whole system (other cores, DMA, debug). It is not a property of the critical code alone.
5. **Report measurements together with their conditions.** Clock, build type, code placement and the exact aggressor pattern all change the numbers.

## Limitations

- Synthetic victim and aggressor patterns. A real application's sensitivity will differ.
- DMA, PIO and USB as additional bus masters were not exercised.
- Debug build (`-Og`). Results were taken from single runs of 200 samples each.
- Arbitration details of the RP2350 bus fabric (priorities, fairness) were not configured or characterised.
