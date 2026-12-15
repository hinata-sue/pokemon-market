# High-Concurrency Pokémon Trading System

A Linux systems programming project in C11. Players buy and sell five fixed-price species through a custom TCP protocol. The command-line client can also coordinate concurrent workloads, measure latency and throughput, and test a race for the last unit.

The [regression log](docs/results/test.txt) records 11 passing scenarios with zero compiler warnings. The [100-connection](docs/results/benchmark.txt) and [1,000-connection](docs/results/benchmark-heavy.txt) runs reached their respective targets on an emulated Debian i686 guest. The [10,000-connection attempt](docs/results/benchmark-extreme.txt) was blocked by resource checks. See [testing and limitations](docs/testing.md) for full measurements, including the separate [million-request run](docs/results/benchmark-million.txt).

## Features and architecture

- Interactive market, balance, inventory, buy, sell, statistics and exit commands. Players 1–10000 start with 10000 units each and no holdings. The default stock is 100 per species.
- Each stress worker opens one TCP socket. Workers wait at a condition-variable gate, issue ordered requests and collect local metrics. The client merges them after join.
- One parent accepts connections and forks one child per admitted socket. Children inherit a POSIX shared mapping. One process-shared mutex protects trades and snapshots.
- A 12-byte binary header carries length, opcode, status and CRC-32. Request bodies are strict ASCII. Both executables use two static libraries and blocking IPv4 I/O.

Read [architecture and rationale](docs/architecture.md), [protocol and hex examples](docs/protocol.md), [demo instructions in Traditional Chinese](docs/demo.md) and the [oral exam guide in Traditional Chinese](docs/learning.md).

## Team responsibilities

The labels describe module ownership for the course. They make no claims about authorship or Git history.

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
│   └── results/     test.txt and four benchmark logs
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

Server options are `--port P` (8080, 0 selects an ephemeral port), `--stock N` (100, nonnegative), `--idle-timeout SEC` (30) and `--max-clients N` (2000). The last two must be positive. The client accepts dotted IPv4 addresses and defaults to 127.0.0.1 and port 8080. Stress threads range from 1 to 10000. Mixed mode cycles LIST, BALANCE, BUY and SELL. A partial cycle can leave holdings. The server still checks every sell if a buy was rejected.

For a manual race, restart the server with `./build/server --stock 1` first. Then run the command below. Race mode always sends one BUY per connected thread and defaults to ID 25, even if a different request count was supplied.

```sh
./build/client --stress --threads 100 --workload race --pokemon 25
```

## Tests and benchmarks

Each target manages its own fresh servers. No manual server is required. Save any earlier logs you want to keep before rerunning. The harness overwrites the matching benchmark file. The delivered test transcript was captured with `make test > docs/results/test.txt 2>&1`.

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

## Security, reliability and known limitations

Use a trusted isolated network. The server binds all IPv4 interfaces. Anyone with access can specify any player ID. CRC-32 detects accidental corruption and offers no confidentiality, authentication or protection against deliberate checksum recomputation. Length checks precede reads. Invalid assets are rejected before mutation. Oversize and checksum errors close the session. Timeouts bound individual socket operations. A busy server returns SERVER_BUSY before reading a request.

Memory is reset on every launch. The normal execution guarantees are atomic updates and consistent snapshots. There is no persistence or full ACID recovery. A SIGKILL while holding the non-robust mutex can leave the server stuck. A lost response can hide a committed trade. The process-per-connection design, single mutex, full STATS scans, thread stacks and OS limits bound scaling. See [design tradeoffs](docs/architecture.md).

## Requirement Traceability Table

Evidence refers to the included Linux runs. The demo guide lists screenshots still to be captured by the team.

| Requirement | Module | File | Key function or target | Test | Evidence |
|---|---|---|---|---|---|
| Multithreaded client, ≥100 concurrent | A | client/client.c | worker_main, open_gate | benchmark | [100 client peak, 100 PPid and 100 server peak](docs/results/benchmark.txt) |
| Latency and throughput | A | client/client.c | seconds, exchange, report | benchmark, heavy | [Measured timings](docs/results/benchmark-heavy.txt) |
| Multiprocess server | B | server/server.c | start_child, reap | benchmark | [PPid sample](docs/results/benchmark.txt) |
| POSIX IPC | B, D | server/server.c, library/common.c | initialize, shm_create, shm_destroy | race, cleanup | [Shared stock, balance checks and absence after exit](docs/results/test.txt) |
| Lock and transaction integrity | B | server/server.c | process_request, trade_locked | business, race, benchmark | [One winner and 99 stock rejections](docs/results/test.txt) |
| Custom TCP protocol | C, D | protocol/protocol.c, library/common.c | encode_packet, decode_header, recv_all | protocol, robustness | [Independent byte-stream tests](docs/results/test.txt) |
| Two static libraries | C, D | Makefile, protocol/, library/ | ar rcs, build/server, build/client | build | [Both link commands](docs/results/test.txt) |
| CRC integrity | C | protocol/protocol.c | crc32_bytes, checksum_ok | protocol, security | [Vector and corruption tests](docs/results/test.txt) |
| Timeout and shutdown | B, D | server/server.c, library/common.c | stop_children, set_socket_timeout | reliability, capacity | [Idle EOF, SIGINT and cleanup checks](docs/results/test.txt) |
| Makefile and documentation | A–D | Makefile, docs/ | test, benchmark | clean build and suite | [Transcript](docs/results/test.txt), [demo checklist](docs/demo.md) |
| Four members, GitHub and screenshots | A–D | README.md, docs/demo.md | Team workflow | Manual | Names, individual work, remote publication and screenshots pending |
