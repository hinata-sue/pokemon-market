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

The client selects one mode. Interactive users keep one socket open. Stress workers connect before waiting on the gate. The parent hands each accepted socket to its own child by inheritance. The parent closes its copy and the child closes the listener. Only the parent tracks PIDs and owns the shared memory name. Both libraries are linked into each executable. Neither library calls the other.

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
  Note over W: wait for gate in stress mode
  W->>C: encoded request
  C->>C: recv_all header, bound length, read body, verify CRC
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

The diagram shows a successful admission. TCP may queue an established socket before the application reaches `accept`. The start gate measures client-side overlap. Server child counts and peak counters are independent evidence. A full server replies with opcode 0 before reading a request. A failed fork closes the accepted fd, logs the error and leaves the parent running.

## Shared memory and mutex

```mermaid
flowchart TB
  P["Parent: start_child / reap"] --> L
  C["Child: process_request"] --> L
  subgraph S["Shared at /pokemon_trading_PARENT_PID"]
    L["mutex: PTHREAD_PROCESS_SHARED"] --> R["players[10000]: balance and inventory[5]"]
    L --> K["stock[5]"]
    L --> T["counters: requests, trades and connections"]
  end
  R --> V["Child-local Snapshot"]
  K --> V
  T --> V
  V --> F["format_body and reply after unlock"]
```

Before any fork, `shm_create` creates an exclusive object with mode 0600, sizes it and maps it with MAP_SHARED. New bytes are zero. `initialize` sets 10,000 balances, five stocks and the mutex attribute. Prices, IDs and names are immutable constants. The parent locks across fork and registration so the first request cannot observe an unregistered child. Only the parent unlocks this acquisition. The child takes its own lock when processing a complete frame.

`trade_locked` checks the kind, quantity, arithmetic limits, available money, stock or personal holdings. Player bounds are checked by its caller inside the same lock. No write precedes the last check. A failed trade leaves all assets intact. A successful trade moves a fixed value between cash and holdings. A STATS snapshot sums all players in the same critical section as its stock and counter reads. Only local copies are used for formatting and sending.

## Design Rationale

Blocking I/O makes each connection easy to follow. In a blocking prefork design, each long-lived connection occupies one worker. A hundred simultaneous sessions would still require a hundred workers. Forking on demand keeps the parent small and avoids a dispatcher and idle worker pool. It costs a fork per admission. A single shared lock makes cross-player stock changes and snapshots easy to audit. The cost is serialization, especially the full STATS scan.

The client uses one condition for progress reports to the main thread and another for releasing workers. A fixed barrier could wait forever after partial creation or connection failure. The main thread only expects reports from created threads. Workers account locally, and the main thread merges after join. The only mandatory C callbacks are POSIX thread entry and signal handling.

## Shutdown and limitations

Handlers only set flags. SIGPIPE is ignored. Blocking calls handle EINTR, and a one-second listening timeout bounds the gap between checking a flag and calling accept. A child stops on EOF, idle timeout, a fatal framing error, successful QUIT or termination. Parent shutdown closes the listener, signals known children with SIGTERM, polls waitpid for at most five seconds, then sends SIGKILL to survivors and waits. After all users leave, the parent destroys the mutex, unmaps and unlinks.

The mutex is non-robust. An external SIGKILL while holding it can strand other processes, including the parent. Orderly shutdown cannot repair an already abandoned lock. A killed parent can leave a shared memory name behind. There is no persistence, rollback after crashes, authentication or retry deduplication. Atomicity and consistency apply during normal operation. A lost reply can hide an already committed trade. Restart resets all data. This system does not implement full ACID.

Scaling also depends on process and file limits, kernel task memory, thread stacks, backlog, ephemeral ports and scheduling. The parent retains one PID per child. Reaping uses a linear scan. CPU time for CRC and context switches grows with work. No test extrapolates capacity from a smaller run.
