/*
 * market.h —— 交易所的共享記憶體資料結構與交易函式（C 負責）
 *
 * 整個交易所是一個 market_t，放在 POSIX 共享記憶體 /dev/shm/pokemon_market。
 * Master 建立後再 fork 出 worker，所有 worker 都映射到同一塊記憶體，看到的是同一份資料。
 *
 * 為什麼全部用「固定大小的陣列＋索引」，不用指標：
 *   共享記憶體在不同行程裡的位址可能不一樣，存指標到別的行程就指錯地方；
 *   用陣列索引當編號就沒有這個問題，存檔時也能整塊寫進檔案。
 */
#ifndef MARKET_H
#define MARKET_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#include "protocol.h"   /* RARITY_*、ST_*、MAX_WORKERS、各種 Body 結構 */

#define SHM_NAME          "/pokemon_market"   /* 會出現在 /dev/shm/pokemon_market */

#define MAX_USERS         1000
#define MAX_POKEMON       4096     /* 1000 人 × 3 隻 = 3000，留空間 */
#define MAX_LISTINGS      4096
#define MAX_TRADES        8192

#define START_COINS       1000                        /* 每人一開始的金幣 */
#define POKEMON_PER_USER  3                           /* 每人一開始的寶可夢（御三家） */
#define TOTAL_COINS       (MAX_USERS * START_COINS)   /* 全系統金幣總量：永遠是 1,000,000 */
#define TOTAL_POKEMON     (MAX_USERS * POKEMON_PER_USER)   /* 永遠是 3000 */

#define PRICE_MIN         1
#define PRICE_MAX         99999
#define AUCTION_MIN_SEC   30
#define AUCTION_MAX_SEC   600
#define HISTORY_MAX       20       /* 交易紀錄最多回傳最近 20 筆 */
#define MARKET_PAGE_SIZE  100      /* 逛市場一頁 100 筆：4 + 100 × 32 = 3204 bytes，不超過 4096 */

enum { LIST_FIXED = 0, LIST_AUCTION = 1 };            /* 一口價／拍賣 */
enum { L_OPEN = 0, L_SOLD, L_CANCELLED };             /* 商品狀態：上架中／已成交／已下架（或流標） */

typedef struct {
    char     name[32];          /* trainer0000～trainer0999；使用者編號＝陣列索引 */
    char     password[32];      /* 統一是 pokemon */
    uint32_t coins;
} user_t;

typedef struct {
    uint16_t species;           /* 圖鑑編號 */
    uint8_t  level;             /* 5～50 */
    uint8_t  rarity;
    uint32_t owner;             /* 主人的使用者編號 */
    uint32_t listing;           /* 0＝沒有上架；否則＝上架中（或拍賣中）的商品編號 */
} pokemon_t;                    /* 寶可夢編號＝陣列索引 */

typedef struct {
    uint32_t pokemon, seller, price;   /* 拍賣時 price＝目前最高價（還沒人出價時＝起標價） */
    int32_t  top_bidder;               /* 拍賣用：目前最高出價者，-1＝還沒人出價 */
    uint32_t end_time;                 /* 拍賣結束時間（Unix 秒），一口價為 0 */
    uint8_t  type, status;
} listing_t;                           /* 商品編號＝陣列索引＋1（0 保留給「沒有上架」） */

typedef struct {
    uint32_t listing, pokemon, seller, buyer, price, time;
} trade_t;

/*
 * worker 記分板（B 的動態 worker 池使用）
 *
 * 每個 worker 占一格，自己標記「閒置／忙碌」；Master 每 0.1 秒看一次記分板，
 * 閒置的太少就 fork 補、太多就請多的下班。
 * 這些欄位會被多個行程同時讀寫，又不屬於交易資料（不加那把大鎖），
 * 所以用 C11 的 atomic 型別：一次讀寫完成，不會讀到寫一半的值。
 */
enum { SLOT_EMPTY = 0, SLOT_STARTING, SLOT_IDLE, SLOT_BUSY };

typedef struct {
    atomic_int    state;        /* SLOT_EMPTY／STARTING／IDLE／BUSY */
    atomic_int    pid;          /* 這格目前是哪個 worker 行程 */
    atomic_int    retiring;     /* 1＝Master 已經請它下班 */
    atomic_ullong requests;     /* 這一格處理過的請求數（Demo 證明請求分散到不同行程） */
} worker_slot_t;

typedef struct {
    pthread_mutex_t lock;       /* PTHREAD_PROCESS_SHARED：保護下面所有「交易資料」 */

    /* ---------- 交易資料（全部在 lock 內讀寫） ---------- */
    user_t    users[MAX_USERS];
    pokemon_t pokemon[MAX_POKEMON];   uint32_t pokemon_count;
    listing_t listings[MAX_LISTINGS]; uint32_t listing_count;
    trade_t   trades[MAX_TRADES];     uint32_t trade_count;
    uint32_t  open_auctions;    /* 進行中的拍賣數；0 時結算拍賣可以直接跳過，不用掃整個陣列 */

    /* ---------- 執行期狀態（不加鎖，用 atomic；讀存檔後會清掉重來） ---------- */
    atomic_int    master_pid;   /* 建立這塊共享記憶體的 Master；用來判斷殘留的共享記憶體還有沒有人在用 */
    worker_slot_t workers[MAX_WORKERS];
} market_t;

/* ===================== 共享記憶體與初始化（market.c） ===================== */

market_t *market_shm_create(void);          /* Master 呼叫：建立並映射共享記憶體；失敗回傳 NULL */
void      market_shm_destroy(market_t *m);  /* Master 收尾：解除映射並刪除 /dev/shm/pokemon_market */
void      market_seed(market_t *m);         /* srand(42) 產生 1000 個帳號、3000 隻寶可夢 */
void      market_reset_runtime(market_t *m);/* 清空記分板、記下 Master 的 pid（讀存檔後要呼叫） */
int       market_init_lock(market_t *m);    /* 初始化跨行程 mutex；成功 0 */
void      market_lock(market_t *m);         /* make NO_LOCK=1 時這兩個函式什麼都不做 */
void      market_unlock(market_t *m);

/* ===================== 交易（market.c） =====================
 * 參數都是「主機順序」；寫進 out 的回應 Body 已經轉成「網路順序」，可以直接送出。
 * 回傳值是狀態碼（ST_OK、ST_NO_MONEY…）。 */

uint16_t market_login(market_t *m, const char *name, const char *password,
                      uint32_t *user_id, login_resp_t *out);
uint16_t market_bag(market_t *m, uint32_t user, uint8_t *out, uint32_t *out_len);
uint16_t market_list(market_t *m, uint32_t rarity, uint32_t page, uint8_t *out, uint32_t *out_len);
uint16_t market_sell(market_t *m, uint32_t user, uint32_t pokemon_id, uint32_t price, uint32_t *listing_id);
uint16_t market_cancel(market_t *m, uint32_t user, uint32_t listing_id);
uint16_t market_buy(market_t *m, uint32_t buyer, uint32_t listing_id, buy_resp_t *out);
uint16_t market_history(market_t *m, uint32_t user, uint8_t *out, uint32_t *out_len);
void     market_stats(market_t *m, stats_resp_t *out);

/* market.c 和 auction.c 共用；名字結尾 _locked 表示「呼叫前必須已經拿到鎖」 */
uint32_t market_now(void);
uint16_t market_check_listable_locked(market_t *m, uint32_t user, uint32_t pokemon_id);
uint32_t market_new_listing_locked(market_t *m, uint32_t user, uint32_t pokemon_id,
                                   uint8_t type, uint32_t price, uint32_t end_time);
void     market_add_trade_locked(market_t *m, uint32_t listing_id, uint32_t buyer, uint32_t price);

/* ===================== 拍賣（auction.c，加分項） ===================== */

uint16_t auction_create(market_t *m, uint32_t user, uint32_t pokemon_id,
                        uint32_t start_price, uint32_t seconds, uint32_t *listing_id);
uint16_t auction_bid(market_t *m, uint32_t bidder, uint32_t listing_id, uint32_t amount,
                     uint32_t *current_price);
void     auction_settle_locked(market_t *m, uint32_t now);   /* 結算所有已到期的拍賣 */

#endif /* MARKET_H */
