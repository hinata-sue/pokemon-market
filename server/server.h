/*
 * server.h —— Server 主架構的共用宣告（B 負責：main.c、worker.c、persist.c）
 */
#ifndef SERVER_H
#define SERVER_H

#include "market.h"

#define DEFAULT_PORT       9000
#define DEFAULT_WORKERS    4                  /* -w：一開始 fork 幾個 worker */
#define DEFAULT_DATA_FILE  "data/market.dat"  /* 存檔位置（加分項） */
#define LISTEN_BACKLOG     128                /* 還沒被 accept 的連線最多排幾條 */
#define IDLE_TIMEOUT_SEC   5                  /* 連線閒置超過 5 秒沒送資料就關掉（逾時處理） */

/* worker.c：worker 行程的主程式，結束時直接 exit，不會回到呼叫者 */
void worker_main(market_t *m, int slot, int listen_fd);

/* persist.c：存檔與讀檔（加分項）
 *   persist_load 回傳 1＝讀到存檔、0＝沒有存檔、-1＝存檔壞了
 *   persist_save 成功回傳 0 */
int persist_load(market_t *m, const char *path);
int persist_save(const market_t *m, const char *path);

#endif /* SERVER_H */
