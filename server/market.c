/*
 * market.c —— 共享記憶體與交易邏輯（C 負責）
 *
 * 所有會改到「交易資料」的函式都長這樣：
 *     market_lock(m);
 *     ……檢查條件、修改資料……
 *     market_unlock(m);
 * 一筆交易的所有步驟都在同一次加鎖內完成，別的 worker 不會看到「做一半」的狀態，
 * 這就是 ACID 裡的原子性（Atomicity）與隔離性（Isolation）。
 */
#include "market.h"
#include "log.h"
#include "pokedex.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ===================== 小工具 ===================== */

uint32_t market_now(void)
{
    return (uint32_t)time(NULL);
}

/* 把一個 uint32_t 轉成網路順序後放到 p 指的位置。
 * 用 memcpy 而不是直接把 p 轉成 uint32_t*：Body 緩衝區不保證對齊 4 bytes，memcpy 最安全。 */
static void put_u32(uint8_t *p, uint32_t v)
{
    uint32_t n = htonl(v);
    memcpy(p, &n, sizeof(n));
}

/* ===================== 共享記憶體 ===================== */

static market_t *map_shm(int fd)
{
    void *p = mmap(NULL, sizeof(market_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        log_error("mmap 失敗: %s", strerror(errno));
        return NULL;
    }
    return p;
}

/*
 * /dev/shm/pokemon_market 已經存在時，判斷它是不是「上次 Server 異常結束（例如被 kill -9）留下的」。
 * 做法：打開它，讀出當初建立它的 Master pid，看那個行程還在不在。
 * 回傳 1＝殘留的（可以刪掉重建），0＝還有 Server 在用。
 */
static int shm_is_stale(void)
{
    int fd = shm_open(SHM_NAME, O_RDWR, 0600);
    if (fd < 0) {
        return 1;
    }
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size != (off_t)sizeof(market_t)) {
        close(fd);
        return 1;   /* 大小不對，一定是舊版本留下的 */
    }
    market_t *old = map_shm(fd);
    close(fd);
    if (old == NULL) {
        return 1;
    }
    pid_t pid = atomic_load(&old->master_pid);
    munmap(old, sizeof(market_t));

    /* kill(pid, 0) 不會真的送訊號，只是問「這個行程存在嗎」 */
    if (pid > 0 && (kill(pid, 0) == 0 || errno == EPERM)) {
        return 0;
    }
    return 1;
}

market_t *market_shm_create(void)
{
    /* O_EXCL：已經存在就失敗，避免不小心蓋掉另一個正在跑的 Server 的資料 */
    int fd = shm_open(SHM_NAME, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 && errno == EEXIST) {
        if (!shm_is_stale()) {
            log_error("共享記憶體 /dev/shm%s 正被另一個 Server 使用，請先關掉那個 Server"
                      "（如果確定沒有 Server 在跑，可以執行 rm /dev/shm%s）", SHM_NAME, SHM_NAME);
            return NULL;
        }
        log_info("發現上次異常結束留下的共享記憶體 /dev/shm%s，刪除後重新建立", SHM_NAME);
        if (shm_unlink(SHM_NAME) < 0) {
            log_error("shm_unlink 失敗: %s", strerror(errno));
            return NULL;
        }
        fd = shm_open(SHM_NAME, O_CREAT | O_EXCL | O_RDWR, 0600);
    }
    if (fd < 0) {
        log_error("shm_open 失敗: %s", strerror(errno));
        return NULL;
    }

    /* 新建的共享記憶體大小是 0，要先用 ftruncate 設成 market_t 的大小（多出來的部分系統會補 0） */
    if (ftruncate(fd, sizeof(market_t)) < 0) {
        log_error("ftruncate 失敗: %s", strerror(errno));
        close(fd);
        shm_unlink(SHM_NAME);
        return NULL;
    }

    market_t *m = map_shm(fd);
    close(fd);   /* mmap 之後 fd 就可以關掉，映射仍然有效 */
    if (m == NULL) {
        shm_unlink(SHM_NAME);
        return NULL;
    }
    memset(m, 0, sizeof(*m));
    atomic_store(&m->master_pid, (int)getpid());
    return m;
}

void market_shm_destroy(market_t *m)
{
    if (munmap(m, sizeof(market_t)) < 0) {
        log_error("munmap 失敗: %s", strerror(errno));
    }
    if (shm_unlink(SHM_NAME) < 0) {
        log_error("shm_unlink 失敗: %s", strerror(errno));
        return;
    }
    log_info("已刪除共享記憶體 /dev/shm%s", SHM_NAME);
}

/* ===================== 初始資料 ===================== */

/* 在某個稀有度裡隨機抽一種寶可夢：先數這個稀有度有幾種，再挑第 k 種 */
static const dex_entry_t *random_species(uint8_t rarity)
{
    int count = 0;
    for (int i = 0; i < POKEDEX_COUNT; i++) {
        if (POKEDEX[i].rarity == rarity) {
            count++;
        }
    }
    int k = rand() % count;
    for (int i = 0; i < POKEDEX_COUNT; i++) {
        if (POKEDEX[i].rarity == rarity) {
            if (k == 0) {
                return &POKEDEX[i];
            }
            k--;
        }
    }
    return &POKEDEX[0];
}

void market_seed(market_t *m)
{
    srand(42);   /* 固定亂數種子：每次啟動資料都一樣，Demo 好控制 */

    m->pokemon_count = 0;
    m->listing_count = 0;
    m->trade_count = 0;
    m->open_auctions = 0;

    for (uint32_t u = 0; u < MAX_USERS; u++) {
        user_t *user = &m->users[u];
        snprintf(user->name, sizeof(user->name), "trainer%04u", (unsigned)u);
        snprintf(user->password, sizeof(user->password), "pokemon");
        user->coins = START_COINS;

        /* 每人 3 隻「御三家」：普通 70%、稀有 25%、傳說 5% */
        for (int k = 0; k < POKEMON_PER_USER; k++) {
            int roll = rand() % 100;
            uint8_t rarity = RARITY_COMMON;
            if (roll >= 95) {
                rarity = RARITY_LEGENDARY;
            } else if (roll >= 70) {
                rarity = RARITY_RARE;
            }
            const dex_entry_t *dex = random_species(rarity);

            pokemon_t *p = &m->pokemon[m->pokemon_count];
            p->species = dex->no;
            p->level   = (uint8_t)(5 + rand() % 46);   /* 5～50 */
            p->rarity  = rarity;
            p->owner   = u;
            p->listing = 0;
            m->pokemon_count++;
        }
    }
    log_info("建立初始資料：%d 個訓練家、%u 隻寶可夢、金幣總量 %d",
             MAX_USERS, (unsigned)m->pokemon_count, TOTAL_COINS);
}

void market_reset_runtime(market_t *m)
{
    for (int i = 0; i < MAX_WORKERS; i++) {
        atomic_store(&m->workers[i].state, SLOT_EMPTY);
        atomic_store(&m->workers[i].pid, 0);
        atomic_store(&m->workers[i].retiring, 0);
        atomic_store(&m->workers[i].requests, 0);
    }
    atomic_store(&m->master_pid, (int)getpid());
}

/* ===================== 跨行程的鎖 ===================== */

int market_init_lock(market_t *m)
{
    /* 一般的 mutex 只在同一個行程的 thread 之間有效；
     * 設成 PTHREAD_PROCESS_SHARED 並放在共享記憶體裡，不同行程才能用同一把鎖。
     * pthread 系列函式失敗時是「回傳錯誤碼」，不是設定 errno，所以用 strerror(rc)。 */
    pthread_mutexattr_t attr;
    int rc = pthread_mutexattr_init(&attr);
    if (rc != 0) {
        log_error("pthread_mutexattr_init 失敗: %s", strerror(rc));
        return -1;
    }
    rc = pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    if (rc != 0) {
        log_error("pthread_mutexattr_setpshared 失敗: %s", strerror(rc));
        pthread_mutexattr_destroy(&attr);
        return -1;
    }
    rc = pthread_mutex_init(&m->lock, &attr);
    pthread_mutexattr_destroy(&attr);
    if (rc != 0) {
        log_error("pthread_mutex_init 失敗: %s", strerror(rc));
        return -1;
    }
    return 0;
}

void market_lock(market_t *m)
{
#ifdef NO_LOCK
    (void)m;   /* 不加鎖的對照版：什麼都不做，示範沒有鎖會發生什麼事 */
#else
    int rc = pthread_mutex_lock(&m->lock);
    if (rc != 0) {
        log_error("pthread_mutex_lock 失敗: %s", strerror(rc));
    }
#endif
}

void market_unlock(market_t *m)
{
#ifdef NO_LOCK
    (void)m;
#else
    int rc = pthread_mutex_unlock(&m->lock);
    if (rc != 0) {
        log_error("pthread_mutex_unlock 失敗: %s", strerror(rc));
    }
#endif
}

/* ===================== 交易 ===================== */

uint16_t market_login(market_t *m, const char *name, const char *password,
                      uint32_t *user_id, login_resp_t *out)
{
    /* 帳號和密碼啟動後就不會再變，找帳號不用加鎖；只有 1000 個，從頭找到尾就夠快 */
    for (uint32_t u = 0; u < MAX_USERS; u++) {
        if (strcmp(m->users[u].name, name) == 0) {
            if (strcmp(m->users[u].password, password) != 0) {
                return ST_AUTH_FAILED;
            }
            market_lock(m);
            uint32_t coins = m->users[u].coins;   /* 金幣會被別人改，要在鎖內讀 */
            market_unlock(m);

            *user_id = u;
            out->user_id = htonl(u);
            out->coins   = htonl(coins);
            return ST_OK;
        }
    }
    return ST_AUTH_FAILED;   /* 沒有這個帳號：和密碼錯誤回同一個狀態碼，不透露帳號是否存在 */
}

uint16_t market_bag(market_t *m, uint32_t user, uint8_t *out, uint32_t *out_len)
{
    /* Body：bag_resp_head_t（金幣、筆數）＋ count 筆 pokemon_info_t */
    const uint32_t max_items = (PROTO_MAX_BODY - sizeof(bag_resp_head_t)) / sizeof(pokemon_info_t);
    uint8_t *items = out + sizeof(bag_resp_head_t);
    uint32_t count = 0;

    market_lock(m);
    auction_settle_locked(m, market_now());   /* 順便結算到期的拍賣，背包才會是最新的 */

    for (uint32_t i = 0; i < m->pokemon_count && count < max_items; i++) {
        const pokemon_t *p = &m->pokemon[i];
        if (p->owner != user) {
            continue;
        }
        pokemon_info_t info;
        memset(&info, 0, sizeof(info));
        info.pokemon_id = htonl(i);
        info.species    = htons(p->species);
        info.level      = p->level;
        info.rarity     = p->rarity;
        info.listing    = htonl(p->listing);
        memcpy(items + count * sizeof(info), &info, sizeof(info));
        count++;
    }
    uint32_t coins = m->users[user].coins;
    market_unlock(m);

    bag_resp_head_t head;
    head.coins = htonl(coins);
    head.count = htonl(count);
    memcpy(out, &head, sizeof(head));
    *out_len = (uint32_t)(sizeof(head) + count * sizeof(pokemon_info_t));
    return ST_OK;
}

uint16_t market_list(market_t *m, uint32_t rarity, uint32_t page, uint8_t *out, uint32_t *out_len)
{
    if (rarity > RARITY_LEGENDARY) {
        return ST_BAD_REQUEST;
    }
    if (page > MAX_LISTINGS / MARKET_PAGE_SIZE) {
        put_u32(out, 0);   /* 頁數超過所有商品可能的範圍，直接回傳 0 筆（也避免 page × 100 溢位） */
        *out_len = 4;
        return ST_OK;
    }

    uint32_t skip = page * MARKET_PAGE_SIZE;   /* 前面幾頁的商品要跳過 */
    uint32_t count = 0;
    uint8_t *items = out + 4;                  /* Body 開頭 4 bytes 是 count */

    market_lock(m);
    auction_settle_locked(m, market_now());

    /* 從最新上架的往前列，新商品會出現在第一頁 */
    for (uint32_t i = m->listing_count; i > 0 && count < MARKET_PAGE_SIZE; i--) {
        const listing_t *l = &m->listings[i - 1];
        if (l->status != L_OPEN) {
            continue;
        }
        const pokemon_t *p = &m->pokemon[l->pokemon];
        if (rarity != 0 && p->rarity != rarity) {
            continue;
        }
        if (skip > 0) {
            skip--;
            continue;
        }
        listing_info_t info;
        memset(&info, 0, sizeof(info));
        info.listing_id = htonl(i);            /* 商品編號＝索引＋1，這裡的 i 已經是索引＋1 */
        info.pokemon_id = htonl(l->pokemon);
        info.seller     = htonl(l->seller);
        info.price      = htonl(l->price);
        info.end_time   = htonl(l->end_time);
        info.species    = htons(p->species);
        info.level      = p->level;
        info.rarity     = p->rarity;
        info.type       = l->type;
        memcpy(items + count * sizeof(info), &info, sizeof(info));
        count++;
    }
    market_unlock(m);

    put_u32(out, count);
    *out_len = (uint32_t)(4 + count * sizeof(listing_info_t));
    return ST_OK;
}

/* 檢查 user 能不能把這隻寶可夢拿去上架或拍賣（呼叫前要先拿鎖） */
uint16_t market_check_listable_locked(market_t *m, uint32_t user, uint32_t pokemon_id)
{
    if (pokemon_id >= m->pokemon_count) {
        return ST_NOT_FOUND;
    }
    const pokemon_t *p = &m->pokemon[pokemon_id];
    if (p->owner != user) {
        return ST_NOT_OWNER;
    }
    if (p->listing != 0) {
        return ST_ALREADY_LISTED;   /* 一隻寶可夢同時只能有一個上架或拍賣 */
    }
    if (m->listing_count >= MAX_LISTINGS) {
        return ST_SERVER_BUSY;      /* 商品陣列滿了 */
    }
    return ST_OK;
}

/* 新增一筆商品並回傳商品編號（呼叫前要先拿鎖，並已通過 market_check_listable_locked） */
uint32_t market_new_listing_locked(market_t *m, uint32_t user, uint32_t pokemon_id,
                                   uint8_t type, uint32_t price, uint32_t end_time)
{
    uint32_t id = m->listing_count + 1;   /* 商品編號從 1 開始，0 代表「沒有上架」 */
    listing_t *l = &m->listings[id - 1];
    l->pokemon    = pokemon_id;
    l->seller     = user;
    l->price      = price;
    l->top_bidder = -1;
    l->end_time   = end_time;
    l->type       = type;
    l->status     = L_OPEN;
    m->listing_count = id;
    m->pokemon[pokemon_id].listing = id;
    return id;
}

/* 寫一筆交易紀錄（呼叫前要先拿鎖）。陣列滿了就只記 log，不影響金幣和寶可夢的轉移 */
void market_add_trade_locked(market_t *m, uint32_t listing_id, uint32_t buyer, uint32_t price)
{
    if (m->trade_count >= MAX_TRADES) {
        log_error("交易紀錄已滿（%d 筆），商品 #%u 的成交沒有寫進紀錄", MAX_TRADES, (unsigned)listing_id);
        return;
    }
    const listing_t *l = &m->listings[listing_id - 1];
    trade_t *t = &m->trades[m->trade_count];
    t->listing = listing_id;
    t->pokemon = l->pokemon;
    t->seller  = l->seller;
    t->buyer   = buyer;
    t->price   = price;
    t->time    = market_now();
    m->trade_count++;
}

uint16_t market_sell(market_t *m, uint32_t user, uint32_t pokemon_id, uint32_t price, uint32_t *listing_id)
{
    if (price < PRICE_MIN || price > PRICE_MAX) {
        return ST_BAD_REQUEST;
    }
    market_lock(m);
    auction_settle_locked(m, market_now());   /* 這隻寶可夢可能剛好拍賣到期，先結算 */
    uint16_t rc = market_check_listable_locked(m, user, pokemon_id);
    if (rc == ST_OK) {
        *listing_id = market_new_listing_locked(m, user, pokemon_id, LIST_FIXED, price, 0);
    }
    market_unlock(m);
    return rc;
}

uint16_t market_cancel(market_t *m, uint32_t user, uint32_t listing_id)
{
    if (listing_id == 0 || listing_id > MAX_LISTINGS) {
        return ST_NOT_FOUND;
    }
    uint16_t rc = ST_OK;

    market_lock(m);
    auction_settle_locked(m, market_now());
    listing_t *l = &m->listings[listing_id - 1];
    if (listing_id > m->listing_count) {
        rc = ST_NOT_FOUND;
    } else if (l->seller != user) {
        rc = ST_NOT_OWNER;
    } else if (l->status != L_OPEN) {
        rc = ST_ALREADY_SOLD;
    } else if (l->type == LIST_AUCTION && l->top_bidder >= 0) {
        rc = ST_ALREADY_SOLD;   /* 拍賣已經有人出價，賣家不能反悔（沒有專用狀態碼，借用「已被買走」） */
    } else {
        l->status = L_CANCELLED;
        m->pokemon[l->pokemon].listing = 0;   /* 寶可夢回到「沒有上架」 */
        if (l->type == LIST_AUCTION) {
            m->open_auctions--;
        }
    }
    market_unlock(m);
    return rc;
}

/*
 * 下訂購買：五個步驟在同一次加鎖內完成（ACID 的原子性與隔離性）
 *   1. 買家付錢  2. 賣家收錢  3. 寶可夢過戶  4. 商品標記售出  5. 寫交易紀錄
 * 如果不加鎖，兩個 worker 可能同時看到「商品還在上架中」，結果同一隻寶可夢被賣兩次。
 */
uint16_t market_buy(market_t *m, uint32_t buyer, uint32_t listing_id, buy_resp_t *out)
{
    if (listing_id == 0 || listing_id > MAX_LISTINGS) {
        return ST_BAD_REQUEST;
    }
    uint16_t rc = ST_OK;

    market_lock(m);
    listing_t *l = &m->listings[listing_id - 1];
    if (listing_id > m->listing_count || l->type != LIST_FIXED) {
        rc = ST_NOT_FOUND;            /* 拍賣品不能用 BUY 買，要用 BID 出價 */
    } else if (l->status != L_OPEN) {
        rc = ST_ALREADY_SOLD;
    } else if (l->seller == buyer) {
        rc = ST_BUY_OWN;
    } else if (m->users[buyer].coins < l->price) {
        rc = ST_NO_MONEY;
    } else if (m->trade_count >= MAX_TRADES) {
        rc = ST_SERVER_BUSY;
    } else {
#ifdef NO_LOCK
        /* 不加鎖的對照版：在「檢查狀態」和「標記售出」之間故意停 100 微秒，
         * 放大兩個 worker 同時通過檢查的機會，讓重複成交更容易發生 */
        usleep(100);
#endif
        pokemon_t *p = &m->pokemon[l->pokemon];
        m->users[buyer].coins     -= l->price;   /* 1. 買家付錢 */
        m->users[l->seller].coins += l->price;   /* 2. 賣家收錢 */
        p->owner   = buyer;                      /* 3. 寶可夢過戶 */
        p->listing = 0;
        l->status  = L_SOLD;                     /* 4. 商品標記售出 */
        market_add_trade_locked(m, listing_id, buyer, l->price);   /* 5. 寫交易紀錄 */

        out->pokemon_id = htonl(l->pokemon);
        out->coins_left = htonl(m->users[buyer].coins);
    }
    market_unlock(m);
    return rc;
}

uint16_t market_history(market_t *m, uint32_t user, uint8_t *out, uint32_t *out_len)
{
    uint32_t count = 0;
    uint8_t *items = out + 4;

    market_lock(m);
    auction_settle_locked(m, market_now());
    /* 從最新的交易往前找，找到 20 筆和自己有關的就停 */
    for (uint32_t i = m->trade_count; i > 0 && count < HISTORY_MAX; i--) {
        const trade_t *t = &m->trades[i - 1];
        if (t->buyer != user && t->seller != user) {
            continue;
        }
        const pokemon_t *p = &m->pokemon[t->pokemon];
        trade_info_t info;
        memset(&info, 0, sizeof(info));
        info.listing_id = htonl(t->listing);
        info.pokemon_id = htonl(t->pokemon);
        info.seller     = htonl(t->seller);
        info.buyer      = htonl(t->buyer);
        info.price      = htonl(t->price);
        info.time       = htonl(t->time);
        info.species    = htons(p->species);
        info.level      = p->level;
        info.rarity     = p->rarity;
        memcpy(items + count * sizeof(info), &info, sizeof(info));
        count++;
    }
    market_unlock(m);

    put_u32(out, count);
    *out_len = (uint32_t)(4 + count * sizeof(trade_info_t));
    return ST_OK;
}

/*
 * Server 統計：用三個數字證明資料一致
 *   金幣總量＝所有人的金幣＋進行中拍賣凍結的最高出價，永遠是 1,000,000
 *   寶可夢總數＝有主人的寶可夢，永遠是 3000
 *   重複成交＝同一個商品「多賣出」的次數（賣 1 次算 0、賣 3 次算 2），永遠是 0
 */
void market_stats(market_t *m, stats_resp_t *out)
{
    static uint16_t sold_times[MAX_LISTINGS + 1];   /* 每個商品成交幾次；static 放在全域區，不占 stack */
    uint64_t coins = 0;
    uint32_t pokemon = 0;
    uint32_t double_sold = 0;
    uint32_t trades;

    memset(out, 0, sizeof(*out));
    memset(sold_times, 0, sizeof(sold_times));

    market_lock(m);
    auction_settle_locked(m, market_now());
    for (uint32_t u = 0; u < MAX_USERS; u++) {
        coins += m->users[u].coins;
    }
    for (uint32_t i = 0; i < m->listing_count; i++) {
        const listing_t *l = &m->listings[i];
        if (l->type == LIST_AUCTION && l->status == L_OPEN && l->top_bidder >= 0) {
            coins += l->price;   /* 拍賣中被凍結的出價，還沒交給任何人，但也要算進總量 */
        }
    }
    for (uint32_t i = 0; i < m->pokemon_count; i++) {
        if (m->pokemon[i].owner < MAX_USERS) {
            pokemon++;
        }
    }
    trades = m->trade_count;
    for (uint32_t i = 0; i < trades; i++) {
        uint32_t lid = m->trades[i].listing;
        if (lid >= 1 && lid <= MAX_LISTINGS) {
            sold_times[lid]++;
            if (sold_times[lid] >= 2) {
                double_sold++;   /* 第一次成交是正常的，第二次以後每一次都是「重複成交」 */
            }
        }
    }
    market_unlock(m);

    /* 請求統計：每個 worker 槽位只寫自己那格，加總就是總請求數 */
    uint64_t total = 0;
    uint32_t used = 0;
    for (int s = 0; s < MAX_WORKERS; s++) {
        uint64_t req = atomic_load(&m->workers[s].requests);
        total += req;
        out->worker_requests[s] = htonl((uint32_t)req);
        if (req > 0 || atomic_load(&m->workers[s].state) != SLOT_EMPTY) {
            used = (uint32_t)s + 1;
        }
    }

    out->total_requests = htonl((uint32_t)total);
    out->trade_count    = htonl(trades);
    out->total_coins    = htonl((uint32_t)coins);
    out->pokemon_count  = htonl(pokemon);
    out->double_sold    = htonl(double_sold);
    out->worker_count   = htonl(used);
}
