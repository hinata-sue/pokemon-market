# Verification report

## Environment and reproducibility

The recorded runs used Debian 12 userland, Linux 6.1.0-50-686, one emulated i686 CPU, GCC 12.2.0, GNU Make 4.3 and Python 3.11.2. The v86 guest was configured with 832 MiB RAM. It used a RAM-backed filesystem, mounted /proc and /dev/shm, and IPv4 loopback. The guest had no external network. All timing is guest time. These numbers describe that emulator session only.

The Windows host had no installed WSL distribution available. QEMU exited with 0xC0E90002. Windows Code Integrity event 3077 reported a signing policy issue for libgio-2.0-0.dll and libsasl2-3.dll. No security policy or kernel limit was changed. Linux compilation and execution succeeded in v86. Native x86-64 Linux and WSL2 Ubuntu are **NOT RUN**. No screenshots were captured.

To repeat on Linux or WSL2 Ubuntu, use a fresh copy and run the following commands individually. Repeating a target replaces that target's evidence file. Save any previous measurements separately.

```sh
make clean && make
make test > docs/results/test.txt 2>&1
cat docs/results/test.txt
make benchmark
make benchmark-heavy
make benchmark-extreme
make benchmark-million
```

The harness uses a new session and a fresh server on port 0 for every server scenario. It waits up to five seconds for READY, checks the PID-derived shared memory name and reads complete messages using independent Python struct and zlib code. Each ordinary scenario has a 60-second deadline, the build has 180 seconds and each benchmark has 600 seconds. Socket and subprocess waits also have bounds. Cleanup checks the parent's exit status and shutdown message, the absence of the process group and removal of the named object. Emergency recovery kills the group and removes any remaining test object. A forced cleanup is a failure.

PASS means the recorded checks passed. FAIL means a check failed, a process failed or a deadline elapsed. SKIPPED means a prerequisite failed. NOT RUN means no execution evidence exists. BLOCKED means a preflight resource check prevented execution. FAIL and BLOCKED make the harness return nonzero. A Make recipe reporting Error 1 for BLOCKED is expected.

## Regression

The [full make test transcript](results/test.txt) contains **11 PASS, 0 FAIL, 0 SKIPPED, 0 BLOCKED**. Each status below comes from that run. Assertions in [test_all.py](../tests/test_all.py) define the exact checks.

| Scenario | Expected | Actual |
|---|---|---|
| build | Clean GCC build with both archives and no warnings | PASS, 0 warnings, both executables linked |
| protocol | C and Python CRC-32 of 123456789 equals 0xCBF43926, correct LIST bytes and BALANCE response | PASS, direct C vector and Python wire checks |
| functional | All seven commands, correct prices, player 10000 boundary, holdings, stats and EOF | PASS, BUY to 9400 and SELL to 10000 |
| business | Reject invalid IDs and quantities, insufficient funds, stock and inventory without changing assets | PASS, 11 rejections checked against before/after snapshots |
| security | Bad CRC and oversize close, invalid opcode and request status keep stream open, new client works | PASS, no asset change |
| robustness | Fragmented writes, coalesced requests, truncated header/body, invalid fields, embedded NUL and 4096-byte body | PASS, subsequent requests served |
| reliability | Two-second idle timeout, SIGINT with 20 established sessions and bounded exit | PASS, EOF and exit 0 |
| capacity | One admitted client and a second busy refusal | PASS, opcode 0 and SERVER_BUSY, first connection still active |
| cli | Reject invalid menu and quantity inputs, complete buy/sell, release gate after failed connections | PASS, interactive and refused-connect checks |
| race | Stock 1, 100 BUY attempts, one winner, 99 stock rejections, conserved assets | PASS, stock 0, held 1, one balance 9400 and 99 balances 10000 |
| benchmark | 100 threads and overlapping sockets, ≥100 children, server peak ≥100, no failures, conserved assets | PASS, 100 PPid sample, 100 server peak, 10000 completed and 0 failed |
| Cleanup across scenarios | No surviving process group or named shared object | PASS on every normal server shutdown in the transcript |

The 100-thread race reached a client socket peak of 100 and a server child peak of 48. A successful TCP connection can wait in the accept queue. With one short request per socket some children finished before later forks. The race verifies exclusivity. The longer mixed test independently verifies the 100-child requirement.

## Benchmark evidence

The following are separate runs after regression. The baseline inside make test recorded 1754.774 req/s. Its data remains in test.txt. Standalone runs use stock 100000 per species, idle timeout 90 seconds and a child cap of at least the requested concurrency. Each worker repeatedly issues LIST, BALANCE, BUY one, SELL one. A separate STATS connection follows the workload. Thus the baseline server totals include 101 connections and 10001 requests, while workload completion counts exactly 10000.

| Target | Planned connections × requests | Created / established | Client peak / PPid sample / server peak | Completed / failed | Outcome |
|---|---:|---:|---:|---:|---|
| [benchmark](results/benchmark.txt) | 100 × 100 | 100 / 100 | 100 / 100 / 100 | 10000 / 0 | PASS |
| [benchmark-heavy](results/benchmark-heavy.txt) | 1000 × 100 | 1000 / 1000 | 1000 / 1000 / 1000 | 100000 / 0 | PASS |
| [benchmark-extreme](results/benchmark-extreme.txt) | 10000 × 100 | — | — | — | BLOCKED |
| [benchmark-million](results/benchmark-million.txt) | 100 × 10000 | 100 / 100 | 100 / 100 / 100 | 1000000 / 0 | PASS |

| Target | Average latency (ms) | Maximum latency (ms) | Throughput (req/s) | Total client time (s) |
|---|---:|---:|---:|---:|
| benchmark | 49.792660 | 2021.579273 | 1755.033 | 5.974682 |
| benchmark-heavy | 522.223478 | 4791.232184 | 1848.552 | 56.361501 |
| benchmark-extreme | — | — | — | — |
| benchmark-million | 48.373073 | 658.851710 | 2065.017 | 484.443487 |

No errno was logged for the baseline or heavy runs. Both reported zero rejections, passed both conservation checks and cleaned up. The sustained run completed one million requests on 100 sockets, including 500000 committed trades. It logged no errno, passed conservation and cleanup checks and finished within the deadline.

The heavy workload had ten times as many connections as the baseline. Its throughput rose only slightly while mean latency increased from about 50 to 522 ms. Contention for the single emulated CPU, process scheduling, CRC calculation and serialization on the mutex are plausible contributors. The runs did not isolate those costs. Each PPid value is a sampled count obtained by reading /proc entries during the run, with sampling stopped once the target was observed. A scan spans time. The server's locked peak is an independent check.

### Why the extreme workload was blocked

The guest reported a file descriptor soft limit of 1024 and hard limit of 4096. The client can raise the former to the latter in its own process. Ten thousand open client sockets exceed that hard limit. RLIMIT_NPROC was 4626 and threads-max was 9253, below the combined client thread and server child demand. The 32-bit address space also limits stack reservations. Preflight saw 511180 KiB available versus a safety budget of 3905536 KiB. No stress client or server was started for this target. No connection peak, error count or throughput was measured.

The preflight budget is a conservative decision rule. Actual memory use varies. It reserves 64 MiB plus 384 KiB per connection, allowing 256 KiB for the thread stack and 128 KiB for process and socket overhead. The harness checks the file limit, per-user process limit, PID and task ceilings, ephemeral port range, backlog, available RAM and visible cgroup v2 limits. A small backlog is reported as a risk because the parent can drain it while connections arrive.

## Reading the metrics

- Target is the requested thread count. Created counts successful pthread_create calls. Established counts successful connect calls. Client peak tracks overlapping connected descriptors. Server peak counts registered children before reaping. Total connections accumulates all admitted sessions since boot.
- Planned is target times requests per thread. Race fixes the second factor at one. Sent counts complete send_all operations. Completed counts full CRC-valid responses. A business rejection is complete. The separate INSUFFICIENT_STOCK counter verifies the race reason.
- Failed equals sent minus completed plus completed replies outside SUCCESS and codes 2–7. A missing send or failed connection can reduce completion without increasing Failed. The harness also requires all planned requests to complete.
- Success rate is successful divided by planned. Average and maximum latency cover complete exchanges from the start of sending through checksum verification, in milliseconds.
- Throughput is completed divided by the time from gate release to the last worker's finish timestamp. Total execution time also covers setup, connection attempts, joins and aggregation through reporting. The C timings use CLOCK_MONOTONIC.
- Every species must satisfy `stock + held = initial stock`. All reported totals must be nonnegative. The check `total_balance + sum(held × price) = 100000000` covers both cash and purchases. Complete mixed cycles restore the initial cash. The race also checks all 100 individual balances.

## Scope of the evidence

The suite does not inject a failed fork, a failed pthread_create, a SIGKILL while holding the mutex or a network partition. The normal SIGINT path, idle timeout, capacity refusal, failed connects and peer disconnects are exercised. The shared mapping is inherited after fork, so the optional shm_open_existing helper is compiled but unused in these paths. Team contributions, publication and [runtime screenshots](demo.md) require separate evidence.
