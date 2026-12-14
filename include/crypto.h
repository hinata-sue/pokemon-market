/*
 * crypto.h —— CRC32 檢查碼與 XOR 加密
 *
 * 誠實說明（報告要寫）：
 *   CRC32 只能偵測「傳輸時意外弄壞」的資料，不能防止有心人竄改（竄改者可以重算 CRC）。
 *   XOR 只能讓封包不是明文，金鑰固定、很容易被破解，不算真正的安全；真正要安全應該用 TLS 或 AES-GCM。
 */
#ifndef CRYPTO_H
#define CRYPTO_H

#include <stddef.h>
#include <stdint.h>

/* 標準 CRC32（多項式 0xEDB88320）。crc32("123456789", 9) == 0xCBF43926 */
uint32_t crc32(const void *data, size_t len);

/* 用固定金鑰逐 byte XOR；同一段資料做兩次會還原。金鑰寫在 lib/crypto.c。 */
void xor_crypt(void *data, size_t len);

#endif /* CRYPTO_H */
