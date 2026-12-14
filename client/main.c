/*
 * main.c —— Client 程式進入點：解析參數、選擇模式（D 負責）
 *
 *   ./bin/client [-h host] [-p port]                       互動模式（呼叫 A 的 menu_run）
 *   ./bin/client -t 100 -n 50 [-h host] [-p port]          混合壓力測試
 *   ./bin/client --rush 100 [--listing <商品編號>]          搶購戰（沒給 --listing 會自動準備一隻傳說寶可夢）
 *   ./bin/client --corrupt                                 故意送 CRC 錯誤的封包
 *   ./bin/client --stats                                   只印出 Server 統計與守恆檢查
 */
#include "client.h"
#include "log.h"
#include "menu.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(const char *prog)
{
    fprintf(stderr,
            "用法：\n"
            "  %s [-h host] [-p port]                       互動模式（文字選單）\n"
            "  %s -t <thread 數> -n <每個 thread 的請求數>    混合壓力測試（例如 -t 100 -n 50）\n"
            "  %s --rush <人數> [--listing <商品編號>]        搶購戰（不給 --listing 會自動上架一隻傳說寶可夢）\n"
            "  %s --corrupt                                 故意送 CRC 錯誤的封包，確認 Server 會拒絕\n"
            "  %s --stats                                   印出 Server 統計與三個守恆數字\n"
            "預設 host 127.0.0.1、port 9000\n",
            prog, prog, prog, prog, prog);
}

/* 字串轉整數並檢查範圍；格式錯誤回傳 -1 */
static long parse_long(const char *s, long min, long max)
{
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < min || v > max) {
        return -1;
    }
    return v;
}

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1";
    long port = 9000;
    long threads = 0, requests = 50, rush = 0, listing = 0;
    int corrupt = 0, stats_only = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int has_value = (i + 1 < argc);
        if (strcmp(a, "-h") == 0 && has_value) {
            host = argv[++i];
        } else if (strcmp(a, "-p") == 0 && has_value) {
            port = parse_long(argv[++i], 1, 65535);
        } else if (strcmp(a, "-t") == 0 && has_value) {
            threads = parse_long(argv[++i], 1, 1000);
        } else if (strcmp(a, "-n") == 0 && has_value) {
            requests = parse_long(argv[++i], 1, 100000);
        } else if (strcmp(a, "--rush") == 0 && has_value) {
            rush = parse_long(argv[++i], 1, 999);
        } else if (strcmp(a, "--listing") == 0 && has_value) {
            listing = parse_long(argv[++i], 1, 1000000);
        } else if (strcmp(a, "--corrupt") == 0) {
            corrupt = 1;
        } else if (strcmp(a, "--stats") == 0) {
            stats_only = 1;
        } else {
            usage(argv[0]);
            return 1;
        }
        if (port < 0 || threads < 0 || requests < 0 || rush < 0 || listing < 0) {
            fprintf(stderr, "參數 %s 的值不正確\n", a);
            usage(argv[0]);
            return 1;
        }
    }

    log_init(NULL);            /* Client 的 log 只印到終端機 */
    signal(SIGPIPE, SIG_IGN);  /* Server 斷線時 send 不要把整個程式殺掉（net.c 也有用 MSG_NOSIGNAL） */

    if (corrupt) {
        return stress_corrupt(host, (uint16_t)port);
    }
    if (rush > 0) {
        return stress_rush(host, (uint16_t)port, (int)rush, (uint32_t)listing);
    }
    if (threads > 0) {
        return stress_mixed(host, (uint16_t)port, (int)threads, (int)requests);
    }
    if (stats_only) {
        return stats_check_server(host, (uint16_t)port);
    }
    return menu_run(host, (uint16_t)port);   /* 沒有 -t 等參數：進入 A 的互動選單 */
}
