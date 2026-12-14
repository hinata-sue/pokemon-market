/*
 * stress.c —— 多執行緒壓力測試（D 負責）
 *
 * 三種模式：
 *   混合交易（-t 100 -n 50）：100 個 thread 各登入不同帳號，同時送隨機的逛市場、查背包、上架、購買…
 *   搶購戰（--rush 100）     ：100 個 thread 同時下訂同一隻寶可夢，有鎖時只能有 1 人成功
 *   CRC 檢查（--corrupt）    ：故意送一個 CRC 錯誤的封包，確認 Server 會拒絕
 *
 * 「同時」怎麼做到：
 *   1. 所有 thread 先在 pthread_barrier 等齊，一起開始連線（100 條連線幾乎同時建立）。
 *   2. 每個 thread 登入完，在「集合點」（gate）等其他人，全部登入完才一起送請求。
 *      Server 的 worker 池會在這段時間長大到 100 個以上，所以 100 條連線是真的同時被服務。
 *      集合點最多等 2 秒：如果 Server 的 worker 不夠（例如 -m 1），先登入的人就先開始，不會卡死。
 */
#include "client.h"
#include "crypto.h"
#include "log.h"
#include "net.h"
#include "pokedex.h"

#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_USERS_ON_SERVER 1000
#define KEEP_IDS            16     /* 每個 thread 記住最多 16 個可以操作的編號 */

/* ===================== 連線小工具 ===================== */

int cli_connect(const char *host, uint16_t port)
{
    int fd = net_connect(host, port);
    if (fd < 0) {
        return -1;
    }
    if (net_set_timeout(fd, CLIENT_TIMEOUT_SEC) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int cli_request(int fd, uint32_t *req_id, uint16_t opcode, const void *body, uint32_t len,
                uint16_t *status, void *resp, uint32_t resp_max, uint32_t *resp_len)
{
    uint8_t scratch[PROTO_MAX_BODY];
    if (resp == NULL) {
        resp = scratch;              /* 呼叫者不需要回應內容，就收進暫存區丟掉 */
        resp_max = sizeof(scratch);
    }
    uint32_t id = ++(*req_id);
    int rc = proto_send(fd, opcode, 0, id, body, len, CLIENT_ENCRYPT);
    if (rc != PROTO_OK) {
        return rc;
    }
    pkt_header_t h;
    rc = proto_recv(fd, &h, resp, resp_max);
    if (rc != PROTO_OK) {
        return rc;
    }
    /* 回應的 opcode 要等於「請求 | 0x8000」，req_id 要一樣，才是這個請求的回應 */
    if (h.opcode != (uint16_t)(opcode | OP_RESPONSE) || h.req_id != id) {
        log_error("回應對不上：送出 %s（req_id=%u），收到 opcode 0x%04X（req_id=%u）",
                  proto_opcode_str(opcode), (unsigned)id, (unsigned)h.opcode, (unsigned)h.req_id);
        return PROTO_BAD_PACKET;
    }
    *status = h.status;
    if (resp_len != NULL) {
        *resp_len = h.length;
    }
    return PROTO_OK;
}

int cli_login(int fd, uint32_t *req_id, uint32_t user, uint16_t *status, uint32_t *coins)
{
    login_req_t req;
    memset(&req, 0, sizeof(req));   /* 字串不足的部分補 0 */
    snprintf(req.username, sizeof(req.username), "trainer%04u", (unsigned)user);
    snprintf(req.password, sizeof(req.password), "pokemon");

    login_resp_t resp;
    uint32_t len = 0;
    int rc = cli_request(fd, req_id, OP_LOGIN, &req, sizeof(req), status, &resp, sizeof(resp), &len);
    if (rc == PROTO_OK && *status == ST_OK && coins != NULL && len == sizeof(resp)) {
        *coins = ntohl(resp.coins);
    }
    return rc;
}

static uint32_t get_u32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return ntohl(v);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    uint32_t n = htonl(v);
    memcpy(p, &n, sizeof(n));
}

/* 「業務上的拒絕」（例如商品被別人先買走、金幣不夠）在多人同時交易時是正常現象，不算錯誤 */
static int is_business_reject(uint16_t st)
{
    return st == ST_NOT_FOUND || st == ST_NOT_OWNER || st == ST_ALREADY_LISTED ||
           st == ST_ALREADY_SOLD || st == ST_NO_MONEY || st == ST_BUY_OWN ||
           st == ST_SERVER_BUSY || st == ST_BID_TOO_LOW || st == ST_AUCTION_ENDED;
}

/* ===================== 集合點（有逾時的 barrier） ===================== */

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int total;       /* 總共幾個 thread */
    int arrived;     /* 已經到了幾個 */
    int released;    /* 1＝放行了 */
    int timed_out;   /* 1＝等太久，沒到齊就放行 */
} gate_t;

static void gate_init(gate_t *g, int total)
{
    pthread_mutex_init(&g->mu, NULL);
    pthread_cond_init(&g->cv, NULL);
    g->total = total;
    g->arrived = 0;
    g->released = 0;
    g->timed_out = 0;
}

static void gate_destroy(gate_t *g)
{
    pthread_mutex_destroy(&g->mu);
    pthread_cond_destroy(&g->cv);
}

/* 等所有 thread 到齊（最多 timeout_ms 毫秒）；到齊或時間到就一起放行 */
static void gate_wait(gate_t *g, int timeout_ms)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);   /* pthread_cond_timedwait 預設用 CLOCK_REALTIME */
    deadline.tv_sec  += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&g->mu);
    g->arrived++;
    if (g->arrived >= g->total) {
        g->released = 1;
        pthread_cond_broadcast(&g->cv);   /* 最後一個到的人叫醒大家 */
    }
    while (!g->released) {
        if (pthread_cond_timedwait(&g->cv, &g->mu, &deadline) == ETIMEDOUT) {
            g->released = 1;
            g->timed_out = 1;
            pthread_cond_broadcast(&g->cv);
        }
    }
    pthread_mutex_unlock(&g->mu);
}

/* ===================== 每個 thread 的資料 ===================== */

enum { OPI_MARKET, OPI_BAG, OPI_SELL, OPI_BUY, OPI_CANCEL, OPI_HISTORY, OPI_COUNT };
static const char *OPI_NAME[OPI_COUNT] = { "MARKET", "MY_BAG", "SELL", "BUY", "CANCEL", "HISTORY" };

typedef struct {
    const char       *host;
    uint16_t          port;
    int               requests;   /* 混合交易：每個 thread 送幾個請求 */
    uint32_t          listing;    /* 搶購戰：要搶的商品編號 */
    pthread_barrier_t start;      /* 一起開始連線 */
    gate_t            ready;      /* 一起開始送請求 */
} shared_cfg_t;

typedef struct {
    shared_cfg_t *cfg;
    uint32_t      user;           /* 這個 thread 登入的帳號 */
    unsigned      seed;           /* rand_r 用的種子：每個 thread 各自一份，不會互相干擾 */
    int           connected, logged_in;
    double       *lat;            /* 每個請求的延遲（毫秒） */
    size_t        n_lat;
    int           ok, rejected, failed, net_errors;
    int           op_count[OPI_COUNT];
    double        t_begin, t_end;
    uint16_t      buy_status;     /* 搶購戰：BUY 的結果 */
    int           buy_done;
} thread_ctx_t;

/* 一小串「可以操作的編號」（自己的寶可夢、自己的商品、想買的商品） */
typedef struct {
    uint32_t ids[KEEP_IDS];
    int      n;
} idlist_t;

static void idlist_push(idlist_t *l, uint32_t id)
{
    if (l->n < KEEP_IDS) {
        l->ids[l->n++] = id;
    }
}

/* 隨機拿走一個編號；清單是空的回傳 0 */
static int idlist_take(idlist_t *l, unsigned *seed, uint32_t *id)
{
    if (l->n == 0) {
        return 0;
    }
    int k = rand_r(seed) % l->n;
    *id = l->ids[k];
    l->ids[k] = l->ids[--l->n];   /* 用最後一個補上空位 */
    return 1;
}

/* 連線＋登入，然後在集合點等大家 */
static int connect_login_and_wait(thread_ctx_t *t, uint32_t *req_id, uint32_t *coins)
{
    shared_cfg_t *cfg = t->cfg;
    pthread_barrier_wait(&cfg->start);

    int fd = cli_connect(cfg->host, cfg->port);
    if (fd >= 0) {
        t->connected = 1;
        uint16_t st;
        if (cli_login(fd, req_id, t->user, &st, coins) == PROTO_OK && st == ST_OK) {
            t->logged_in = 1;
        }
    }
    /* 不管自己有沒有登入成功都要到集合點報到，不然其他人會一直等 */
    gate_wait(&cfg->ready, READY_WAIT_MS);
    t->t_begin = now_ms();
    if (!t->logged_in && fd >= 0) {
        close(fd);
        fd = -1;
    }
    return fd;
}

/* ===================== 混合交易 ===================== */

static void *mixed_thread(void *arg)
{
    thread_ctx_t *t = arg;
    uint32_t req_id = 0;
    uint32_t coins = 0;
    uint8_t resp[PROTO_MAX_BODY];
    idlist_t mine = {{0}, 0};          /* 自己還沒上架的寶可夢 */
    idlist_t my_listings = {{0}, 0};   /* 自己上架中的商品 */
    idlist_t targets = {{0}, 0};       /* 市場上買得起的商品 */

    int fd = connect_login_and_wait(t, &req_id, &coins);
    if (fd < 0) {
        t->t_end = now_ms();
        return NULL;
    }

    for (int i = 0; i < t->cfg->requests; i++) {
        /* 隨機選一種操作：逛市場 30%、查背包 20%、上架 15%、購買 20%、下架 5%、交易紀錄 10% */
        int roll = rand_r(&t->seed) % 100;
        int op = OPI_HISTORY;
        if (roll < 30)      op = OPI_MARKET;
        else if (roll < 50) op = OPI_BAG;
        else if (roll < 65) op = OPI_SELL;
        else if (roll < 85) op = OPI_BUY;
        else if (roll < 90) op = OPI_CANCEL;

        /* 手上沒有可以操作的對象時，改成先查資料 */
        if (op == OPI_SELL && mine.n == 0)          op = OPI_BAG;
        if (op == OPI_BUY && targets.n == 0)        op = OPI_MARKET;
        if (op == OPI_CANCEL && my_listings.n == 0) op = OPI_HISTORY;

        uint8_t body[8];
        uint32_t blen = 0;
        uint32_t id = 0;
        uint16_t opcode = OP_HISTORY;
        switch (op) {
        case OPI_MARKET:
            opcode = OP_MARKET;
            put_u32(body, (uint32_t)(rand_r(&t->seed) % 4));   /* 稀有度 0（全部）～3 */
            put_u32(body + 4, 0);
            blen = 8;
            break;
        case OPI_BAG:
            opcode = OP_MY_BAG;
            break;
        case OPI_SELL:
            idlist_take(&mine, &t->seed, &id);
            opcode = OP_SELL;
            put_u32(body, id);
            put_u32(body + 4, 1 + (uint32_t)(rand_r(&t->seed) % 200));
            blen = 8;
            break;
        case OPI_BUY:
            idlist_take(&targets, &t->seed, &id);
            opcode = OP_BUY;
            put_u32(body, id);
            blen = 4;
            break;
        case OPI_CANCEL:
            idlist_take(&my_listings, &t->seed, &id);
            opcode = OP_CANCEL;
            put_u32(body, id);
            blen = 4;
            break;
        default:
            break;
        }

        uint16_t st = 0;
        uint32_t rlen = 0;
        double s = now_ms();
        int rc = cli_request(fd, &req_id, opcode, blen > 0 ? body : NULL, blen, &st, resp, sizeof(resp), &rlen);
        double e = now_ms();
        if (rc != PROTO_OK) {
            t->failed++;
            t->net_errors++;
            break;   /* 連線出問題，這個 thread 就不繼續了 */
        }
        t->lat[t->n_lat++] = e - s;
        t->op_count[op]++;
        if (st == ST_OK) {
            t->ok++;
        } else if (is_business_reject(st)) {
            t->rejected++;
            continue;
        } else {
            t->failed++;
            continue;
        }

        /* 從回應更新自己知道的資料，下一個請求才有東西可以操作 */
        if (op == OPI_BAG && rlen >= 8) {
            coins = get_u32(resp);
            uint32_t count = get_u32(resp + 4);
            mine.n = 0;
            for (uint32_t k = 0; k < count && 8 + (k + 1) * sizeof(pokemon_info_t) <= rlen; k++) {
                pokemon_info_t p;
                memcpy(&p, resp + 8 + k * sizeof(p), sizeof(p));
                if (ntohl(p.listing) == 0) {
                    idlist_push(&mine, ntohl(p.pokemon_id));
                }
            }
        } else if (op == OPI_MARKET && rlen >= 4) {
            uint32_t count = get_u32(resp);
            targets.n = 0;
            for (uint32_t k = 0; k < count && 4 + (k + 1) * sizeof(listing_info_t) <= rlen; k++) {
                listing_info_t l;
                memcpy(&l, resp + 4 + k * sizeof(l), sizeof(l));
                if (l.type == 0 && ntohl(l.seller) != t->user && ntohl(l.price) <= coins) {
                    idlist_push(&targets, ntohl(l.listing_id));
                }
            }
        } else if (op == OPI_SELL && rlen == 4) {
            idlist_push(&my_listings, get_u32(resp));
        } else if (op == OPI_BUY && rlen == sizeof(buy_resp_t)) {
            coins = get_u32(resp + 4);
        }
    }

    uint16_t st;
    cli_request(fd, &req_id, OP_LOGOUT, NULL, 0, &st, NULL, 0, NULL);
    close(fd);
    t->t_end = now_ms();
    return NULL;
}

/* 建立 thread 共用的設定與每個 thread 的資料 */
static thread_ctx_t *make_threads(shared_cfg_t *cfg, int threads, int lat_per_thread)
{
    pthread_barrier_init(&cfg->start, NULL, (unsigned)threads);
    gate_init(&cfg->ready, threads);
    thread_ctx_t *ctx = calloc((size_t)threads, sizeof(thread_ctx_t));
    if (ctx == NULL) {
        return NULL;
    }
    for (int i = 0; i < threads; i++) {
        ctx[i].cfg  = cfg;
        ctx[i].seed = 20261218u + (unsigned)i;
        ctx[i].lat  = calloc((size_t)lat_per_thread, sizeof(double));
        if (ctx[i].lat == NULL) {
            return NULL;
        }
    }
    return ctx;
}

/* 開 threads 個 thread 跑 fn，全部跑完才回來 */
static int run_threads(thread_ctx_t *ctx, int threads, void *(*fn)(void *))
{
    pthread_t *tids = calloc((size_t)threads, sizeof(pthread_t));
    if (tids == NULL) {
        return -1;
    }
    for (int i = 0; i < threads; i++) {
        int rc = pthread_create(&tids[i], NULL, fn, &ctx[i]);
        if (rc != 0) {
            /* 少一個 thread，barrier 永遠等不齊，只能直接結束程式 */
            fprintf(stderr, "pthread_create 失敗: %s\n", strerror(rc));
            exit(1);
        }
    }
    for (int i = 0; i < threads; i++) {
        pthread_join(tids[i], NULL);
    }
    free(tids);
    return 0;
}

static void free_threads(shared_cfg_t *cfg, thread_ctx_t *ctx, int threads)
{
    for (int i = 0; i < threads; i++) {
        free(ctx[i].lat);
    }
    free(ctx);
    pthread_barrier_destroy(&cfg->start);
    gate_destroy(&cfg->ready);
}

/* 把每個 thread 的延遲合併成一個陣列，並算出「從一起開跑到最後一個 thread 做完」花多久 */
static double *merge_latency(thread_ctx_t *ctx, int threads, size_t *n, double *elapsed)
{
    size_t total = 0;
    for (int i = 0; i < threads; i++) {
        total += ctx[i].n_lat;
    }
    double *all = calloc(total > 0 ? total : 1, sizeof(double));
    if (all == NULL) {
        *n = 0;
        *elapsed = 0;
        return NULL;
    }
    double begin = 0, end = 0;
    int first = 1;
    size_t k = 0;
    for (int i = 0; i < threads; i++) {
        memcpy(all + k, ctx[i].lat, ctx[i].n_lat * sizeof(double));
        k += ctx[i].n_lat;
        if (!ctx[i].logged_in) {
            continue;
        }
        if (first || ctx[i].t_begin < begin) begin = ctx[i].t_begin;
        if (first || ctx[i].t_end > end)     end = ctx[i].t_end;
        first = 0;
    }
    *n = total;
    *elapsed = end - begin;
    return all;
}

int stress_mixed(const char *host, uint16_t port, int threads, int requests)
{
    shared_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.host = host;
    cfg.port = port;
    cfg.requests = requests;

    thread_ctx_t *ctx = make_threads(&cfg, threads, requests);
    if (ctx == NULL) {
        fprintf(stderr, "記憶體不足\n");
        return 1;
    }
    for (int i = 0; i < threads; i++) {
        ctx[i].user = (uint32_t)(i % MAX_USERS_ON_SERVER);
    }

    printf("=== 混合壓力測試：%d 個 thread × 每個 %d 個請求（封包 XOR 加密）===\n", threads, requests);
    printf("每個 thread 登入不同帳號（trainer0000 起），全部登入後一起送出隨機請求…\n");
    fflush(stdout);
    run_threads(ctx, threads, mixed_thread);

    int connected = 0, logged = 0, ok = 0, rejected = 0, failed = 0, net_errors = 0;
    int op_count[OPI_COUNT] = {0};
    for (int i = 0; i < threads; i++) {
        connected  += ctx[i].connected;
        logged     += ctx[i].logged_in;
        ok         += ctx[i].ok;
        rejected   += ctx[i].rejected;
        failed     += ctx[i].failed;
        net_errors += ctx[i].net_errors;
        for (int k = 0; k < OPI_COUNT; k++) {
            op_count[k] += ctx[i].op_count[k];
        }
    }
    printf("連線成功 %d/%d、登入成功 %d/%d%s\n", connected, threads, logged, threads,
           cfg.ready.timed_out ? "（注意：集合點等了 2 秒還沒到齊，Server 的 worker 不夠同時服務所有連線，其餘的排隊中）" : "");
    printf("請求結果：成功 %d、業務拒絕 %d（例如商品被別人先買走）、錯誤 %d（其中網路錯誤 %d）\n",
           ok, rejected, failed, net_errors);
    printf("各指令次數：");
    for (int k = 0; k < OPI_COUNT; k++) {
        printf("%s %d%s", OPI_NAME[k], op_count[k], k + 1 < OPI_COUNT ? "、" : "\n");
    }

    size_t n = 0;
    double elapsed = 0;
    double *all = merge_latency(ctx, threads, &n, &elapsed);
    stats_print_latency(all, n, elapsed);
    free(all);
    free_threads(&cfg, ctx, threads);

    int server_bad = stats_check_server(host, port);
    int pass = (logged == threads && failed == 0 && server_bad == 0);
    printf("壓力測試結果：%s\n", pass ? "通過 ✔" : "失敗 ✘");
    return pass ? 0 : 1;
}

/* ===================== 搶購戰 ===================== */

static void *rush_thread(void *arg)
{
    thread_ctx_t *t = arg;
    uint32_t req_id = 0;
    int fd = connect_login_and_wait(t, &req_id, NULL);   /* 100 人都登入好，才一起按下購買 */
    if (fd < 0) {
        t->t_end = now_ms();
        return NULL;
    }
    uint8_t body[4];
    put_u32(body, t->cfg->listing);
    uint16_t st = 0;
    buy_resp_t resp;
    double s = now_ms();
    int rc = cli_request(fd, &req_id, OP_BUY, body, sizeof(body), &st, &resp, sizeof(resp), NULL);
    double e = now_ms();
    if (rc == PROTO_OK) {
        t->buy_done = 1;
        t->buy_status = st;
        t->lat[t->n_lat++] = e - s;
    } else {
        t->net_errors++;
    }
    cli_request(fd, &req_id, OP_LOGOUT, NULL, 0, &st, NULL, 0, NULL);
    close(fd);
    t->t_end = now_ms();
    return NULL;
}

/* 自動準備搶購的商品：從 trainer0000 開始找，優先找超夢（圖鑑 150），
 * 沒有的話就用找到的第一隻傳說寶可夢，以 1 金幣上架。 */
static int rush_prepare(const char *host, uint16_t port, uint32_t *listing, uint32_t *seller,
                        uint16_t *species, uint8_t *level)
{
    int fd = cli_connect(host, port);
    if (fd < 0) {
        printf("無法連線到 Server\n");
        return -1;
    }
    uint32_t req_id = 0;
    uint16_t st;
    uint8_t resp[PROTO_MAX_BODY];
    uint32_t rlen;
    int found = -1;
    uint32_t found_pid = 0;

    for (uint32_t u = 0; u < MAX_USERS_ON_SERVER; u++) {
        if (cli_login(fd, &req_id, u, &st, NULL) != PROTO_OK) {
            break;   /* 連線斷了 */
        }
        if (st != ST_OK ||
            cli_request(fd, &req_id, OP_MY_BAG, NULL, 0, &st, resp, sizeof(resp), &rlen) != PROTO_OK ||
            st != ST_OK || rlen < 8) {
            continue;
        }
        uint32_t count = get_u32(resp + 4);
        for (uint32_t k = 0; k < count && 8 + (k + 1) * sizeof(pokemon_info_t) <= rlen; k++) {
            pokemon_info_t p;
            memcpy(&p, resp + 8 + k * sizeof(p), sizeof(p));
            if (p.rarity != RARITY_LEGENDARY || ntohl(p.listing) != 0) {
                continue;
            }
            if (ntohs(p.species) == 150 || found < 0) {
                found = (int)u;
                found_pid = ntohl(p.pokemon_id);
                *species = ntohs(p.species);
                *level = p.level;
            }
            if (*species == 150) {
                break;
            }
        }
        if (found >= 0 && *species == 150) {
            break;
        }
    }
    if (found < 0) {
        printf("找不到可以上架的傳說寶可夢\n");
        close(fd);
        return -1;
    }

    uint8_t body[8];
    put_u32(body, found_pid);
    put_u32(body + 4, 1);   /* 1 金幣，誰都買得起，大家拼的是速度 */
    if (cli_login(fd, &req_id, (uint32_t)found, &st, NULL) != PROTO_OK || st != ST_OK ||
        cli_request(fd, &req_id, OP_SELL, body, sizeof(body), &st, resp, sizeof(resp), &rlen) != PROTO_OK ||
        st != ST_OK || rlen != 4) {
        printf("自動上架失敗：%s\n", proto_status_str(st));
        close(fd);
        return -1;
    }
    *listing = get_u32(resp);
    *seller = (uint32_t)found;
    printf("自動準備：trainer%04d 以 1 金幣上架 %s Lv.%u（寶可夢 #%u，商品編號 #%u）\n",
           found, pokedex_name(*species), (unsigned)*level, (unsigned)found_pid, (unsigned)*listing);
    cli_request(fd, &req_id, OP_LOGOUT, NULL, 0, &st, NULL, 0, NULL);
    close(fd);
    return 0;
}

/* 用 --listing 指定商品時，到市場找出它的賣家（賣家不能參加搶購）與內容 */
static int rush_lookup(const char *host, uint16_t port, uint32_t listing, uint32_t *seller,
                       uint16_t *species, uint8_t *level, uint32_t *price)
{
    int fd = cli_connect(host, port);
    if (fd < 0) {
        printf("無法連線到 Server\n");
        return -1;
    }
    uint32_t req_id = 0;
    uint16_t st;
    uint8_t resp[PROTO_MAX_BODY];
    uint32_t rlen;
    int found = 0;
    if (cli_login(fd, &req_id, MAX_USERS_ON_SERVER - 1, &st, NULL) == PROTO_OK && st == ST_OK) {
        for (uint32_t page = 0; page < 50 && !found; page++) {
            uint8_t body[8];
            put_u32(body, 0);
            put_u32(body + 4, page);
            if (cli_request(fd, &req_id, OP_MARKET, body, 8, &st, resp, sizeof(resp), &rlen) != PROTO_OK ||
                st != ST_OK || rlen < 4) {
                break;
            }
            uint32_t count = get_u32(resp);
            for (uint32_t k = 0; k < count; k++) {
                listing_info_t l;
                memcpy(&l, resp + 4 + k * sizeof(l), sizeof(l));
                if (ntohl(l.listing_id) == listing) {
                    *seller = ntohl(l.seller);
                    *species = ntohs(l.species);
                    *level = l.level;
                    *price = ntohl(l.price);
                    found = 1;
                    break;
                }
            }
            if (count < 100) {
                break;   /* 最後一頁了 */
            }
        }
    }
    close(fd);
    if (!found) {
        printf("市場上找不到上架中的商品 #%u（可能已經賣掉或下架了）\n", (unsigned)listing);
        return -1;
    }
    return 0;
}

int stress_rush(const char *host, uint16_t port, int threads, uint32_t listing)
{
    uint32_t seller = 0, price = 1;
    uint16_t species = 0;
    uint8_t level = 0;

    if (threads >= MAX_USERS_ON_SERVER) {
        threads = MAX_USERS_ON_SERVER - 1;
    }
    if (listing == 0) {
        if (rush_prepare(host, port, &listing, &seller, &species, &level) < 0) {
            return 1;
        }
    } else if (rush_lookup(host, port, listing, &seller, &species, &level, &price) < 0) {
        return 1;
    }

    shared_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.host = host;
    cfg.port = port;
    cfg.listing = listing;
    thread_ctx_t *ctx = make_threads(&cfg, threads, 1);
    if (ctx == NULL) {
        fprintf(stderr, "記憶體不足\n");
        return 1;
    }
    /* 買家從 trainer0000 開始依序分配，跳過賣家自己 */
    uint32_t u = 0;
    for (int i = 0; i < threads; i++, u++) {
        if (u == seller) {
            u++;
        }
        ctx[i].user = u;
    }

    printf("=== 搶購戰：%d 人同時下訂商品 #%u（%s Lv.%u，%u 金幣，賣家 trainer%04u）===\n",
           threads, (unsigned)listing, pokedex_name(species), (unsigned)level,
           (unsigned)price, (unsigned)seller);
    fflush(stdout);
    run_threads(ctx, threads, rush_thread);

    int logged = 0, success = 0, sold = 0, other = 0, net = 0;
    char winners[256] = "";
    for (int i = 0; i < threads; i++) {
        logged += ctx[i].logged_in;
        net += ctx[i].net_errors;
        if (!ctx[i].buy_done) {
            continue;
        }
        if (ctx[i].buy_status == ST_OK) {
            success++;
            size_t len = strlen(winners);
            if (len + 16 < sizeof(winners)) {
                snprintf(winners + len, sizeof(winners) - len, "%strainer%04u",
                         len > 0 ? "、" : "", (unsigned)ctx[i].user);
            }
        } else if (ctx[i].buy_status == ST_ALREADY_SOLD) {
            sold++;
        } else {
            other++;
        }
    }
    printf("登入成功 %d/%d%s\n", logged, threads,
           cfg.ready.timed_out ? "（集合點等了 2 秒還沒到齊：Server 的 worker 不夠同時服務所有人）" : "");
    printf("成功購買        %3d 人（%s）\n", success, success > 0 ? winners : "沒有人");
    printf("ALREADY_SOLD    %3d 人（%s）\n", sold, proto_status_str(ST_ALREADY_SOLD));
    printf("其他結果        %3d 人（金幣不足等）\n", other);
    printf("網路錯誤        %3d 人\n", net);

    size_t n = 0;
    double elapsed = 0;
    double *all = merge_latency(ctx, threads, &n, &elapsed);
    stats_print_latency(all, n, elapsed);
    free(all);
    free_threads(&cfg, ctx, threads);

    if (success == 1) {
        printf("搶購結論：%d 人同時下訂，只有 1 人買到 → 跨行程 mutex 確保同一個商品只成交一次 ✔\n", threads);
    } else if (success > 1) {
        printf("搶購結論：同一隻寶可夢被 %d 個人買走了！（沒有鎖保護時就會這樣）✘\n", success);
    } else {
        printf("搶購結論：沒有人買到 ✘\n");
    }
    int server_bad = stats_check_server(host, port);
    return (success == 1 && net == 0 && logged == threads && server_bad == 0) ? 0 : 1;
}

/* ===================== CRC 檢查 ===================== */

int stress_corrupt(const char *host, uint16_t port)
{
    printf("=== CRC 檢查測試（--corrupt）===\n");
    int fd = cli_connect(host, port);
    if (fd < 0) {
        printf("無法連線到 Server\n");
        return 1;
    }

    /* 自己組一個加密的 LOGIN 封包：Body XOR → 算 CRC32 → 填 Header */
    login_req_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.username, sizeof(req.username), "trainer0001");
    snprintf(req.password, sizeof(req.password), "pokemon");

    uint8_t packet[sizeof(pkt_header_t) + sizeof(req)];
    uint8_t *body = packet + sizeof(pkt_header_t);
    memcpy(body, &req, sizeof(req));
    xor_crypt(body, sizeof(req));
    uint32_t crc = crc32(body, sizeof(req));

    pkt_header_t h;
    h.magic    = htons(PROTO_MAGIC);
    h.version  = PROTO_VERSION;
    h.flags    = FLAG_ENCRYPTED;
    h.length   = htonl(sizeof(req));
    h.opcode   = htons(OP_LOGIN);
    h.status   = 0;
    h.req_id   = htonl(1);
    h.checksum = htonl(crc);
    memcpy(packet, &h, sizeof(h));

    /* CRC 已經算好了，再故意改壞 Body 的一個 byte，模擬「傳輸途中資料壞掉」 */
    uint8_t before = body[5];
    body[5] ^= 0xFF;
    printf("送出 LOGIN 封包：Body %zu bytes，CRC32 = 0x%08X\n", sizeof(req), (unsigned)crc);
    printf("故意把 Body 第 5 個 byte 從 0x%02X 改成 0x%02X（CRC 是改壞之前算的）\n",
           (unsigned)before, (unsigned)body[5]);

    if (net_send_all(fd, packet, sizeof(packet)) < 0) {
        printf("送出失敗: %s\n", strerror(errno));
        close(fd);
        return 1;
    }

    uint8_t resp[PROTO_MAX_BODY];
    pkt_header_t rh;
    int rc = proto_recv(fd, &rh, resp, sizeof(resp));
    int pass = 0;
    if (rc == PROTO_OK) {
        printf("Server 回應：opcode 0x%04X、status %u（%s）\n", (unsigned)rh.opcode,
               (unsigned)rh.status, proto_status_str(rh.status));
        if (rh.status == ST_BAD_REQUEST) {
            /* 再收一次：Server 應該已經關閉連線 */
            int rc2 = proto_recv(fd, &rh, resp, sizeof(resp));
            if (rc2 == PROTO_CLOSED) {
                printf("Server 已關閉這條連線\n");
                pass = 1;
            } else {
                printf("Server 沒有關閉連線（proto_recv 回傳 %d）\n", rc2);
            }
        }
    } else {
        printf("沒有收到回應（proto_recv 回傳 %d）\n", rc);
    }
    close(fd);
    printf("結論：%s\n", pass ? "CRC 錯誤的封包被 Server 拒絕 ✔" : "Server 沒有正確拒絕壞封包 ✘");
    return pass ? 0 : 1;
}
