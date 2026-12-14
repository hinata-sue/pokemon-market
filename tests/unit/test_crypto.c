/*
 * test_crypto.c —— 測試 CRC32 與 XOR
 */
#include <stdio.h>
#include <string.h>

#include "crypto.h"

static int failures = 0;

static void check(int ok, const char *what)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        failures++;
    }
}

int main(void)
{
    /* 1. CRC32 的標準測試值：任何正確的 CRC32 實作，算 "123456789" 都會得到 0xCBF43926 */
    uint32_t crc = crc32("123456789", 9);
    printf("crc32(\"123456789\") = 0x%08X\n", (unsigned)crc);
    check(crc == 0xCBF43926u, "crc32(\"123456789\") == 0xCBF43926");

    /* 2. 空資料的 CRC32 是 0 */
    check(crc32("", 0) == 0, "crc32 空資料 == 0");

    /* 3. 只改一個 byte，CRC 就會不同（這就是 CRC 能抓到傳輸錯誤的原因） */
    char data[] = "trainer0042";
    uint32_t before = crc32(data, strlen(data));
    data[3] ^= 0x01;   /* 改掉一個 bit */
    uint32_t after = crc32(data, strlen(data));
    check(before != after, "改一個 bit 後 CRC 不同");

    /* 4. XOR 一次後內容變了；再做一次就還原 */
    char original[] = "Pikachu 皮卡丘 300 coins";
    char buf[sizeof(original)];
    memcpy(buf, original, sizeof(original));

    xor_crypt(buf, sizeof(buf));
    check(memcmp(buf, original, sizeof(buf)) != 0, "xor_crypt 一次後內容不是明文");

    xor_crypt(buf, sizeof(buf));
    check(memcmp(buf, original, sizeof(buf)) == 0, "xor_crypt 兩次後還原");

    /* 5. 長度 0 不會出事 */
    xor_crypt(buf, 0);
    check(memcmp(buf, original, sizeof(buf)) == 0, "xor_crypt 長度 0 不改內容");

    if (failures == 0) {
        printf("test_crypto：全部通過\n");
        return 0;
    }
    printf("test_crypto：%d 項失敗\n", failures);
    return 1;
}
