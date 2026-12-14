/*
 * stats.c —— 延遲與吞吐量統計、Server 守恆檢查（D 負責）
 *
 *   延遲（Latency）   ：一個請求從送出到收到回應花多久
 *   吞吐量（Throughput）：每秒完成幾個請求
 *   p50／p95／p99     ：把所有延遲由小到大排好，第 50%、95%、99% 位置的值。
 *                        p99 = 10 ms 代表 99% 的請求都在 10 ms 內完成；比平均值更能看出「偶爾很慢」的情況。
 */
#include "client.h"
#include "log.h"
#include "net.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

double now_ms(void)
{
    /* CLOCK_MONOTONIC：從開機起算、不會被調整系統時間影響，最適合用來量經過多久 */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

const char *fmt_num(uint64_t n, char *buf, size_t size)
{
    char digits[32];
    int len = snprintf(digits, sizeof(digits), "%llu", (unsigned long long)n);
    size_t out = 0;
    for (int i = 0; i < len && out + 2 < size; i++) {
        /* 從右邊數來每 3 位數加一個逗號 */
        if (i > 0 && (len - i) % 3 == 0) {
            buf[out++] = ',';
        }
        buf[out++] = digits[i];
    }
    buf[out] = '\0';
    return buf;
}

/* qsort 用的比較函式：a 比 b 小回傳負數、相等 0、大回傳正數 */
static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a;
    double y = *(const double *)b;
    return (x > y) - (x < y);
}

/* 已排序的陣列裡，第 p% 位置的值 */
static double percentile(const double *sorted, size_t n, double p)
{
    if (n == 0) {
        return 0.0;
    }
    size_t idx = (size_t)(p / 100.0 * (double)(n - 1) + 0.5);
    return sorted[idx];
}

void stats_print_latency(double *lat_ms, size_t n, double elapsed_ms)
{
    char a[32];
    if (n == 0) {
        printf("沒有完成任何請求，無法統計延遲\n");
        return;
    }
    qsort(lat_ms, n, sizeof(double), cmp_double);
    double sum = 0.0;
    for (size_t i = 0; i < n; i++) {
        sum += lat_ms[i];
    }
    double sec = elapsed_ms / 1000.0;
    double tps = (sec > 0.0) ? (double)n / sec : 0.0;

    printf("=== 延遲與吞吐量 ===\n");
    printf("完成請求數   %s 個\n", fmt_num(n, a, sizeof(a)));
    printf("總時間       %.3f 秒\n", sec);
    printf("吞吐量       %s 請求/秒\n", fmt_num((uint64_t)(tps + 0.5), a, sizeof(a)));
    printf("平均延遲     %.3f ms\n", sum / (double)n);
    printf("p50          %.3f ms\n", percentile(lat_ms, n, 50));
    printf("p95          %.3f ms\n", percentile(lat_ms, n, 95));
    printf("p99          %.3f ms\n", percentile(lat_ms, n, 99));
    printf("最大         %.3f ms\n", lat_ms[n - 1]);
}

int stats_check_server(const char *host, uint16_t port)
{
    int fd = cli_connect(host, port);
    if (fd < 0) {
        printf("無法連線到 Server，取不到統計資料\n");
        return 1;
    }
    uint32_t req_id = 0;
    uint16_t st;
    /* STATS 也要先登入；用最後一個帳號，避免和壓力測試的帳號混在一起 */
    if (cli_login(fd, &req_id, 999, &st, NULL) != PROTO_OK || st != ST_OK) {
        printf("登入失敗，取不到統計資料\n");
        close(fd);
        return 1;
    }
    stats_resp_t s;
    uint32_t len = 0;
    int rc = cli_request(fd, &req_id, OP_STATS, NULL, 0, &st, &s, sizeof(s), &len);
    cli_request(fd, &req_id, OP_LOGOUT, NULL, 0, &st, NULL, 0, NULL);
    close(fd);
    if (rc != PROTO_OK || st != ST_OK || len != sizeof(s)) {
        printf("STATS 請求失敗\n");
        return 1;
    }

    uint32_t total   = ntohl(s.total_requests);
    uint32_t trades  = ntohl(s.trade_count);
    uint32_t coins   = ntohl(s.total_coins);
    uint32_t pokemon = ntohl(s.pokemon_count);
    uint32_t dbl     = ntohl(s.double_sold);
    uint32_t workers = ntohl(s.worker_count);
    int coins_ok   = (coins == EXPECT_COINS);
    int pokemon_ok = (pokemon == EXPECT_POKEMON);
    int dbl_ok     = (dbl == 0);
    char a[32];

    printf("=== Server 統計（OP_STATS）===\n");
    printf("總請求數       %12s\n", fmt_num(total, a, sizeof(a)));
    printf("成交筆數       %12s\n", fmt_num(trades, a, sizeof(a)));
    printf("金幣總量       %12s   %s\n", fmt_num(coins, a, sizeof(a)),
           coins_ok ? "✔ 守恆（應為 1,000,000）" : "✘ 不守恆！（應為 1,000,000）");
    printf("寶可夢總數     %12s   %s\n", fmt_num(pokemon, a, sizeof(a)),
           pokemon_ok ? "✔ 守恆（應為 3,000）" : "✘ 不守恆！（應為 3,000）");
    printf("重複成交       %12s   %s\n", fmt_num(dbl, a, sizeof(a)),
           dbl_ok ? "✔ 沒有任何商品被賣兩次" : "✘ 有商品被賣了不只一次！");
    printf("worker 池用過的槽位：%u 個\n", (unsigned)workers);

    printf("各 worker 槽位處理的請求數（證明請求分散到不同行程）：\n");
    int shown = 0;
    for (uint32_t i = 0; i < workers && i < MAX_WORKERS; i++) {
        uint32_t r = ntohl(s.worker_requests[i]);
        if (r == 0) {
            continue;
        }
        printf("  #%-3u %7u", (unsigned)i, (unsigned)r);
        shown++;
        if (shown % 6 == 0) {
            printf("\n");
        }
    }
    if (shown % 6 != 0) {
        printf("\n");
    }
    printf("有處理請求的 worker 槽位：%d 個\n", shown);

    if (coins_ok && pokemon_ok && dbl_ok) {
        printf("結論：資料一致 ✔\n");
        return 0;
    }
    printf("結論：資料不一致 ✘\n");
    return 1;
}
