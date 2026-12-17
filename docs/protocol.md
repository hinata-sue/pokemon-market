# Trading wire protocol

Use a persistent TCP/IPv4 socket, normally port 8080. Send a request, receive its response and repeat. The server processes pipelined frames in order. Each frame is a 12-byte binary header followed by exactly N ASCII bytes. There is no terminator, padding or line delimiter between frames.

| Offset | Bytes | Unsigned network-order field |
|---:|---:|---|
| 0 | 4 | payload_length N, from 0 through 4096 |
| 4 | 2 | opcode |
| 6 | 2 | status, zero in requests |
| 8 | 4 | crc32 |
| 12 | N | body |

Use big-endian integers. Read exactly 12 bytes even when TCP fragments the header. Decode and bound N before reading the body. Read exactly N bytes, including any specified LF bytes. Compute CRC over the received header with bytes 8 through 11 zeroed, followed by the exact body. Compare with the received checksum before interpreting text. Preserve subsequent bytes for the next frame. Never transmit a native struct.

CRC-32 follows IEEE 802.3 with reflected polynomial `0xEDB88320`, initial value `0xFFFFFFFF` and final XOR `0xFFFFFFFF`. The check value for ASCII `123456789` is `0xCBF43926`. Python's `zlib.crc32(header_with_zero_crc + body)` gives the same unsigned result. CRC detects accidental corruption. It provides neither encryption nor authentication. An attacker can modify a request and recompute its checksum.

### XOR body encryption

Every body, in both directions, is XOR-encrypted before sending: byte i is XORed with byte `i % 7` of the ASCII key `pokemon`. Applying the same operation again restores the text, so `xor_body` in protocol.c both encrypts and decrypts. The sender encrypts first and then computes the CRC over the encrypted bytes; the receiver verifies the CRC first and decrypts afterwards. The header is never encrypted. This only prevents plaintext on the wire. The key is fixed and public in the source, so it is not real security; TLS or AES would be needed for that. The command tables below show bodies after decryption.

## Example requests

A LIST frame with no payload occupies 12 bytes.

```text
00 00 00 00 00 01 00 00 dd a2 cd db
```

BALANCE with the 11-byte payload `player_id=1` occupies 23 bytes. On the wire the body is encrypted, so it no longer reads as `player_id=1`.

```text
00 00 00 0b 00 02 00 00 a1 4e 97 99
00 03 0a 1c 08 1d 31 19 0b 56 54
```

An independent encoder and a complete receive loop are in [test_all.py](../tests/test_all.py), functions `packet`, `read_exact` and `response`.

## Commands and successful bodies

Keys are case sensitive. Separate fields by exactly one ASCII space in the listed order. Use decimal digits, with no surrounding whitespace, plus sign, extra field or NUL. Leading zeros are read in base 10. A leading minus is parsed on integers so that out-of-range values can be rejected. IDs and quantities parse as signed C int. Numeric player IDs outside 1–10000 produce INVALID_PLAYER. Unknown numeric species produce INVALID_POKEMON. Missing or malformed ID fields produce INVALID_REQUEST. A nonnumeric or unrepresentable quantity produces INVALID_QUANTITY. Extra characters after a parsed number are a format error. Quantities must be 1–100 inclusive.

Each success has status 0 and echoes the request opcode. The client checks that echo, including for the initial stress LIST. A mismatched success ends the session. Examples show independent requests or a fresh account as indicated. Empty means zero bytes.

| Opcode | Command | Request | Success |
|---:|---|---|---|
| 1 | LIST | Empty | Market lines below |
| 2 | BALANCE | `player_id=1` | `player_id=1 balance=10000` |
| 3 | INVENTORY | `player_id=1` | `player_id=1 p1=0 p4=0 p7=0 p25=1 p133=0` after BUY |
| 4 | BUY | `player_id=1 pokemon_id=25 quantity=1` | `pokemon_id=25 quantity=1 balance=9400` |
| 5 | SELL | `player_id=1 pokemon_id=25 quantity=1` | `pokemon_id=25 quantity=1 balance=10000` after SELL |
| 6 | STATS | Empty | Statistics lines below |
| 7 | QUIT | Empty | Empty, then EOF |

LIST returns five lines, each ending with LF (0x0a). This is the default fresh market. Prices are identical for buying and selling. Stock is shared by all players. Initial inventory is zero for every player. Each starts with 10000 monetary units.

```text
id=1 name=Bulbasaur price=300 stock=100
id=4 name=Charmander price=500 stock=100
id=7 name=Squirtle price=400 stock=100
id=25 name=Pikachu price=600 stock=100
id=133 name=Eevee price=800 stock=100
```

STATS returns one `key=decimal` per line, including a final LF. Keys appear in this order.

- `total_requests` counts complete in-bounds, checksum-valid frames that enter processing, including malformed commands, each stress worker's warm-up LIST and this STATS request. On a fresh server a completed N-worker run of M requests each followed by one STATS gives `N × (M + 1) + 1`. For example, 100 × 100 yields 10,101 and 1,000 × 100 yields 101,001.
- `successful_trades` counts committed BUY and SELL operations. `rejected_trades` counts those opcodes returning 2–7.
- `active_connections` counts registered, unreaped children. `peak_connections` is their high-water mark. `total_connections` counts successful forks since startup, including the observer. A busy refusal creates no child.
- `total_balance` is the sum over every player.
- For each ID in order 1, 4, 7, 25, 133, read `stock_<id>`, then `held_<id>`. These denote available units and units held by all players. For example, a purchase of one Pikachu from the default fresh market yields `stock_25=99` and `held_25=1`.

The complete snapshot is taken under one robust process-shared lock. If a child dies during a trade, recovery restores any pending changes before the next snapshot. The interrupted frame can count as a request even when the trade was rolled back. All other single-line bodies omit LF. Without `--save`, no operation persists across server restarts. With `--save FILE`, balances, holdings and stock are written on graceful shutdown and restored at the next start; counters start from zero.

The interactive client sends a silent LIST as a heartbeat every 10 seconds (`--heartbeat SEC`) while it waits for keyboard input, so an idle user is not disconnected by the server's idle timeout.

## Status and recovery

Errors carry exactly `error=<STATUS_NAME>`, for example `error=INVALID_CHECKSUM`. Request errors echo the opcode, including unknown values. The one pre-request exception is SERVER_BUSY, sent with opcode 0 because no request has been read.

| Status | Name | Meaning and socket action |
|---:|---|---|
| 0 | SUCCESS | Continue unless QUIT |
| 1 | INVALID_REQUEST | Length above 4096 closes immediately after reply. Unknown opcode, nonzero request status or invalid syntax keeps the stream open |
| 2 | INVALID_PLAYER | Out-of-range player, continue |
| 3 | INVALID_POKEMON | Species absent, continue |
| 4 | INVALID_QUANTITY | Invalid quantity, continue |
| 5 | INSUFFICIENT_BALANCE | BUY exceeds funds, continue |
| 6 | INSUFFICIENT_STOCK | BUY exceeds stock, continue |
| 7 | INSUFFICIENT_INVENTORY | SELL exceeds holdings, continue |
| 8 | INVALID_CHECKSUM | Read declared body, reply and close because the length might be corrupt |
| 9 | INTERNAL_ERROR | Arithmetic safety check failed, continue |
| 10 | SERVER_BUSY | Server at capacity, close |

Statuses 2–7 are business rejections. Other nonzero statuses are protocol or server errors. When both money and stock are insufficient, BUY checks money first. Rejected requests leave assets unchanged.

The server waits up to `--idle-timeout` seconds for the next frame to start (default 30). Once it receives the first byte, one CLOCK_MONOTONIC deadline of the same duration covers the remaining header and body. Additional bytes cannot extend it. EOF or expiry ends the session without processing an incomplete frame. The client applies the same framing rule to responses with 30 seconds in interactive mode and 15 in stress mode.

During shutdown the server attempts to finish replies for processed requests, subject to the socket send timeout and the parent's five-second grace period. The interactive client can reconnect before a new command when EOF is already visible. It never automatically repeats a submitted BUY or SELL. Check assets after a lost reply because a completed trade may already have taken effect.
