# Overlay writer reuse on Gyldan Shared main

Measured 18 December 2026 for the next alpha on `main`. No backport.

[Shared](DESIGN.md#reusing-writable-files-between-transactions) now keeps
writable files for Main and one direct overlay. Each transaction still
takes a fresh exclusive lease and checks that the files are current.
A different overlay replaces the idle writer when it publishes. This
bounds the number of writable mappings as Gadren rotates hourly buckets.

## Results

On identical recorded inputs, retaining the overlay writer reduced CPU per
append by 18.3% on the Raspberry Pi and 24.3% on Windows. The full
recorder still exceeds the target of 1% of one core at one sample per second.

| Measurement | Pi baseline | Pi reuse | Windows baseline | Windows reuse |
| --- | ---: | ---: | ---: | ---: |
| Headless, % of one core | 4.14 | 3.60 | 6.09 | 5.26 |
| Individual 30 s runs, % | 3.86, 4.43 | 3.44, 3.76 | 6.09, 6.09 | 5.89, 4.64 |
| Same-frame replay, CPU ms per append | 19.00 | 15.52 | 27.86 | 21.09 |
| Same-frame replay, wall ms per append | 31.77 | 28.13 | 28.38 | 23.70 |
| Metrics only, profiled runs, % | 3.61 | 3.12 | 5.37, 5.99 | 5.68, 5.78 |
| Live process count, last sample | 248 | 248 | 516 | 518 |
| Live capture thread, ms | 13.46 | 13.79 | 28.12 | 21.88 |
| Live writer thread, ms | 27.06 | 25.96 | 30.73 | 26.56 |
| ↳ Start overlay transaction, ms | 4.46 | 0.49 | 7.98 | 0.78 |
| ↳ Set properties, ms | 7.13 | 8.06 | 10.62 | 12.71 |
| ↳ Commit overlay, ms | 9.00 | 10.49 | 7.34 | 7.72 |
| ↳ Commit Main, ms | 1.44 | 1.70 | 0.72 | 0.92 |

The first two rows include capture, protected details, serialization and
both database transactions. The metrics-only row uses one instrumented run
per build on the Pi and two in opposite orders on Windows, with protected
details disabled. The thread breakdown comes from a separate instrumented
run with protected details on each build. It records CPU time per sample, excluding
time blocked on disk. Windows thread phases use cycle shares scaled to
thread CPU time. The indented rows are parts of the writer total.
Live process populations, changes and CPU frequency vary. The replay
controls the inputs to the writer.

For example, in the first Windows metrics-only pair, writer CPU dropped
from 33.33 to 28.13 ms per sample, while capture rose from 19.79 to 26.56 ms.
The whole recorder used more CPU in that pair. The capture code was the
same across both builds. The measurements do not establish a cause for the
variation in capture cost. In the reverse-order pair, total CPU fell from
5.99% to 5.78% of one core. Across the two pairs the means were 5.68% and
5.73%, too close to establish an overall benefit in this mode.

## Transaction costs

| CPU ms per iteration | Pi baseline | Pi reuse | Windows baseline | Windows reuse |
| --- | ---: | ---: | ---: | ---: |
| Append 16 stable processes | 6.18 | 5.19 | 6.25 | 2.08 |
| Append 240 stable processes | 6.61 | 4.78 | 4.69 | 2.60 |
| Append 240, change 16 CPU fields | 11.43 | 9.54 | 7.81 | 5.21 |
| Append 240, change 100 CPU fields | 36.74 | 33.73 | 20.83 | 16.67 |
| Append 500, change 100 CPU fields | 41.61 | 36.83 | 22.92 | 18.23 |
| Append 240, replace 29 unknown lifetimes | 87.16 | 81.53 | 52.60 | 44.79 |
| Empty overlay transaction | 1.69 | 1.73 | 2.60 | 2.60 |
| Change one field | 3.04 | 1.27 | 2.86 | 0.52 |
| Change one field and update Main | 4.17 | 2.37 | 3.91 | 1.82 |
| Change 100 fields | 31.39 | 28.07 | 17.97 | 14.06 |
| Change 100 fields and update Main | 33.60 | 29.04 | 19.01 | 14.06 |

The append fixtures include the regular Sample and Main updates. The
isolated tests use a 240-process overlay. An empty transaction publishes
nothing and takes the rollback path. This explains why that case does not
benefit from retaining files after publication. As the number of changed
fields increases, validation, original value lookup and writes account for
more of the cost. The next experiment should measure reuse of validated
property definitions inside a transaction while preserving schema edits.
Capture also needs attention. At one sample per second the whole recorder
has a budget of 10 CPU ms. In the protected candidate runs capture alone
used 13.79 ms on the Pi and 21.88 ms on Windows. To separate the costs
of process enumeration, wire encoding and decoding, profile capture by
phase on a stable process population. Both follow-ups are outside this change.

## Method

- Compared the installed Gyldan 0.0.0a15 provider with a separate Release
  build using the candidate Shared headers and the same pinned Engine and
  Python binding sources. Profiling markers from the earlier investigation
  were excluded from both builds. The candidate was selected in isolated
  processes. No system installation or existing recording was changed.
- Ran on zt-rpi with GCC `-O3 -DNDEBUG` and temporary XFS catalogs, and on
  zt-dabeest with MSVC Release `/O2` and temporary ReFS catalogs using
  best-effort directory sync. Windows thread CPU time has coarse resolution.
- Used Gadren's installed platform collector, including the Linux boot-tick
  fix on the Pi. Both variants on a host ran identical Gadren code.
  Protected samples used synthetic arguments and environment with an
  ephemeral key. No viewer or SSH transport ran inside the measured process.
- For the headless interval, used the same four-second warm-up and 30-second
  CPU interval as Gadren's measurement tool. Ran baseline, candidate, candidate,
  baseline with a separate pair of instrumented runs in the middle.
  Each run verified a fresh committed system sample and zero gaps.
  Full process-table readback is a separate latency check. These runs
  do not measure the earlier slow full-table cold read on the Pi.
- For the replay, captured 34 frames once per host. Sent the same in-memory
  batches to four independent processes in the order above. Timed the last
  30 appends in fresh catalogs after four warm-up appends. Checked sequence
  33, no gaps and matching final row count and version.
- For the transaction matrix, ran Gadren's `profile_transactions.py` once
  per build. It uses 30 full appends or 60 isolated transaction iterations.
  The live breakdown used `profile_headless.py --samples 30`. The
  metrics-only run added `--metrics-only`. Both tools are in Gadren
  commit `8164aa0`.

## Verification and separate findings

- macOS passed 36 native tests, including 30 conformance cases. The
  focused tests cover file reuse, eviction at rollover, rollback, fixed
  snapshots, changes to Main, journal loss and replacement, and a second
  process committing or crashing at different publication stages.
- Windows passed 28 selected Gadren tests with four platform skips. The Pi
  passed 23 selected Gadren storage and monitor tests.
- The Pi passed 362 distinct Shared Python tests after a CLI rerun. Eight
  skipped (seven opt-in performance cases, one requiring ReFS). The
  isolated environment initially lacked the test package, then the CLI
  launcher. After restoring both from the pinned sources and installed
  wheel, all six CLI tests passed. The fork test emitted a Python
  deprecation warning about forking a multithreaded process.
- Clang-format 19.1.5 passed on the changed C++ lines. The source rule
  results matched the clean baseline.

The strict macOS conformance target stopped on pre-existing signed iterator
offset warnings in Engine's `model_view.h`. For this target only, the run
kept the warnings visible and removed their fatal severity. A follow-up
should check conversions to the iterator difference type. Shared's
`SourceRules` check reported the same six diagnostics in
`commit_notification.h` on the clean base and the candidate. Moving those
platform sections into platform-specific files would restore that check.
Neither issue prevented the benchmark. No Engine or notification source
was modified.
