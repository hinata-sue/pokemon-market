# High-Concurrency Pokémon Trading System

A Linux systems programming project in C11. Players buy and sell five fixed-price species through a custom TCP protocol. The command-line client can also coordinate concurrent workloads, measure latency and throughput, and test a race for the last unit.

The [regression transcript](docs/results/wsl2/test.txt) covers 15 scenarios on Ubuntu x86-64 under WSL2. See the [run summary](docs/results/wsl2/runs.tsv) and [verification report](docs/testing.md) for repeat counts, sanitizer checks and the scope of the evidence.

## Features and architecture

- Interactive market, balance, inventory, buy, sell, statistics and exit commands. Players 1–10000 start with 10000 units each and no holdings. The default stock is 100 per species.
- Each stress worker completes a warm-up LIST on its socket before waiting at the condition-variable gate. The client aggregates workload metrics after joining workers.
- One parent accepts connections and forks one child per admitted socket. Children inherit one POSIX shared mapping. One robust process-shared mutex protects trades, snapshots and a single undo record.
- A 12-byte binary header carries length, opcode, status and CRC-32. Request bodies are strict ASCII and are XOR-encrypted on the wire.
- The interactive client sends a heartbeat while waiting for input. With `--save FILE` the server keeps balances, holdings and stock across restarts. Both executables use two static libraries and blocking IPv4 I/O.

Read [architecture and rationale](docs/architecture.md), [protocol and hex examples](docs/protocol.md), [demo instructions in Traditional Chinese](docs/demo.md) and the [oral exam guide in Traditional Chinese](docs/learning.md).

## Team responsibilities

Member names are **pending**. The labels describe module ownership for the course. They make no claims about authorship or Git history.

| Member | Module | Files | Responsibility |
|---|---|---|---|
| A | Client | `client/client.c` | CLI, pthread lifecycle, start gate, metrics |
| B | Server | `server/server.c` | Admission, child lifecycle, shared state, trading and shutdown |
| C | Protocol | `protocol/protocol.c`, `protocol/protocol.h` | Wire encoding, checksum, status and field syntax |
| D | Library | `library/common.c`, `library/common.h` | Sockets, complete I/O, timeouts, shared mapping, error reporting |

## Repository structure

```text
pokemon-trading-system/
├── AGENTS.md  README.md  Makefile  .gitignore
├── client/client.c
├── server/server.c
├── protocol/protocol.c  protocol.h
├── library/common.c  common.h
├── tests/test_all.py
├── docs/
│   ├── architecture.md  protocol.md  testing.md  demo.md  learning.md
│   └── results/     regression and benchmark evidence
└── build/           generated, ignored
    ├── server  client  libprotocol.a  libcommon.a
    └── obj/         objects and .d dependencies
```

## Environment and build

Use Linux or WSL2 Ubuntu with GCC, GNU Make, binutils, POSIX threads, Python 3.9 or newer, mounted /proc and /dev/shm. Python uses only the standard library. No external C package is needed. For WSL2, extract the source on the Linux filesystem. Run commands from this directory.

```sh
make clean && make
```

The Makefile uses C11, `-Wall -Wextra -pthread -D_POSIX_C_SOURCE=200809L -MMD -MP` and links pthread and librt. Header edits rebuild dependent objects. Use `make clean` to remove generated binaries, dependency files and the transient CRC test executable.

## Run

Open two terminals. In the first, wait for READY before connecting. Press Ctrl+C there for graceful shutdown.

```sh
./build/server --port 8080
```

In the second, run the interactive client. Enter 4, 25, 1 on separate lines to buy one Pikachu. Use 2 and 3 to inspect assets, then 5, 25, 1 to sell it back. Enter 7 to disconnect.

```sh
./build/client --interactive --host 127.0.0.1 --port 8080 --player 1
./build/client --stress --threads 100 --requests 100 --workload mixed
```

Server options are `--port P` (8080, 0 selects an ephemeral port), `--stock N` (100, nonnegative), `--idle-timeout SEC` (30), `--max-clients N` (2000) and `--save FILE` (off). The two before `--save` must be positive. With `--save`, an existing file is loaded at startup, a corrupt file stops the server instead of being overwritten, and the state is written through `FILE.tmp` and an atomic rename on graceful shutdown. The interactive client also accepts `--heartbeat SEC` (10). The client accepts dotted IPv4 addresses and defaults to 127.0.0.1 and port 8080. Stress threads range from 1 to 10000. Mixed mode cycles LIST, BALANCE, BUY and SELL. A partial cycle can leave holdings. The server still checks every sell if a buy was rejected.

For a manual race, restart the server with `./build/server --stock 1` first. Then run the command below. Race mode always sends one BUY per connected thread and defaults to ID 25, even if a different request count was supplied.

```sh
./build/client --stress --threads 100 --workload race --pokemon 25
```

## Tests and benchmarks

Each target manages fresh servers. The harness overwrites the matching benchmark file directly under `docs/results/`. Save earlier logs before rerunning. The recorded WSL2 series is kept separately in `docs/results/wsl2/`. Capture a new test transcript with `make test > test-local.txt 2>&1`.

```sh
make test
make benchmark
make benchmark-heavy
make benchmark-extreme
make benchmark-million
```

| Target | Connections × requests per thread | Purpose |
|---|---:|---|
| test | Includes 100 × 100 | Clean build, integration, race, cleanup and baseline |
| benchmark | 100 × 100 | Required concurrency and conservation |
| benchmark-heavy | 1000 × 100 | Advanced concurrency |
| benchmark-extreme | 10000 × 100 | Experimental concurrency |
| benchmark-million | 100 × 10000 | Sustained traffic |

Run large targets individually on a suitable machine. Preflight may return BLOCKED and a nonzero exit code without starting the workload. No kernel changes or privileged commands are needed. To reproduce one scenario after building, use `python3 tests/test_all.py race` or `python3 tests/test_all.py security`.

Concurrency is judged by the server's locked `peak_connections`. The PPid scan is a diagnostic sample. Each ready worker has received a successful LIST reply. With one final STATS, the server counts 10,101 requests for 100 × 100 and 101,001 for 1,000 × 100. The client measures only the 10,000 or 100,000 workload requests.

`Unsent Requests` equals planned minus fully sent. `Failed Requests` equals fully sent minus successes and business rejections. The client reports mean, p95, p99 and maximum latency over completed workload exchanges.

For evidence of transaction integrity, use the mixed benchmark's trade counts and conservation checks. Each species must satisfy `stock + held = initial stock`, and cash plus the value of all holdings must stay at 100,000,000. The last-unit race checks the outcome for one stock unit. In a [separate experiment](docs/results/wsl2/control.txt), a temporary copy without the lock in `process_request` lost request counts and violated stock conservation in all five trials. See [how the results were checked](docs/testing.md#lock-control).

## Security, reliability and known limitations

Use a trusted isolated network. The server binds all IPv4 interfaces. Anyone with access can specify any player ID. CRC-32 detects accidental corruption and offers no authentication or protection against deliberate checksum recomputation. Bodies are XOR-encrypted with a fixed key, which avoids plaintext on the wire but is not real confidentiality, because the key is in the source. Length checks precede body reads. Oversize and checksum errors close the session. A busy server returns SERVER_BUSY before reading a request.

The server allows one idle interval for the first byte and one fixed interval for the whole frame starting at that byte. Both default to 30 seconds. While waiting for keyboard input, the interactive client sends a silent LIST every 10 seconds as a heartbeat, so an idle user stays connected. If the connection still closes, the client reconnects when it detects closure before sending a command. It never replays a submitted trade. A lost response can hide a committed trade, so check balance and inventory before trying again.

After a lock owner dies, the next owner rolls back any unfinished trade before marking the mutex consistent. On graceful shutdown the server attempts to finish pending replies. When the parent dies, Linux signals the children to stop. A killed parent can leave the shared memory name behind. Without `--save`, all data resets on restart; with it, only a graceful shutdown writes the file, so trades after the last save are lost if the parent is killed. The process-per-connection design, single mutex, full STATS scans, thread stacks and OS limits bound scaling. See [design tradeoffs](docs/architecture.md).

## Requirement Traceability Table

Evidence refers to the included Linux runs. The demo guide lists screenshots still to be captured by the team.

| Requirement | Module | File | Key function or target | Test | Evidence |
|---|---|---|---|---|---|
| Multithreaded client, ≥100 concurrent | A | client/client.c | worker_main, open_gate | benchmark | [Client readiness and server peak](docs/results/wsl2/benchmark.txt) |
| Latency and throughput | A | client/client.c | seconds, exchange, report | benchmark, heavy | [Measured timings](docs/results/wsl2/benchmark-heavy.txt) |
| Multiprocess server | B | server/server.c | start_child, reap | benchmark | [PPid sample](docs/results/wsl2/benchmark.txt) |
| POSIX IPC | B, D | server/server.c, library/common.c | initialize, shm_create, shm_destroy | race, cleanup | [Shared stock, balance checks and absence after exit](docs/results/wsl2/test.txt) |
| Lock and transaction integrity | B | server/server.c | lock_state, process_request, trade_locked | business, owner_death, benchmark | [Forced rollback](docs/results/wsl2/test.txt) and [asset conservation](docs/results/wsl2/benchmark.txt) |
| Custom TCP protocol | C, D | protocol/protocol.c, library/common.c | encode_packet, decode_header, recv_all | protocol, robustness | [Independent byte-stream tests](docs/results/wsl2/test.txt) |
| Two static libraries | C, D | Makefile, protocol/, library/ | ar rcs, build/server, build/client | build | [Both link commands](docs/results/wsl2/test.txt) |
| CRC integrity | C | protocol/protocol.c | crc32_bytes, checksum_ok | protocol, security | [Vector and corruption tests](docs/results/wsl2/test.txt) |
| XOR encryption | C | protocol/protocol.c | xor_body, encode_packet | protocol | Wire bytes checked for plaintext in the protocol scenario |
| Heartbeat | A | client/client.c | heartbeat, wait_for_input | heartbeat | 3.5 s idle against a 2 s timeout without reconnecting |
| Persistence | B | server/server.c | load_state, save_state | persistence | Save, restart, restore and corrupt-file refusal |
| Timeout and shutdown | A, B, D | client/client.c, server/server.c, library/common.c | menu, recv_all, reply, stop_children | slow_frame, idle_cli, shutdown_load | [Frame deadline, reconnect and SIGINT checks](docs/results/wsl2/test.txt) |
| Makefile and documentation | A–D | Makefile, docs/ | test, benchmark | clean build and suite | [Transcript](docs/results/wsl2/test.txt), [demo checklist](docs/demo.md) |
| Four members, GitHub and screenshots | A–D | README.md, docs/demo.md | Team workflow | Manual | Names, individual work, remote publication and screenshots pending |
