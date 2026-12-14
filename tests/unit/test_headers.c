/*
 * test_headers.c —— 確認所有標頭檔都能一起 include，而且結構大小正確
 *
 * 結構大小一旦和規格不同，四個人的程式就會對不起來，所以要先確認。
 */
#include <stdio.h>

#include "crypto.h"
#include "log.h"
#include "net.h"
#include "pokedex.h"
#include "protocol.h"
#include "menu.h"        /* Makefile 編譯測試時有加 -Iclient，所以找得到 client/menu.h */

static int failures = 0;

/* 印出一個結構的大小，並和規格比對 */
static void check_size(const char *name, size_t actual, size_t expected)
{
    if (actual == expected) {
        printf("[PASS] sizeof(%s) = %zu\n", name, actual);
    } else {
        printf("[FAIL] sizeof(%s) = %zu，應該是 %zu\n", name, actual, expected);
        failures++;
    }
}

int main(void)
{
    check_size("pkt_header_t",    sizeof(pkt_header_t),    20);
    check_size("listing_info_t",  sizeof(listing_info_t),  32);
    check_size("pokemon_info_t",  sizeof(pokemon_info_t),  12);
    check_size("trade_info_t",    sizeof(trade_info_t),    28);
    check_size("login_req_t",     sizeof(login_req_t),     64);
    check_size("login_resp_t",    sizeof(login_resp_t),     8);
    check_size("bag_resp_head_t", sizeof(bag_resp_head_t),  8);
    check_size("market_req_t",    sizeof(market_req_t),     8);
    check_size("sell_req_t",      sizeof(sell_req_t),       8);
    check_size("buy_resp_t",      sizeof(buy_resp_t),       8);
    check_size("auction_req_t",   sizeof(auction_req_t),   12);
    check_size("bid_req_t",       sizeof(bid_req_t),        8);
    /* MAX_WORKERS = 128：6 個 uint32_t 欄位 + 128 格 worker 請求數 = 24 + 512 = 536 bytes */
    check_size("stats_resp_t",    sizeof(stats_resp_t),   536);
    if (MAX_WORKERS == 128) {
        printf("[PASS] MAX_WORKERS = %d\n", MAX_WORKERS);
    } else {
        printf("[FAIL] MAX_WORKERS = %d，應該是 128\n", MAX_WORKERS);
        failures++;
    }

    /* 一頁 100 筆商品 + 4 bytes 的 count，不能超過 Body 上限 */
    size_t market_page = 4 + 100 * sizeof(listing_info_t);
    if (market_page <= PROTO_MAX_BODY) {
        printf("[PASS] 一頁市場資料 %zu bytes <= %d\n", market_page, PROTO_MAX_BODY);
    } else {
        printf("[FAIL] 一頁市場資料 %zu bytes 超過 %d\n", market_page, PROTO_MAX_BODY);
        failures++;
    }

    if (failures == 0) {
        printf("test_headers：全部通過\n");
        return 0;
    }
    printf("test_headers：%d 項失敗\n", failures);
    return 1;
}
