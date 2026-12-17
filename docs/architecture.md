# Architecture

## Overall architecture

```mermaid
flowchart LR
  subgraph Client
    M["main / stress"] --> G["mutex + gate and changed conditions"]
    G --> W["worker_main × N"]
    M --> I["menu"]
  end
  W -->|TCP per thread| L["parent / accept"]
  I -->|TCP| L
  L -->|fork| C["child / serve × accepted connections"]
  L -->|waitpid| P["parent PID array and child_count"]
  L -->|connection counters| S[("POSIX shared memory")]
  C -->|process_request| S
  W -.-> A["libprotocol.a"]
  C -.-> A
  W -.-> B["libcommon.a"]
  C -.-> B
```

The interactive client keeps one socket open. Before each command it peeks for a pending EOF or socket error without consuming data. A detected closure triggers a fresh connection. An error after the send begins ends the session without replay. Each stress worker owns one socket and a private range of latency samples.

The parent hands each accepted socket to its own child by inheritance. The parent closes its copy and the child closes the listener. Only the parent tracks PIDs and owns the shared memory name. Both libraries are linked into each executable. Neither library calls the other. Both programs use common's timestamped log messages with process ID and severity.

## Request sequence

```mermaid
sequenceDiagram
  participant W as Client worker
  participant P as Parent
  participant C as Child
  participant S as Shared state
  W->>P: TCP connect
  P->>S: lock_state
  P->>C: fork with accepted fd
  P->>S: register connection, update peak, unlock_state
  C->>C: arm parent death signal and check parent PID
  opt stress mode
    W->>C: warm-up LIST
    C->>S: count request and snapshot under lock
    C-->>W: LIST success
    Note over W: report ready, wait for gate
  end
  W->>C: encoded request
  C->>C: read header and bounded body by one deadline, verify CRC
  alt bad length or CRC
    C-->>W: error and close
  else complete packet
    C->>C: parse_request
    C->>S: lock_state
    C->>S: count, validate, trade or copy snapshot
    C->>S: unlock_state
    C->>C: format_body or error
    C-->>W: reply with CRC
  end
  Note over C: loop until QUIT, timeout, shutdown or disconnect
  C->>C: close, munmap, _exit
  P->>P: SIGCHLD flag then waitpid
  P->>S: decrement active under mutex
```

TCP may queue an established socket before the parent reaches `accept`. A successful LIST confirms that a child has already handled a request. The client verifies the CRC and checks that a success response echoes the requested opcode. A failed warm-up closes the socket and signals failure to the gate. The server counts each processed LIST, while the client discards its separate metrics. Tests use `peak_connections` as the concurrency criterion. A PPid scan can miss short-lived children or combine observations from different times.

A full server replies with opcode 0 before reading a request. A failed fork closes the accepted fd and logs the error. Transient accept errors such as EMFILE, ENFILE, ENOBUFS, ENOMEM and EPROTO produce a warning and a 100 ms pause before retry. A signal can interrupt the pause. Unexpected errors still terminate the accept loop.

## Shared memory and mutex

```mermaid
flowchart TB
  P["Parent: start_child / reap"] --> L
  C["Child: process_request"] --> L
  subgraph S["Shared at /pokemon_trading_PARENT_PID"]
    L["robust process-shared mutex"] --> R["players[10000]: balance and inventory[5]"]
    L --> U["undo: valid flag, player, stock entry, trade count"]
    L --> K["stock[5]"]
    L --> T["counters: requests, trades and connections"]
  end
  R --> V["Child-local Snapshot"]
  K --> V
  T --> V
  V --> F["format_body and reply after unlock"]
```

Before any fork, `shm_create` creates an exclusive object with mode 0600, sizes it and maps it with MAP_SHARED. New bytes are zero. `initialize` sets 10,000 balances, five stocks and the mutex attribute. Prices, IDs and names are immutable constants. The parent locks across fork and registration so the first request cannot observe an unregistered child. Only the parent unlocks this acquisition. The child takes its own lock when processing a complete frame.

`trade_locked` checks the kind, quantity, arithmetic limits, available money, stock or personal holdings. Player bounds are checked by its caller inside the same lock. A failed trade leaves all assets intact. A STATS snapshot sums all players in the same critical section as its stock and counter reads. Only local copies are used for formatting and sending.

### Owner death and commit

With the default non-robust mutex, a killed owner could leave both request handling and shutdown blocked indefinitely. The mutex now has both `PTHREAD_PROCESS_SHARED` and `PTHREAD_MUTEX_ROBUST` set. Linux reports owner death, and application code repairs the shared fields. One undo slot suffices because only one trade can hold the lock. Startup checks that the C11 atomic flag is lock-free.

1. After validation, save the affected player, the stock index and quantity, and the old successful trade count. Publish the valid flag with release ordering. A fence keeps asset writes after publication.
2. Apply the balance, inventory, stock and success count changes. Clearing the flag with release ordering commits the trade.
3. On `EOWNERDEAD`, the new owner reads the flag with acquire ordering. If set, it restores the saved values before clearing the flag. Restarting that restoration produces the same result even if a second owner dies. With no pending trade, for example during STATS, the assets need no repair. Only then does the owner call `pthread_mutex_consistent`.

The request counter records entry into request processing, so an interrupted trade can count as a request without counting as a success. A committed trade survives a child crash while the parent continues running.

## Design Rationale

Fork per connection gives each blocking session its own execution context, inherited socket and shared mapping. The parent only admits connections and reaps children. A prefork pool saves startup work per connection, but each idle session still occupies one worker. A hundred simultaneous sessions would require a pool of at least a hundred workers. A master-worker dispatcher with existing workers would also need to assign sessions, pass descriptors and track availability. On-demand fork avoids that coordination and idle pool capacity. The cost is a fork per admission, additional process memory and scheduling overhead. A single shared lock makes cross-player stock changes and snapshots easy to audit. It serializes both trades and the full STATS scan.

The client uses one condition for progress reports to the main thread and another for releasing workers. A fixed barrier could wait forever after partial creation or connection failure. The main thread only expects reports from created threads. After joining each worker it compacts completed samples in worker order, then sorts all completed latencies to calculate nearest-rank p95 and p99. The sample array reserves one double per planned request.

## Shutdown and limitations

Handlers only set flags. SIGPIPE is ignored. Blocking calls handle EINTR, and a one-second listening timeout bounds the gap between checking a flag and calling accept. Each frame starts with an idle wait. After the first bytes arrive, `recv_all` recomputes the remaining socket timeout from one CLOCK_MONOTONIC deadline across header and body. EOF, expiry, a fatal framing error, successful QUIT or termination ends the session.

On shutdown the parent closes the listener, sends SIGTERM, polls waitpid for up to five seconds, then sends SIGKILL to survivors and waits. Children stop reading new requests. A reply already owed uses `send_all(..., NULL)` so the stop flag cannot cancel it. Socket send timeouts and forced termination still apply. The parent takes the lock one last time for recovery and prints the final request count before destroying the mutex, unmapping and unlinking.

Each child arms Linux `PR_SET_PDEATHSIG` with SIGTERM and compares `getppid()` with the PID saved before fork. This covers the gap before notification was armed. SIGKILL of the parent can still leave the shared memory name behind. The undo slot is volatile. Restart resets all data. A lost reply can hide a committed trade and the protocol has no retry deduplication.

Scaling also depends on process and file limits, kernel task memory, thread stacks, backlog, ephemeral ports and scheduling. The parent retains one PID per child. Reaping uses a linear scan. CPU time for CRC and context switches grows with work. No test extrapolates capacity from a smaller run.
