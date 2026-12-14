/*
 * menu.c —— 互動式文字選單（A 負責）
 *
 * 流程：連線 → 登入（最多 3 次）→ 主選單迴圈（印選單 → 讀數字 → 送封包 → 印結果）
 *
 * 幾個設計重點：
 *   1. 讀輸入一律用 fgets＋strtol，不用 scanf：打錯字不會留垃圾在輸入裡害選單無限重印。
 *   2. 中文表格依「畫面格數」對齊：printf 的 %-10s 是用 bytes 算寬度，中文一個字 3 bytes 卻只占 2 格，會歪。
 *   3. 心跳（加分）：等使用者輸入時用 poll() 最多等 2 秒，沒輸入就送一個 HEARTBEAT，
 *      Server 才不會因為閒置 5 秒把連線關掉，也能及早發現斷線。
 *   4. 自動重連（加分）：發現斷線就自動重新連線並重新登入；重試 5 次都失敗才結束程式。
 *   5. 封包一律開 XOR 加密（加分）：proto_send 的 encrypt 參數設 1。
 */
#include "menu.h"
#include "log.h"
#include "net.h"
#include "pokedex.h"
#include "protocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MENU_TIMEOUT_SEC  5      /* 每個請求最多等 5 秒 */
#define HEARTBEAT_MS      2000   /* 等使用者輸入時，每 2 秒送一次心跳 */
#define RECONNECT_TRIES   5      /* 斷線時最多重試 5 次，每次間隔 1 秒 */
#define LOGIN_TRIES       3
#define ENCRYPT           1      /* 封包一律 XOR 加密 */
#define PAGE_SIZE         100    /* Server 一頁回傳 100 筆商品 */

typedef struct {
    const char *host;
    uint16_t    port;
    int         fd;              /* -1＝目前沒有連線 */
    uint32_t    req_id;          /* 請求編號，從 1 開始每次加 1 */
    int         logged_in;
    char        username[32];    /* 記住帳號密碼，斷線重連時自動重新登入 */
    char        password[32];
    uint32_t    user_id;
    uint32_t    coins;
    int         echo;            /* stdin 不是終端機（例如用腳本餵輸入）時，把讀到的內容印出來，紀錄才看得懂 */
} session_t;

/* 送請求的結果 */
enum { REQ_OK = 0, REQ_RETRY = 1, REQ_LOST = -1 };
/* 讀輸入的結果 */
enum { IN_EOF = 0, IN_OK = 1, IN_BAD = 2, IN_LOST = -1 };

/* ===================== 中文對齊 ===================== */

/*
 * 算一個 UTF-8 字串在畫面上占幾格。看每個字元第一個 byte 的範圍：
 *   0x00～0x7F：英數字（1 byte）占 1 格
 *   0xC0～0xDF：2 bytes 的字元（例如 é）占 1 格
 *   0xE0～0xEF：3 bytes 的字元（中文）占 2 格
 *   0xF0～0xF7：4 bytes 的字元（emoji）占 2 格
 *   0x80～0xBF：字元的後半段，不算
 */
static int display_width(const char *s)
{
    int width = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        if (*p < 0x80) {
            width += 1;
        } else if (*p >= 0xC0 && *p <= 0xDF) {
            width += 1;
        } else if (*p >= 0xE0 && *p <= 0xEF) {
            width += 2;
        } else if (*p >= 0xF0 && *p <= 0xF7) {
            width += 2;
        }
    }
    return width;
}

/* 靠左印出，後面補空白到 width 格 */
static void print_padded(const char *s, int width)
{
    fputs(s, stdout);
    for (int i = display_width(s); i < width; i++) {
        putchar(' ');
    }
}

/* 靠右印出，前面補空白到 width 格 */
static void print_right(const char *s, int width)
{
    for (int i = display_width(s); i < width; i++) {
        putchar(' ');
    }
    fputs(s, stdout);
}

static void print_right_num(uint32_t v, int width)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "%u", (unsigned)v);
    print_right(buf, width);
}

/* ===================== Body 小工具 ===================== */

static uint32_t get_u32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));   /* Body 不保證對齊，用 memcpy 最安全 */
    return ntohl(v);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    uint32_t n = htonl(v);
    memcpy(p, &n, sizeof(n));
}

static void print_error(uint16_t status)
{
    printf("失敗：%s\n", proto_status_str(status));
}

/* ===================== 連線、送請求、斷線重連 ===================== */

static int open_connection(session_t *s)
{
    s->fd = net_connect(s->host, s->port);
    if (s->fd < 0) {
        return -1;
    }
    /* 5 秒逾時：Server 當掉或網路塞住時不會永遠卡在 recv */
    if (net_set_timeout(s->fd, MENU_TIMEOUT_SEC) < 0) {
        close(s->fd);
        s->fd = -1;
        return -1;
    }
    return 0;
}

static void close_connection(session_t *s)
{
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
}

/* 送一個請求並收回應（不處理斷線）。resp 要有 PROTO_MAX_BODY bytes，或傳 NULL。回傳 PROTO_* */
static int send_and_recv(session_t *s, uint16_t op, const void *body, uint32_t len,
                         uint16_t *status, uint8_t *resp, uint32_t *resp_len)
{
    uint8_t scratch[PROTO_MAX_BODY];
    if (resp == NULL) {
        resp = scratch;
    }
    if (s->fd < 0) {
        return PROTO_CLOSED;
    }
    uint32_t id = ++s->req_id;
    int rc = proto_send(s->fd, op, 0, id, body, len, ENCRYPT);
    if (rc != PROTO_OK) {
        return rc;
    }
    pkt_header_t h;
    rc = proto_recv(s->fd, &h, resp, PROTO_MAX_BODY);
    if (rc != PROTO_OK) {
        return rc;
    }
    /* 檢查回應是不是這個請求的：opcode 要等於「請求 | 0x8000」，req_id 要一樣 */
    if (h.opcode != (uint16_t)(op | OP_RESPONSE) || h.req_id != id) {
        return PROTO_BAD_PACKET;
    }
    *status = h.status;
    if (resp_len != NULL) {
        *resp_len = h.length;
    }
    return PROTO_OK;
}

static int send_login(session_t *s, uint16_t *status)
{
    login_req_t req;
    memset(&req, 0, sizeof(req));   /* 字串不足的部分補 0 */
    snprintf(req.username, sizeof(req.username), "%s", s->username);
    snprintf(req.password, sizeof(req.password), "%s", s->password);

    uint8_t resp[PROTO_MAX_BODY];
    uint32_t len = 0;
    int rc = send_and_recv(s, OP_LOGIN, &req, sizeof(req), status, resp, &len);
    if (rc == PROTO_OK && *status == ST_OK && len == sizeof(login_resp_t)) {
        s->user_id = get_u32(resp);
        s->coins   = get_u32(resp + 4);
    }
    return rc;
}

/* 發現斷線：自動重新連線，登入過的話也自動重新登入。成功回傳 0，重試都失敗回傳 -1 */
static int reconnect(session_t *s)
{
    close_connection(s);
    printf("\n[連線] 與伺服器的連線中斷，正在自動重新連線…\n");
    for (int i = 1; i <= RECONNECT_TRIES; i++) {
        if (i > 1) {
            sleep(1);
        }
        if (open_connection(s) < 0) {
            printf("[連線] 第 %d 次重新連線失敗\n", i);
            continue;
        }
        if (!s->logged_in) {
            printf("[連線] 已重新連線\n");
            return 0;
        }
        uint16_t st = 0;
        int rc = send_login(s, &st);
        if (rc == PROTO_OK && st == ST_OK) {
            printf("[連線] 已重新連線並重新登入 %s\n", s->username);
            return 0;
        }
        close_connection(s);
        if (rc == PROTO_OK) {
            printf("[連線] 重新登入失敗：%s\n", proto_status_str(st));
            break;
        }
        printf("[連線] 第 %d 次重新登入失敗\n", i);
    }
    printf("[連線] 無法重新連線到伺服器 %s:%u，程式結束\n", s->host, (unsigned)s->port);
    return -1;
}

/*
 * 送一個請求；斷線時自動重新連線，但「不會自動重送」：
 * 例如 BUY 可能其實已經成交、只是回應在路上丟了，自動重送就變成買兩次，所以請使用者自己再操作一次。
 */
static int request(session_t *s, uint16_t op, const void *body, uint32_t len,
                   uint16_t *status, uint8_t *resp, uint32_t *resp_len)
{
    if (send_and_recv(s, op, body, len, status, resp, resp_len) == PROTO_OK) {
        return REQ_OK;
    }
    if (reconnect(s) == 0) {
        printf("[連線] 剛才的操作沒有完成，請再操作一次\n");
        return REQ_RETRY;
    }
    return REQ_LOST;
}

/* ===================== 讀輸入（等的時候送心跳） ===================== */

/* 印出提示並讀一行（去掉結尾換行）。等待期間每 2 秒送一次心跳，斷線就自動重連 */
static int read_line(session_t *s, const char *prompt, char *buf, size_t size)
{
    fputs(prompt, stdout);
    fflush(stdout);   /* 提示文字沒有換行，要手動 fflush 才會馬上出現在畫面上 */

    for (;;) {
        struct pollfd pfd;
        pfd.fd = STDIN_FILENO;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int n = poll(&pfd, 1, HEARTBEAT_MS);   /* 最多等 2 秒 */
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return IN_EOF;
        }
        if (n == 0) {
            /* 2 秒內沒有輸入：送心跳。不管回什麼狀態碼，有回應就代表連線還活著 */
            uint16_t st;
            if (send_and_recv(s, OP_HEARTBEAT, NULL, 0, &st, NULL, NULL) != PROTO_OK) {
                if (reconnect(s) != 0) {
                    return IN_LOST;
                }
                fputs(prompt, stdout);
                fflush(stdout);
            }
            continue;
        }

        if (fgets(buf, (int)size, stdin) == NULL) {
            if (s->echo) {
                printf("\n");
            }
            return IN_EOF;   /* Ctrl+D：當作登出 */
        }
        size_t len = strlen(buf);
        if (len > 0 && buf[len - 1] == '\n') {
            buf[--len] = '\0';
        } else if (len == size - 1) {
            int c;
            while ((c = getchar()) != '\n' && c != EOF) {
                /* 一行太長：把剩下的讀掉丟棄，才不會被當成下一次的輸入 */
            }
        }
        if (s->echo) {
            printf("%s\n", buf);
        }
        return IN_OK;
    }
}

/* 讀一個整數：不是數字就提示並回傳 IN_BAD */
static int read_number(session_t *s, const char *prompt, long *out)
{
    char line[64];
    int r = read_line(s, prompt, line, sizeof(line));
    if (r != IN_OK) {
        return r;
    }
    char *end;
    errno = 0;
    long v = strtol(line, &end, 10);
    while (*end == ' ' || *end == '\t') {
        end++;
    }
    /* end == line 代表一個數字都沒讀到；*end != '\0' 代表數字後面還有別的字 */
    if (end == line || *end != '\0' || errno != 0) {
        printf("請輸入數字\n");
        return IN_BAD;
    }
    *out = v;
    return IN_OK;
}

/* 讀輸入的結果換成「要不要離開這個功能」：斷線且重連失敗才是 REQ_LOST */
static int input_to_req(int in)
{
    return (in == IN_LOST) ? REQ_LOST : REQ_OK;
}

/* ===================== 1. 我的背包 ===================== */

static int show_bag(session_t *s)
{
    uint8_t resp[PROTO_MAX_BODY];
    uint32_t len = 0;
    uint16_t st;
    int r = request(s, OP_MY_BAG, NULL, 0, &st, resp, &len);
    if (r != REQ_OK) {
        return r;
    }
    if (st != ST_OK || len < sizeof(bag_resp_head_t)) {
        print_error(st);
        return REQ_OK;
    }
    s->coins = get_u32(resp);
    uint32_t count = get_u32(resp + 4);
    if (count > (len - 8) / sizeof(pokemon_info_t)) {
        count = (len - 8) / sizeof(pokemon_info_t);
    }

    printf("\n=== 我的背包 ===   金幣 %u、寶可夢 %u 隻\n", (unsigned)s->coins, (unsigned)count);
    if (count == 0) {
        printf("（背包是空的）\n");
        return REQ_OK;
    }
    print_right("編號", 4);
    printf("  ");
    print_padded("寶可夢", 10);
    print_padded("等級", 7);
    print_padded("稀有度", 8);
    printf("備註\n");
    for (uint32_t k = 0; k < count; k++) {
        pokemon_info_t p;
        memcpy(&p, resp + 8 + k * sizeof(p), sizeof(p));
        uint32_t id = ntohl(p.pokemon_id);
        uint32_t listing = ntohl(p.listing);
        char level[16];
        snprintf(level, sizeof(level), "Lv.%u", (unsigned)p.level);

        print_right_num(id, 4);
        printf("  ");
        print_padded(pokedex_name(ntohs(p.species)), 10);
        print_padded(level, 7);
        print_padded(rarity_name(p.rarity), 8);
        if (listing != 0) {
            printf("上架中（商品 #%u）", (unsigned)listing);
        }
        /* 每人一開始的 3 隻寶可夢編號是 3×使用者編號 ～ 3×使用者編號+2，就算抽到三隻綠毛蟲也叫「御三家」 */
        if (id / 3 == s->user_id) {
            printf("%s御三家", listing != 0 ? "、" : "");
        }
        printf("\n");
    }
    return REQ_OK;
}

/* ===================== 2. 逛市場 ===================== */

static void print_market_header(int auction_view)
{
    print_right("編號", 5);
    printf("  ");
    print_padded("寶可夢", 10);
    print_padded("等級", 7);
    print_padded("稀有度", 8);
    print_padded("賣家", 13);
    print_right(auction_view ? "最高價" : "價格", 6);
    printf("  %s\n", auction_view ? "剩餘時間" : "類型");
}

static void print_market_row(const listing_info_t *l, int auction_view)
{
    char level[16], seller[24];
    snprintf(level, sizeof(level), "Lv.%u", (unsigned)l->level);
    snprintf(seller, sizeof(seller), "trainer%04u", (unsigned)ntohl(l->seller));

    print_right_num(ntohl(l->listing_id), 5);
    printf("  ");
    print_padded(pokedex_name(ntohs(l->species)), 10);
    print_padded(level, 7);
    print_padded(rarity_name(l->rarity), 8);
    print_padded(seller, 13);
    print_right_num(ntohl(l->price), 6);
    if (l->type == 1) {
        long left = (long)ntohl(l->end_time) - (long)time(NULL);
        if (left > 0) {
            printf("  %s剩 %ld 秒\n", auction_view ? "" : "拍賣，", left);
        } else {
            printf("  %s已到期，等待結算\n", auction_view ? "" : "拍賣，");
        }
    } else {
        printf("  一口價\n");
    }
}

/* 取一頁市場資料，*count 是這一頁的筆數 */
static int fetch_market(session_t *s, uint32_t rarity, uint32_t page, uint8_t *resp,
                        uint32_t *count, uint16_t *st)
{
    uint8_t body[8];
    put_u32(body, rarity);
    put_u32(body + 4, page);
    uint32_t len = 0;
    int r = request(s, OP_MARKET, body, sizeof(body), st, resp, &len);
    *count = 0;
    if (r == REQ_OK && *st == ST_OK && len >= 4) {
        *count = get_u32(resp);
        if (*count > (len - 4) / sizeof(listing_info_t)) {
            *count = (len - 4) / sizeof(listing_info_t);
        }
    }
    return r;
}

static int browse_market(session_t *s)
{
    long rarity = 0;
    int in = read_number(s, "稀有度篩選（0 全部、1 普通、2 稀有、3 傳說）：", &rarity);
    if (in != IN_OK) {
        return input_to_req(in);
    }
    if (rarity < 0 || rarity > RARITY_LEGENDARY) {
        printf("請輸入 0～3\n");
        return REQ_OK;
    }

    uint32_t page = 0;
    for (;;) {
        uint8_t resp[PROTO_MAX_BODY];
        uint32_t count = 0;
        uint16_t st = ST_OK;
        int r = fetch_market(s, (uint32_t)rarity, page, resp, &count, &st);
        if (r != REQ_OK) {
            return r;
        }
        if (st != ST_OK) {
            print_error(st);
            return REQ_OK;
        }
        printf("\n=== 市場（%s，第 %u 頁）===\n",
               rarity == 0 ? "全部" : rarity_name((uint8_t)rarity), (unsigned)page + 1);
        if (count == 0) {
            printf("%s\n", page == 0 ? "目前沒有上架中的商品" : "沒有更多商品了");
        } else {
            print_market_header(0);
            for (uint32_t k = 0; k < count; k++) {
                listing_info_t l;
                memcpy(&l, resp + 4 + k * sizeof(l), sizeof(l));
                print_market_row(&l, 0);
            }
        }

        char line[16];
        in = read_line(s, "n 下一頁、p 上一頁、直接按 Enter 回主選單：", line, sizeof(line));
        if (in != IN_OK) {
            return input_to_req(in);
        }
        if (strcmp(line, "n") == 0) {
            if (count == PAGE_SIZE) {
                page++;
            } else {
                printf("已經是最後一頁\n");
            }
        } else if (strcmp(line, "p") == 0) {
            if (page > 0) {
                page--;
            }
        } else {
            return REQ_OK;
        }
    }
}

/* ===================== 3. 上架、4. 下架、5. 下訂購買 ===================== */

/* 讀一個「編號」（0～4294967295）；不合法回傳 0 */
static int read_id(session_t *s, const char *prompt, uint32_t *id, int *result)
{
    long v = 0;
    int in = read_number(s, prompt, &v);
    if (in != IN_OK) {
        *result = input_to_req(in);
        return 0;
    }
    if (v < 0 || v > 0xFFFFFFFFL) {
        printf("編號不正確\n");
        *result = REQ_OK;
        return 0;
    }
    *id = (uint32_t)v;
    return 1;
}

static int sell(session_t *s)
{
    uint32_t pokemon_id = 0, price = 0;
    int result = REQ_OK;
    if (!read_id(s, "要上架的寶可夢編號（可以先用「1. 我的背包」查）：", &pokemon_id, &result) ||
        !read_id(s, "一口價（1～99999 金幣）：", &price, &result)) {
        return result;
    }
    if (price < 1 || price > 99999) {
        printf("價格要在 1～99999 之間\n");
        return REQ_OK;
    }
    uint8_t body[8], resp[PROTO_MAX_BODY];
    put_u32(body, pokemon_id);
    put_u32(body + 4, price);
    uint16_t st;
    uint32_t len = 0;
    int r = request(s, OP_SELL, body, sizeof(body), &st, resp, &len);
    if (r != REQ_OK) {
        return r;
    }
    if (st == ST_OK && len == 4) {
        printf("上架成功！商品編號 #%u，價格 %u 金幣\n", (unsigned)get_u32(resp), (unsigned)price);
    } else {
        print_error(st);
    }
    return REQ_OK;
}

static int cancel(session_t *s)
{
    uint32_t listing = 0;
    int result = REQ_OK;
    if (!read_id(s, "要下架的商品編號：", &listing, &result)) {
        return result;
    }
    uint8_t body[4];
    put_u32(body, listing);
    uint16_t st;
    int r = request(s, OP_CANCEL, body, sizeof(body), &st, NULL, NULL);
    if (r != REQ_OK) {
        return r;
    }
    if (st == ST_OK) {
        printf("已下架商品 #%u，寶可夢回到背包\n", (unsigned)listing);
    } else if (st == ST_ALREADY_SOLD) {
        printf("失敗：%s（已有人出價的拍賣也不能取消）\n", proto_status_str(st));
    } else {
        print_error(st);
    }
    return REQ_OK;
}

static int buy(session_t *s)
{
    uint32_t listing = 0;
    int result = REQ_OK;
    if (!read_id(s, "要購買的商品編號：", &listing, &result)) {
        return result;
    }
    uint8_t body[4], resp[PROTO_MAX_BODY];
    put_u32(body, listing);
    uint16_t st;
    uint32_t len = 0;
    int r = request(s, OP_BUY, body, sizeof(body), &st, resp, &len);
    if (r != REQ_OK) {
        return r;
    }
    if (st == ST_OK && len == sizeof(buy_resp_t)) {
        s->coins = get_u32(resp + 4);
        printf("購買成功！寶可夢 #%u 已經放進背包，剩下 %u 金幣\n",
               (unsigned)get_u32(resp), (unsigned)s->coins);
    } else {
        print_error(st);
    }
    return REQ_OK;
}

/* ===================== 6. 交易紀錄 ===================== */

static int show_history(session_t *s)
{
    uint8_t resp[PROTO_MAX_BODY];
    uint32_t len = 0;
    uint16_t st;
    int r = request(s, OP_HISTORY, NULL, 0, &st, resp, &len);
    if (r != REQ_OK) {
        return r;
    }
    if (st != ST_OK || len < 4) {
        print_error(st);
        return REQ_OK;
    }
    uint32_t count = get_u32(resp);
    if (count > (len - 4) / sizeof(trade_info_t)) {
        count = (len - 4) / sizeof(trade_info_t);
    }
    printf("\n=== 交易紀錄（最近 %u 筆）===\n", (unsigned)count);
    if (count == 0) {
        printf("（還沒有任何交易）\n");
        return REQ_OK;
    }
    print_padded("時間", 13);
    print_right("商品", 5);
    printf("  ");
    print_padded("寶可夢", 10);
    print_padded("等級", 7);
    print_padded("買賣", 6);
    print_padded("對象", 13);
    print_right("價格", 6);
    printf("\n");
    for (uint32_t k = 0; k < count; k++) {
        trade_info_t t;
        memcpy(&t, resp + 4 + k * sizeof(t), sizeof(t));
        time_t when = (time_t)ntohl(t.time);
        struct tm tm_when;
        localtime_r(&when, &tm_when);
        char when_str[32], level[16], other[24];
        strftime(when_str, sizeof(when_str), "%m/%d %H:%M", &tm_when);
        snprintf(level, sizeof(level), "Lv.%u", (unsigned)t.level);
        int i_bought = (ntohl(t.buyer) == s->user_id);
        snprintf(other, sizeof(other), "trainer%04u",
                 (unsigned)(i_bought ? ntohl(t.seller) : ntohl(t.buyer)));

        print_padded(when_str, 13);
        print_right_num(ntohl(t.listing_id), 5);
        printf("  ");
        print_padded(pokedex_name(ntohs(t.species)), 10);
        print_padded(level, 7);
        print_padded(i_bought ? "買入" : "賣出", 6);
        print_padded(other, 13);
        print_right_num(ntohl(t.price), 6);
        printf("\n");
    }
    return REQ_OK;
}

/* ===================== 7. 拍賣場（加分） ===================== */

static int list_auctions(session_t *s)
{
    int shown = 0;
    for (uint32_t page = 0; page < 50; page++) {
        uint8_t resp[PROTO_MAX_BODY];
        uint32_t count = 0;
        uint16_t st = ST_OK;
        int r = fetch_market(s, 0, page, resp, &count, &st);
        if (r != REQ_OK) {
            return r;
        }
        if (st != ST_OK) {
            print_error(st);
            return REQ_OK;
        }
        for (uint32_t k = 0; k < count; k++) {
            listing_info_t l;
            memcpy(&l, resp + 4 + k * sizeof(l), sizeof(l));
            if (l.type != 1) {
                continue;   /* MARKET 回傳的商品裡 type＝1 的才是拍賣 */
            }
            if (shown == 0) {
                printf("\n=== 進行中的拍賣 ===\n");
                print_market_header(1);
            }
            print_market_row(&l, 1);
            shown++;
        }
        if (count < PAGE_SIZE) {
            break;   /* 最後一頁 */
        }
    }
    if (shown == 0) {
        printf("目前沒有進行中的拍賣\n");
    }
    return REQ_OK;
}

static int create_auction(session_t *s)
{
    uint32_t pokemon_id = 0, price = 0, seconds = 0;
    int result = REQ_OK;
    if (!read_id(s, "要拍賣的寶可夢編號：", &pokemon_id, &result) ||
        !read_id(s, "起標價（1～99999 金幣）：", &price, &result) ||
        !read_id(s, "拍賣秒數（30～600）：", &seconds, &result)) {
        return result;
    }
    if (price < 1 || price > 99999 || seconds < 30 || seconds > 600) {
        printf("起標價要在 1～99999、秒數要在 30～600 之間\n");
        return REQ_OK;
    }
    uint8_t body[12], resp[PROTO_MAX_BODY];
    put_u32(body, pokemon_id);
    put_u32(body + 4, price);
    put_u32(body + 8, seconds);
    uint16_t st;
    uint32_t len = 0;
    int r = request(s, OP_AUCTION, body, sizeof(body), &st, resp, &len);
    if (r != REQ_OK) {
        return r;
    }
    if (st == ST_OK && len == 4) {
        printf("拍賣建立成功！商品編號 #%u，起標價 %u，%u 秒後結標\n",
               (unsigned)get_u32(resp), (unsigned)price, (unsigned)seconds);
    } else {
        print_error(st);
    }
    return REQ_OK;
}

static int place_bid(session_t *s)
{
    uint32_t listing = 0, amount = 0;
    int result = REQ_OK;
    if (!read_id(s, "要出價的拍賣商品編號：", &listing, &result) ||
        !read_id(s, "出價金額：", &amount, &result)) {
        return result;
    }
    uint8_t body[8], resp[PROTO_MAX_BODY];
    put_u32(body, listing);
    put_u32(body + 4, amount);
    uint16_t st;
    uint32_t len = 0;
    int r = request(s, OP_BID, body, sizeof(body), &st, resp, &len);
    if (r != REQ_OK) {
        return r;
    }
    if (st == ST_OK && len == 4) {
        printf("出價成功！目前最高價 %u（這些金幣先凍結，被別人超過會自動退回）\n", (unsigned)get_u32(resp));
    } else if (st == ST_BID_TOO_LOW && len == 4) {
        printf("失敗：%s（目前最高價 %u）\n", proto_status_str(st), (unsigned)get_u32(resp));
    } else {
        print_error(st);
    }
    return REQ_OK;
}

static int auction_menu(session_t *s)
{
    for (;;) {
        printf("\n=== 拍賣場 ===\n");
        printf("1. 拍賣中的商品    2. 建立拍賣\n");
        printf("3. 出價            0. 回主選單\n");
        long choice = 0;
        int in = read_number(s, "請選擇：", &choice);
        if (in == IN_BAD) {
            continue;
        }
        if (in != IN_OK) {
            return input_to_req(in);
        }
        int r = REQ_OK;
        switch (choice) {
        case 1: r = list_auctions(s);  break;
        case 2: r = create_auction(s); break;
        case 3: r = place_bid(s);      break;
        case 0: return REQ_OK;
        default: printf("沒有這個選項，請輸入 0～3\n"); break;
        }
        if (r == REQ_LOST) {
            return r;
        }
    }
}

/* ===================== 主程式 ===================== */

static void logout(session_t *s)
{
    uint16_t st;
    send_and_recv(s, OP_LOGOUT, NULL, 0, &st, NULL, NULL);   /* 送不出去也沒關係，反正要離開了 */
    close_connection(s);
    printf("已登出，下次見！\n");
}

/* 登入：成功回傳 0；按 Ctrl+D 放棄回傳 1；失敗太多次或斷線回傳 -1 */
static int login(session_t *s)
{
    for (int attempt = 1; attempt <= LOGIN_TRIES; attempt++) {
        int in = read_line(s, "帳號：", s->username, sizeof(s->username));
        if (in == IN_OK) {
            in = read_line(s, "密碼：", s->password, sizeof(s->password));
        }
        if (in == IN_EOF) {
            printf("沒有登入，掰掰！\n");
            return 1;    /* Ctrl+D：使用者自己不想登入，算正常離開 */
        }
        if (in != IN_OK) {
            return -1;   /* 斷線而且重連失敗 */
        }
        uint16_t st = 0;
        if (send_login(s, &st) != PROTO_OK) {
            if (reconnect(s) != 0) {
                return -1;
            }
            printf("登入請求沒有完成，請再輸入一次\n");
            continue;
        }
        if (st == ST_OK) {
            s->logged_in = 1;
            printf("登入成功！歡迎 %s，你有 %u 金幣\n", s->username, (unsigned)s->coins);
            return 0;
        }
        printf("登入失敗：%s（還可以再試 %d 次）\n", proto_status_str(st), LOGIN_TRIES - attempt);
    }
    printf("登入失敗太多次，程式結束\n");
    return -1;
}

int menu_run(const char *host, uint16_t port)
{
    /* stdin 不要緩衝：poll() 看的是檔案描述子 0，如果 stdio 先把好幾行偷偷讀進自己的緩衝區，
     * poll 會以為沒有輸入而一直等。stdout 改成一行一行輸出，導到檔案時也能馬上看到。 */
    setvbuf(stdin, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IOLBF, 0);

    session_t s;
    memset(&s, 0, sizeof(s));
    s.host = host;
    s.port = port;
    s.fd = -1;
    s.echo = !isatty(STDIN_FILENO);

    printf("=== 寶可夢交易所 ===\n");
    printf("連線到 %s:%u …\n", host, (unsigned)port);
    if (open_connection(&s) < 0) {
        printf("無法連線到伺服器 %s:%u，請確認 Server 已經啟動\n", host, (unsigned)port);
        return 1;
    }
    printf("連線成功（封包有 CRC32 檢查碼、內容用 XOR 加密）\n");

    int lr = login(&s);
    if (lr != 0) {
        close_connection(&s);
        return (lr > 0) ? 0 : 1;
    }

    for (;;) {
        /* 每次回到主選單先更新金幣（拍賣出價、被別人買走商品都會改變金幣） */
        uint8_t resp[PROTO_MAX_BODY];
        uint32_t len = 0;
        uint16_t st;
        int r = request(&s, OP_MY_BAG, NULL, 0, &st, resp, &len);
        if (r == REQ_LOST) {
            return 1;
        }
        if (r == REQ_OK && st == ST_OK && len >= 4) {
            s.coins = get_u32(resp);
        }

        printf("\n=== 寶可夢交易所 ===   訓練家 %s ｜ 金幣 %u\n", s.username, (unsigned)s.coins);
        printf("1. 我的背包        2. 逛市場\n");
        printf("3. 上架寶可夢      4. 下架商品\n");
        printf("5. 下訂購買        6. 交易紀錄\n");
        printf("7. 拍賣場          0. 登出\n");

        long choice = 0;
        int in = read_number(&s, "請選擇：", &choice);
        if (in == IN_LOST) {
            return 1;
        }
        if (in == IN_EOF) {
            logout(&s);   /* Ctrl+D 視為登出 */
            return 0;
        }
        if (in == IN_BAD) {
            continue;
        }

        switch (choice) {
        case 1: r = show_bag(&s);      break;
        case 2: r = browse_market(&s); break;
        case 3: r = sell(&s);          break;
        case 4: r = cancel(&s);        break;
        case 5: r = buy(&s);           break;
        case 6: r = show_history(&s);  break;
        case 7: r = auction_menu(&s);  break;
        case 0:
            logout(&s);
            return 0;
        default:
            printf("沒有這個選項，請輸入 0～7\n");
            r = REQ_OK;
            break;
        }
        if (r == REQ_LOST) {
            return 1;
        }
    }
}
