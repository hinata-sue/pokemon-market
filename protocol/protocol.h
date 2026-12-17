#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#define HEADER_SIZE 12
#define MAX_PAYLOAD 4096
#define MAX_PACKET (HEADER_SIZE + MAX_PAYLOAD)
#define DEFAULT_PORT 8080

enum Opcode { LIST = 1, BALANCE, INVENTORY, BUY, SELL, STATS, QUIT };
enum Status {
    SUCCESS, INVALID_REQUEST, INVALID_PLAYER, INVALID_POKEMON, INVALID_QUANTITY,
    INSUFFICIENT_BALANCE, INSUFFICIENT_STOCK, INSUFFICIENT_INVENTORY,
    INVALID_CHECKSUM, INTERNAL_ERROR, SERVER_BUSY
};

typedef struct {
    uint32_t length;
    uint16_t opcode;
    uint16_t status;
    uint32_t crc;
} Header;

uint32_t crc32_bytes(const uint8_t *bytes, size_t count);
size_t encode_packet(uint8_t *packet, uint16_t opcode, uint16_t status, const char *body);
Header decode_header(const uint8_t *packet);
int checksum_ok(uint8_t *packet, Header h);
void xor_body(uint8_t *body, size_t length);
const char *status_name(unsigned status);
int parse_field(const char **cursor, const char *key, int last, int *value);

#endif
