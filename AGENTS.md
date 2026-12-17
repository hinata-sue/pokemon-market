# Project rules

- Build a Linux C11 teaching project. Keep each function explainable in two minutes. Use English identifiers and terminal text, Traditional Chinese comments for design decisions, resource ownership and system calls.
- Member A owns `client/client.c`, B owns `server/server.c`, C owns `protocol/protocol.{c,h}`, D owns `library/common.{c,h}`. Both executables link both independent archives. Keep business rules out of the libraries.
- Preserve blocking IPv4 TCP, one pthread per client socket, a condition-variable start gate, fork per connection, one POSIX shared mapping and one process-shared mutex. Validate and update atomically. Never perform network I/O under the mutex.
- Use no frameworks, extra services, event loops, process pools, external C dependencies or permanent machine changes. Keep the wire format stable.
- Use `make clean && make`, `make test`, then `make benchmark`. Run larger targets only through their resource checks. Use Python 3 standard library tests with bounded waits and guaranteed cleanup.
- Keep documentation, diagrams, commands and recorded results synchronized. Commit raw evidence under `docs/results/`. Distinguish blocked runs from failures. Never fabricate performance, screenshots, authors or commits.
