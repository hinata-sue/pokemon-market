/*
 * crypto.c —— CRC32 與 XOR 加密
 */
#include "crypto.h"

/*
 * CRC32（逐 bit 計算的版本）
 *
 * 想像成一個「會記住所有 byte 的攪拌機」：每放進一個 byte 就攪拌 8 次，
 * 資料只要有任何一個 bit 不一樣，最後攪出來的 32 位元數字幾乎一定不同。
 *
 * 步驟：
 *   1. crc 一開始是 0xFFFFFFFF（標準規定的初值）。
 *   2. 每個 byte：先和 crc 的最低 8 bits 做 XOR，再處理 8 次 bit：
 *        最低 bit 是 1 → 右移 1 位後和多項式 0xEDB88320 做 XOR；
 *        最低 bit 是 0 → 只右移 1 位。
 *   3. 最後把所有 bit 反過來（~crc）。
 * 查表法比較快，但這個版本每一步都看得到，比較好懂；4096 bytes 的封包算起來也很快。
 */
uint32_t crc32(const void *data, size_t len)
{
    /* void* 不能直接取值，轉成 unsigned char* 才能一次看一個 byte */
    const unsigned char *bytes = data;
    uint32_t crc = 0xFFFFFFFFu;

    for (size_t i = 0; i < len; i++) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; bit++) {
            if (crc & 1u) {
                crc = (crc >> 1) ^ 0xEDB88320u;
            } else {
                crc = crc >> 1;
            }
        }
    }
    return ~crc;
}

/*
 * XOR 加密的金鑰。金鑰循環使用：第 i 個 byte 用金鑰的第 (i % 金鑰長度) 個字元。
 * sizeof 會把字串結尾的 '\0' 也算進去，所以長度要減 1。
 */
static const unsigned char XOR_KEY[] = "PokemonMarket2026";
static const size_t XOR_KEY_LEN = sizeof(XOR_KEY) - 1;

/*
 * XOR 的特性：a ^ k ^ k == a，所以加密和解密是同一個函式，做兩次就還原。
 */
void xor_crypt(void *data, size_t len)
{
    unsigned char *bytes = data;

    for (size_t i = 0; i < len; i++) {
        bytes[i] ^= XOR_KEY[i % XOR_KEY_LEN];
    }
}
