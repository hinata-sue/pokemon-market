# Verification report

## WSL2 acceptance

On 2026-12-15, all 65 requested runs passed on Ubuntu 26.04.1 LTS under WSL2. The [build transcript](results/wsl2/build.txt) records Linux 6.18.58.1-microsoft-standard-WSL2 x86-64, 16 logical CPUs, glibc 2.43, GCC 12.2.0, GNU Make 4.4.1, GNU ar 2.46 and Python 3.14.4. Traffic used IPv4 loopback. The tests ran on a temporary Linux filesystem with copies of the working files based on `feature-core` at `30b1066`. The [SHA-256 manifest](results/wsl2/sources.sha256) identifies the exact sources tested.

GCC and the development headers were absent from this Ubuntu installation. The build used a temporary Debian 12 amd64 GCC sysroot extracted from cached packages checked against the local package index. The programs ran with Ubuntu's runtime loader and glibc. No system installation or kernel tuning was required.

| Command | Result | Evidence |
|---|---|---|
| `make clean && make` | PASS, 0 warnings, both executables linked against both archives | [Build](results/wsl2/build.txt) |
| `make test` | 20/20 consecutive passes, 15 scenarios each, 0 failures, skips or blocks | [All 20 transcripts](results/wsl2/test.txt) |
| `make benchmark` | 40/40 consecutive passes, peak 100 on every run | [All 40 transcripts](results/wsl2/benchmark.txt) |
| `make benchmark-heavy` | 5/5 consecutive passes, peak 1,000 on every run | [All 5 transcripts](results/wsl2/benchmark-heavy.txt) |
| `make test` with ASan and UBSan | 15/15 scenarios passed, no sanitizer diagnostics | [Instrumented build and run](results/wsl2/sanitizers.txt) |

The [per-run table](results/wsl2/runs.tsv) has one row per ordinary invocation. A test row reports the mixed benchmark at the end of that suite. The standalone series excludes those 20 embedded benchmarks, the sanitizer run and the separate control experiment.

## Reproduction

Run in a fresh Linux copy with GCC, its sanitizer runtimes and the prerequisites in the [README](../README.md). The test target cleans and rebuilds. The harness writes the most recent benchmark under `docs/results/`, so capture stdout and stderr for every invocation. The archive in `results/wsl2/` remains separate. The hash check expects LF line endings.

```bash
set -e
sha256sum -c docs/results/wsl2/sources.sha256
make clean && make
logs=$(mktemp -d)
for spec in 'test 20' 'benchmark 40' 'benchmark-heavy 5'
do
    read -r target count <<< "$spec"
    for i in $(seq 1 "$count")
    do
        make "$target" > "$logs/$target-$i.txt" 2>&1
    done
done
ASAN_OPTIONS=halt_on_error=1:log_path=asan \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1:log_path=ubsan \
make test CC='gcc -fsanitize=address,undefined -fno-omit-frame-pointer -O1 -g -no-pie'
if compgen -G 'asan.*' || compgen -G 'ubsan.*'
then
    exit 1
fi
```

Passing the compiler flags through `CC` instruments compilation and linking, including the CRC probe and the owner-death test binary. Check the transcript and the working directory for sanitizer output, including reports from child processes.

## Regression evidence

[The harness](../tests/test_all.py) starts fresh servers on port 0, checks READY and the PID-derived object under `/dev/shm`, and independently validates bytes and CRC with Python. Each ordinary scenario has 60 seconds, the build has 180 seconds and a benchmark has 600 seconds. A normal cleanup requires exit 0, a shutdown message, no surviving process group and no named shared object. Forced recovery fails the scenario.

| Scenario | Checks in every successful suite |
|---|---|
| build, protocol | Clean compilation with zero warnings, both static libraries, C and Python CRC vector, LIST bytes and BALANCE response |
| functional, business | All seven commands, boundary player, prices, holdings and 11 business rejections without changes to assets |
| security, robustness | Bad CRC, oversize, invalid opcode and status, split and combined frames, truncated input, malformed fields, embedded NUL and a 4,096-byte body |
| reliability | Two-second idle expiry and SIGINT with 20 open sessions |
| owner_death | 24 SIGKILLs at known lock-held positions, recovery after each, new connection, successful trade, SIGINT and cleanup |
| shutdown_load | SIGINT during active mixed traffic, reply accounting including warm-ups and observer probes, failed and unsent counts |
| slow_frame | One byte every 100 ms across header and body, two-second deadline, no incomplete BUY applied |
| idle_cli | Interactive BALANCE, a 1.5-second pause against a one-second idle timeout, reconnection, one BUY and a second BALANCE |
| capacity, cli | Busy refusal, failed warm-ups, invalid menu input, failed connects, wrong opcode in a CRC-valid warm-up reply, gate release and unsent work |
| race | 100 BUY attempts for one unit, one success, 99 stock rejections, one balance of 9,400 and 99 of 10,000 |
| benchmark | 100 ready workers, server peak, complete workload, correct trade count, conserved stock and money |

### Owner death and shutdown

The owner-death scenario builds a separate server with `-DTEST_OWNER_DEATH`. Only that binary pauses with SIGSTOP on a new connection's first STATS under the mutex, BUY after the balance write, or SELL after updating the trade count but before commit. The harness checks the stopped child's parent and state in `/proc` before killing it. It compares the market, player balance, inventory, successful trade count and global conservation after every death. Each normal suite ran eight of each case, for **480 lock-holder deaths across 20 suites**. A committed initial BUY remained intact. A fresh client could sell it back.

The shutdown test uses 12 workers and waits for real workload traffic before SIGINT. It expects the interrupted client to exit with incomplete plans. The parent prints the final request count after reaping. Every run satisfied `processed = completed + warm-up LISTs + observer STATS`. Across 20 runs that was **13,362 = 13,077 + 240 + 45**. The forced five-second cutoff and socket send timeout still limit delivery.

The slow-frame disconnects took **2.002–2.007 seconds** across the 20 runs. A [separate default-timeout check](results/wsl2/idle-default.txt) left the interactive client idle for 31.5 seconds, observed one reconnect before BUY, and confirmed exactly one BUY and one SELL. The balance returned to 10,000.

## Mixed benchmark

Each worker completes one LIST before reporting ready. After the gate opens it repeats LIST, BALANCE, BUY and SELL. Each run starts with stock 100,000 per species and a 90-second idle timeout. One final STATS adds one connection and one request. For N workers and M workload requests each, `total_requests = N × (M + 1) + 1`. This gives 201 at the race snapshot before its 100 balance checks.

| Standalone series | Completed per run | Warm-ups | Server requests | Committed trades | Unsent / failed | Server peak | PPid sample range |
|---|---:|---:|---:|---:|---:|---:|---:|
| 100 × 100 | 10,000 | 100 | 10,101 | 5,000 | 0 / 0 | 100 | 87–100 |
| 1,000 × 100 | 100,000 | 1,000 | 101,001 | 50,000 | 0 / 0 | 1,000 | 986–999 |

The parent updates `peak_connections` while holding the mutex. It counts registered children until they are reaped. The PPid scan spans time. It fell short in 23 of 40 baseline runs and all five heavy runs. Only the server peak determines whether the server reached the concurrency target. The harness also checks the client's ready count, peak, completions and request totals.

| Standalone series | Median of run p95 (ms) | Median of run p99 (ms) | Median throughput (req/s, rounded) |
|---|---:|---:|---:|
| 100 × 100 | 0.4044 | 0.5255 | 348,096 |
| 1,000 × 100 | 2.6533 | 5.0914 | 320,500 |

Each latency percentile uses the sorted completed exchanges of one run, with one-based rank `ceil(N × p / 100)` and zero for an empty set. The table takes the median of those run-level values. Timings apply only to this loopback environment.

- Established counts successful LIST warm-ups. Planned is target threads times workload requests per thread. Race fixes the second factor at one.
- Sent requires a complete write. Unsent is planned minus sent. Completed requires a complete CRC-valid response, with an opcode match on success. Business rejections count as completed.
- Failed is sent minus successes and business rejections. Success rate uses planned as the denominator.
- Latency starts just before sending and ends after response validation. Throughput divides completed by elapsed time from gate release to the last worker finish. Total execution time also covers setup, warm-up, joins and aggregation.

### Lock control

For each species the harness requires `stock + held = initial stock`. Cash plus the value of all holdings must equal 100,000,000. Full mixed cycles also restore cash to its starting value. The one-unit race checks a specific result and can pass even with missing synchronization.

In a [separate negative control](results/wsl2/control.txt), only the calls to `lock_state` and `unlock_state` inside `process_request` were removed from a temporary source copy. All five `make benchmark` trials first failed the server request count check. The harness had already printed STATS, so a separate calculation checked each species against 100,000. All five snapshots had at least one stock discrepancy. Cash plus holdings remained constant. These outcomes demonstrate the value of checking both counters and assets under mixed load. The timing of a race can vary across machines.

## Additional checks and limits

The [supplemental transcript](results/wsl2/supplemental.txt) covers checks run separately with temporary test helpers.

- A known set of 100 samples split across partially filled worker buffers gave p95 of 95 and p99 of 99. Empty samples returned zero.
- A linker wrapper injected EMFILE, ENFILE, ENOBUFS, ENOMEM and EPROTO into consecutive accept calls. The server logged all five warnings and served a subsequent LIST.
- Four failed warm-ups left 12 unsent and zero failed requests. A test peer closed after reading a BUY or SELL. The client exited without submitting either trade again.
- Killing a server parent caused the connected child to close its socket and exit. The test removed the orphaned shared memory name. A parent killed with SIGKILL cannot perform its own unlink.

Resource checks precede each benchmark. They examine file and task limits, PID and port ranges, backlog, memory and visible cgroup v2 quotas. The memory budget includes 64 MiB, 384 KiB per worker and eight bytes per planned latency sample. BLOCKED means preflight prevented execution. FAIL means a check or execution failed. Both return nonzero. SKIPPED means a prerequisite failed.

**NOT RUN** for this revision on bare-metal Linux, for `benchmark-extreme` and `benchmark-million`, and for forced fork or pthread creation failures. Older logs directly under `docs/results/` describe earlier i686 emulator runs. Team names and [execution screenshots](demo.md) remain pending.
