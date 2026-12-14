/*
 * client.h —— Client 壓力測試與統計的共用宣告（D 負責：main.c、stress.c、stats.c）
 */
#ifndef CLIENT_H
#define CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include "protocol.h"

#define CLIENT_ENCRYPT      1    /* Client 送出的封包一律 XOR 加密（加分項） */
#define CLIENT_TIMEOUT_SEC  5    /* 每個請求最多等 5 秒（逾時處理） */
#define READY_WAIT_MS       2000 /* 所有 thread 登入完才一起開跑，最多等 2 秒（動態池長到 100 個不到 1 秒） */
#define EXPECT_COINS        1000000u
#define EXPECT_POKEMON      3000u

/* ---------- stress.c：連線小工具 ---------- */

/* 連線並設定 5 秒逾時；失敗回傳 -1 */
int cli_connect(const char *host, uint16_t port);

/* 送一個請求並收回應（會檢查回應的 opcode 與 req_id 是否對得上）。
 *   resp 可以是 NULL（不需要回應內容時）
 *   回傳 PROTO_OK 或 PROTO_CLOSED／PROTO_TIMEOUT／PROTO_BAD_PACKET／PROTO_ERROR */
int cli_request(int fd, uint32_t *req_id, uint16_t opcode, const void *body, uint32_t len,
                uint16_t *status, void *resp, uint32_t resp_max, uint32_t *resp_len);

/* 用 trainerNNNN／pokemon 登入；回傳 PROTO_*，*status 是登入結果，*coins 是金幣（可為 NULL） */
int cli_login(int fd, uint32_t *req_id, uint32_t user, uint16_t *status, uint32_t *coins);

/* ---------- stress.c：三種測試模式 ---------- */

/* 混合交易：threads 個 thread 各登入不同帳號，同時送 requests 個隨機請求。全部正常回傳 0 */
int stress_mixed(const char *host, uint16_t port, int threads, int requests);

/* 搶購戰：threads 個人同時下訂同一個商品。listing 為 0 時自動找一隻傳說寶可夢以 1 金幣上架。
 * 剛好 1 人成功、其他人都 ALREADY_SOLD、守恆數字都對才回傳 0 */
int stress_rush(const char *host, uint16_t port, int threads, uint32_t listing);

/* CRC 檢查：故意送一個 CRC 錯誤的封包，Server 回 BAD_REQUEST 並關閉連線才回傳 0 */
int stress_corrupt(const char *host, uint16_t port);

/* ---------- stats.c：延遲、吞吐量與 Server 統計 ---------- */

double      now_ms(void);                                     /* 單調時鐘，單位毫秒 */
const char *fmt_num(uint64_t n, char *buf, size_t size);      /* 1234567 → "1,234,567" */
void        stats_print_latency(double *lat_ms, size_t n, double elapsed_ms);

/* 連到 Server 取 STATS 並印出；金幣 1,000,000、寶可夢 3000、重複成交 0 都對才回傳 0 */
int         stats_check_server(const char *host, uint16_t port);

#endif /* CLIENT_H */
