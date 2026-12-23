# Benchmarks

How the pool is measured, what comes out, and where it does badly. Every table, translated, is in the
[full report](benchmarks/i5-14400f/report.md); the original output of `scripts/analizar.py` is
[`resumen.md`](benchmarks/i5-14400f/resumen.md) (in Spanish).

## The machine

| | |
|:---|:---|
| CPU | Intel Core i5-14400F: 6 P-cores with SMT and 4 E-cores, 16 threads |
| System | Linux 7.3.8-1-cachyos, EEVDF scheduler, `performance` profile, turbo on |
| Code | commit `d8f4924`, **with uncommitted local changes** |
| Date | 2026-12-22 |

This is a single machine. Expect different numbers on another CPU.

## The CPU ceiling

"Five times faster on 16 threads" does not say whether a pool is good: you also need to know how much
the CPU had to give. So `medir.sh` also runs one sequential copy on each core, all at once and with no
pool. Their combined throughput is the ceiling.

On this CPU, 6 P-cores running together deliver as much as 5.24 running alone, because the clock drops
when all of them are busy. All 16 threads deliver between 7 and 12.5, depending on how much the
scenario gains from SMT.

For the unpinned runs the ceiling is measured at 1, 6, 10 and 16 CPUs and interpolated in between. With
only a few cores busy the turbo is higher than that straight line assumes, so some values at 2 and 4
threads exceed 100%: the ceiling is too low there, not the pool too fast. It also assumes that Linux
fills P-cores first, then E-cores, then SMT threads.

## The scenarios

| Name | What it does | What it tests |
|:---|:---|:---|
| `empty` | 100 rounds of 1,000 tasks that do almost nothing | overhead per index |
| `chunks_128`, `_1024`, `_8192` | 16 M elements in chunks of ~0.1, ~0.8 and ~6 µs | smallest task worth sending |
| `large` | 64 equal tasks of ~100 µs | scaling |
| `uneven` | 512 tasks of ~5 µs, 1 in 16 is ~200 µs | load balancing |
| `recursive` | tree of nested groups | waiting inside a task |
| `frames` | 30 frames × 4 systems × 32 tasks of ~10 µs, 1 ms pause between frames | game-like bursts |

Every run computes a checksum that is compared with the sequential one: if the pool loses or repeats
work, the measurement is rejected.

## Results at every thread count

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="benchmarks/i5-14400f/scaling-dark.svg">
  <img alt="Speedup from 1 to 16 threads in eight scenarios, each against the measured CPU ceiling" src="benchmarks/i5-14400f/scaling-light.svg">
</picture>

Speedup over sequential code, with the % of the ceiling in parentheses. Columns are threads.

| Scenario | 1 | 2 | 4 | 6 | 8 | 10 | 12 | 14 | 16 |
|:---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `empty` | 1.51× | 0.96× | 0.47× | 0.31× | 0.27× | 0.23× | 0.22× | 0.21× | 0.21× |
| `chunks_128` | 0.87× (87%) | 1.68× (91%) | 3.00× (86%) | 3.88× (75%) | 4.08× (65%) | 4.78× (65%) | 4.78× (60%) | 4.83× (57%) | 4.85× (54%) |
| `chunks_1024` | 0.87× (87%) | 1.73× (94%) | 3.20× (91%) | 4.29× (82%) | 4.31× (68%) | 5.16× (68%) | 5.21× (66%) | 5.26× (63%) | 5.30× (61%) |
| `chunks_8192` | 0.87× (87%) | 1.74× (94%) | 3.34× (94%) | 4.52× (86%) | 4.51× (71%) | 5.39× (72%) | 5.42× (68%) | 5.45× (65%) | 5.62× (64%) |
| `large` | 1.00× (100%) | 1.99× (108%) | 3.89× (110%) | 4.84× (92%) | 6.09× (96%) | 6.90× (92%) | 8.99× (98%) | 9.08× (84%) | 10.80× (87%) |
| `uneven` | 1.00× (100%) | 1.94× (105%) | 3.38× (95%) | 4.36× (83%) | 5.19× (82%) | 5.98× (80%) | 7.15× (78%) | 8.44× (78%) | 8.45× (68%) |
| `recursive` | 1.01× (101%) | 2.02× (109%) | 3.92× (111%) | 5.28× (101%) | 6.14× (101%) | 6.99× (100%) | 7.01× (100%) | 7.01× (100%) | 7.04× (100%) |
| `frames` | 1.01× (99%) | 1.86× (99%) | 3.26× (90%) | 3.91× (73%) | 4.34× (67%) | 4.70× (61%) | 5.73× (61%) | 5.91× (53%) | 5.92× (47%) |

`empty` has no ceiling because it does no work. Its speedup below 1× means the pool costs more than the
"work": about 11 ns per index at 16 threads.

`recursive` stops at 7× because the CPU does: this scenario gains nothing from SMT, and Loom reaches
100% of what is available.

## Where it does worse

### Short bursts with many threads

`frames` is the pattern Loom is meant for, and also the one furthest from the ceiling: 73% with
6 threads and 47% with 16. Each system has about 275 µs of work, some 17 µs per thread with 16.
Waking a thread takes 11 µs on average, so a good part of the time may go into waking workers. The
counters point the same way: about 515 wake-ups per run with 16 threads, against 150 with 6.

Another hint: with `stress-ng` occupying a quarter of the CPU, `frames` on 16 threads runs *faster*
(7.12× against 5.92×). That would fit cores being slow to leave their idle states, but it has not
been verified.

### Chunked loops lose 13% with a single thread

All three `chunks_*` scenarios get 0.87× with one thread, when there is nobody to share with. The loss
is the same with chunks of 128 and 8,192 elements, so it does not look like a per-task cost. The cause
has not been investigated.

### The price of grouping

Automatic grain groups indices into at most 8 leaves per thread; grain 1 sends one task per index.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="benchmarks/i5-14400f/grain-dark.svg">
  <img alt="Speedup of automatic grain and grain 1 from 1 to 16 threads in eight scenarios" src="benchmarks/i5-14400f/grain-light.svg">
</picture>

Grouping wins by far with tiny tasks. From 8 threads up, once E-cores join in, smaller tasks balance
better. With 16 threads:

| Scenario | Automatic grain | Grain 1 | Grain 1 relative to automatic |
|:---|---:|---:|---:|
| `chunks_128` | 4.85× | 1.56× | −68% |
| `chunks_1024` | 5.30× | 5.73× | +8% |
| `chunks_8192` | 5.62× | 6.17× | +10% |
| `large` | 10.80× | 10.81× | 0% |
| `uneven` | 8.45× | 9.78× | +16% |
| `recursive` | 7.04× | 7.05× | 0% |
| `frames` | 5.92× | 6.03× | +2% |

If you know what your tasks cost, you can choose the size yourself:
`Loom::Parallel_for(pool, begin, end, grain, body)`.

## How far to trust this

- **There is no comparison with other libraries** (oneTBB, Taskflow…), only with sequential code.
- `uneven` with 16 threads is the least stable measurement: within one round, times spread by up to 66%
  of the median. Between rounds, the median varies by 8%.
- The work is synthetic: integer mixing with hardly any memory traffic. A real game, with more memory
  accesses, will scale differently.
- In section 8 of the report, context switches and migrations are all 0. That is not credible, and is
  probably a `perf` permission limit. Do not use those columns.

## Reproduce

`scripts/medir.sh` detects the CPU, builds, measures and writes `resumen.md`;
`scripts/publish_benchmarks.py` turns it into these charts and the English report. All phases are
listed by `scripts/medir.sh --ayuda` (in Spanish).
