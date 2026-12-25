---
name: sentinel-collector
description: >-
  Conventions for Sentinel's Windows telemetry collectors. Use when adding or
  changing a collector, a collected metric, or CPU/FILETIME math.
---

# Sentinel collector

A collector reads Win32 and transforms the result into a sample. Storage, logging, and
stdout belong to its callers.

## Contract

```cpp
[[nodiscard]] std::optional<Sample> collect();                  // collectDetailed().sample
[[nodiscard]] CollectionResult<Sample> collectDetailed();
```

- The monitor calls `collectDetailed()`. Its `CollectionReport` is what monitoring health
  shows, so fill it in on every path.
- On a Win32 failure, return no sample, set `report.operation` and `report.errorCode`, and
  leave the established baseline in place. Do not throw. A new kind of read needs its own
  `CollectionOperation`.
- Hold the mutex across the Win32 reads and the baseline update together. Locking only the
  stored state lets concurrent callers apply readings out of order.
- Collection runs every second: avoid needless allocation, and reuse large buffers between
  passes as `ProcessCollector` does with `listBuffer_`.

## Counters and gauges

- **Counter** (CPU times): keep the previous raw value and emit a rate from the delta. The
  first read sets `report.isBaseline`. `SystemCollector` returns no sample for it;
  `ProcessCollector` returns one with CPU unavailable, because memory is already valid.
- **Gauge** (memory): use the current value as is.

## CPU math

Put conversions and formulas in `cpu_math.h` or `process_math.h`, free of Win32 types, so
tests need no live system. Convert `FILETIME` with `fileTimeToU64(high, low)`.

`GetSystemTimes` kernel time **includes idle**, so `total = Δkernel + Δuser` and
`busy = total − Δidle`. Clamp percentages to `[0, 100]`.

For a zero or backward delta, system CPU is 0, while process CPU is unavailable
(`nullopt`), never 0.
