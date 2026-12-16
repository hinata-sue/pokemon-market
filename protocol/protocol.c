#include "protocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

uint32_t crc32_bytes(const uint8_t *bytes, size_t count)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < count; i++) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; bit++) {
            if (crc & 1)
                crc = (crc >> 1) ^ 0xEDB88320u;
            else
                crc >>= 1;
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

size_t encode_packet(uint8_t *packet, uint16_t opcode, uint16_t status, const char *body)
{
    size_t length = strlen(body);
    if (length > MAX_PAYLOAD)
        return 0;

    // 逐欄複製，避免結構填充與未對齊的記憶體存取。
    uint32_t len = htonl(length);
    uint16_t op = htons(opcode);
    uint16_t code = htons(status);
    memcpy(packet, &len, 4);
    memcpy(packet + 4, &op, 2);
    memcpy(packet + 6, &code, 2);
    memset(packet + 8, 0, 4);
    memcpy(packet + HEADER_SIZE, body, length);
    // 先加密 Body 再算 CRC，收方不用解密就能先檢查封包是否損壞。
    xor_body(packet + HEADER_SIZE, length);
    uint32_t crc = htonl(crc32_bytes(packet, HEADER_SIZE + length));
    memcpy(packet + 8, &crc, 4);
    return HEADER_SIZE + length;
}

Header decode_header(const uint8_t *packet)
{
    Header h;
    memcpy(&h.length, packet, 4);
    memcpy(&h.opcode, packet + 4, 2);
    memcpy(&h.status, packet + 6, 2);
    memcpy(&h.crc, packet + 8, 4);
    h.length = ntohl(h.length);
    h.opcode = ntohs(h.opcode);
    h.status = ntohs(h.status);
    h.crc = ntohl(h.crc);
    return h;
}

int checksum_ok(uint8_t *packet, Header h)
{
    if (h.length > MAX_PAYLOAD)
        return 0;
    // 原始校驗碼已在 h 中，計算時要把該欄清零。
    memset(packet + 8, 0, 4);
    return crc32_bytes(packet, HEADER_SIZE + h.length) == h.crc;
}

// XOR 加密：第 i 個 byte 與金鑰的第 i % 7 個字元做 XOR。再做一次就會還原，
// 所以加密與解密是同一個函式。固定金鑰只能避免明文傳輸，無法抵擋有心破解。
void xor_body(uint8_t *body, size_t length)
{
    static const uint8_t key[] = "pokemon";
    const size_t key_length = sizeof(key) - 1;
    for (size_t i = 0; i < length; i++)
        body[i] ^= key[i % key_length];
}

const char *status_name(unsigned status)
{
    static const char *names[] = {
        "SUCCESS", "INVALID_REQUEST", "INVALID_PLAYER", "INVALID_POKEMON",
        "INVALID_QUANTITY", "INSUFFICIENT_BALANCE", "INSUFFICIENT_STOCK",
        "INSUFFICIENT_INVENTORY", "INVALID_CHECKSUM", "INTERNAL_ERROR", "SERVER_BUSY"
    };
    if (status > SERVER_BUSY)
        return "UNKNOWN_STATUS";
    return names[status];
}

// 0 表示成功，-1 表示結構錯誤，-2 表示值不是可表示的整數。
int parse_field(const char **cursor, const char *key, int last, int *value)
{
    const char *p = *cursor;
    size_t len = strlen(key);
    if (strncmp(p, key, len) != 0 || p[len] != '=')
        return -1;
    p += len + 1;
    const char *digits = p;
    if (*digits == '-')
        digits++;
    if (*digits < '0' || *digits > '9')
        return -2;

    errno = 0;
    char *end;
    long number = strtol(p, &end, 10);
    if (errno == ERANGE || number < INT_MIN || number > INT_MAX)
        return -2;
    if ((last && *end != '\0') || (!last && *end != ' '))
        return -1;
    *cursor = last ? end : end + 1;
    *value = (int)number;
    return 0;
}
