/*
 * worker.c —— worker 行程：accept 一條連線 → 收封包 → 依 opcode 分派 → 回應（B 負責）
 *
 * 一個 worker 同時只服務一條連線（最不容易寫錯）。連線很多時，
 * 由 Master 看記分板把 worker 池變大（見 main.c），所以 100 條連線可以真的同時被服務。
 *
 * worker 會收到的訊號：
 *   SIGTERM：Master 要關機了（Ctrl+C）→ 立刻收尾離開
 *   SIGUSR1：Master 覺得閒置的 worker 太多 → 「服務完手上的客人」再下班
 *   SIGINT ：忽略。按 Ctrl+C 時整個終端機的行程都會收到，交給 Master 統一指揮收尾順序
 */
#include "server.h"
#include "log.h"
#include "net.h"
#include "protocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

/* 訊號處理函式只能做很簡單的事：設一個旗標，主程式迴圈看到旗標再處理。
 * volatile sig_atomic_t：保證旗標的讀寫一次完成，而且編譯器不會把它「優化」掉。 */
static volatile sig_atomic_t g_stop = 0;     /* Master 要求關機 */
static volatile sig_atomic_t g_retire = 0;   /* Master 請這個 worker 下班 */

static void on_sigterm(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void on_sigusr1(int sig)
{
    (void)sig;
    g_retire = 1;
}

static void set_handler(int sig, void (*handler)(int))
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sigemptyset(&sa.sa_mask);
    /* 故意不加 SA_RESTART：卡在 accept／recv 的系統呼叫會被訊號打斷（回傳 EINTR），
     * worker 才能馬上回到迴圈檢查旗標，而不是一直等下去 */
    sa.sa_flags = 0;
    if (sigaction(sig, &sa, NULL) < 0) {
        log_error("sigaction(%d) 失敗: %s", sig, strerror(errno));
    }
}

/* 從 Body 的某個位置讀出一個網路順序的 uint32_t，轉成主機順序 */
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

/*
 * 處理一個請求：依 opcode 呼叫 C 的交易函式，把回應 Body 寫進 resp。
 *   user：這條連線登入的使用者編號，-1＝還沒登入（每條連線各自記住登入狀態）
 *   回傳狀態碼；*resp_len 是回應 Body 的長度
 */
static uint16_t handle_request(market_t *m, const pkt_header_t *h, const uint8_t *body,
                               int *user, uint8_t *resp, uint32_t *resp_len)
{
    *resp_len = 0;

    if (h->opcode == OP_LOGIN) {
        if (h->length != sizeof(login_req_t)) {
            return ST_BAD_REQUEST;
        }
        login_req_t req;
        memcpy(&req, body, sizeof(req));
        /* 對方送來的字串不一定有結尾 '\0'，自己補上，之後 strcmp 才不會讀過頭 */
        req.username[sizeof(req.username) - 1] = '\0';
        req.password[sizeof(req.password) - 1] = '\0';

        login_resp_t out;
        uint32_t id;
        uint16_t st = market_login(m, req.username, req.password, &id, &out);
        if (st == ST_OK) {
            *user = (int)id;
            memcpy(resp, &out, sizeof(out));
            *resp_len = sizeof(out);
        }
        return st;
    }

    /* 除了 LOGIN，其他指令都要先登入 */
    if (*user < 0) {
        return ST_NOT_LOGGED_IN;
    }
    uint32_t uid = (uint32_t)*user;
    uint32_t value = 0;
    uint16_t st;

    switch (h->opcode) {
    case OP_MY_BAG:
        return market_bag(m, uid, resp, resp_len);

    case OP_MARKET:
        if (h->length != sizeof(market_req_t)) {
            return ST_BAD_REQUEST;
        }
        return market_list(m, get_u32(body), get_u32(body + 4), resp, resp_len);

    case OP_SELL:
        if (h->length != sizeof(sell_req_t)) {
            return ST_BAD_REQUEST;
        }
        st = market_sell(m, uid, get_u32(body), get_u32(body + 4), &value);
        if (st == ST_OK) {
            put_u32(resp, value);   /* 回應：新的商品編號 */
            *resp_len = 4;
        }
        return st;

    case OP_CANCEL:
        if (h->length != 4) {
            return ST_BAD_REQUEST;
        }
        return market_cancel(m, uid, get_u32(body));

    case OP_BUY:
        if (h->length != 4) {
            return ST_BAD_REQUEST;
        }
        {
            buy_resp_t out;
            st = market_buy(m, uid, get_u32(body), &out);
            if (st == ST_OK) {
                memcpy(resp, &out, sizeof(out));
                *resp_len = sizeof(out);
            }
        }
        return st;

    case OP_HISTORY:
        return market_history(m, uid, resp, resp_len);

    case OP_STATS:
        {
            stats_resp_t out;
            market_stats(m, &out);
            memcpy(resp, &out, sizeof(out));
            *resp_len = sizeof(out);
        }
        return ST_OK;

    case OP_HEARTBEAT:
        return ST_OK;   /* 心跳：什麼都不用做，回應本身就代表「我還活著」 */

    case OP_LOGOUT:
        *user = -1;
        return ST_OK;

    case OP_AUCTION:
        if (h->length != sizeof(auction_req_t)) {
            return ST_BAD_REQUEST;
        }
        st = auction_create(m, uid, get_u32(body), get_u32(body + 4), get_u32(body + 8), &value);
        if (st == ST_OK) {
            put_u32(resp, value);   /* 回應：拍賣的商品編號 */
            *resp_len = 4;
        }
        return st;

    case OP_BID:
        if (h->length != sizeof(bid_req_t)) {
            return ST_BAD_REQUEST;
        }
        st = auction_bid(m, uid, get_u32(body), get_u32(body + 4), &value);
        if (st == ST_OK || st == ST_BID_TOO_LOW) {
            put_u32(resp, value);   /* 回應：目前最高價（出價太低時也告訴對方） */
            *resp_len = 4;
        }
        return st;

    default:
        return ST_BAD_REQUEST;   /* 不認識的 opcode */
    }
}

/* 服務一條連線，直到對方登出、斷線、逾時或 Server 要關機 */
static void serve_client(market_t *m, int slot, int fd, const char *peer)
{
    uint8_t body[PROTO_MAX_BODY];
    uint8_t resp[PROTO_MAX_BODY];
    int user = -1;
    unsigned long handled = 0;

    /* 逾時處理：5 秒沒收到任何資料，recv 就會回傳逾時，worker 不會被一條死連線霸佔 */
    if (net_set_timeout(fd, IDLE_TIMEOUT_SEC) < 0) {
        return;
    }

    while (!g_stop) {
        pkt_header_t h;
        int rc = proto_recv(fd, &h, body, sizeof(body));

        if (rc == PROTO_TIMEOUT) {
            log_info("worker #%d：%s 閒置超過 %d 秒沒有送資料，逾時關閉連線", slot, peer, IDLE_TIMEOUT_SEC);
            break;
        }
        if (rc == PROTO_CLOSED) {
            break;
        }
        if (rc == PROTO_BAD_PACKET) {
            /* magic、版本、長度或 CRC 不對：回一個 BAD_REQUEST，然後關掉這條連線
             * （資料流可能已經錯位，繼續收只會越收越亂） */
            log_error("worker #%d：%s 送來的封包檢查失敗，回 BAD_REQUEST 並關閉連線", slot, peer);
            proto_send(fd, h.opcode | OP_RESPONSE, ST_BAD_REQUEST, h.req_id, NULL, 0, 0);
            break;
        }
        if (rc != PROTO_OK) {
            break;   /* PROTO_ERROR：多半是收到 SIGTERM 被打斷，準備關機 */
        }

        /* 請求統計：每個 worker 只加自己那一格，不會和別人搶 */
        atomic_fetch_add(&m->workers[slot].requests, 1);
        handled++;

        uint32_t resp_len = 0;
        uint16_t status;
        if (h.opcode & OP_RESPONSE) {
            status = ST_BAD_REQUEST;   /* Client 不應該送「回應」過來 */
        } else {
            status = handle_request(m, &h, body, &user, resp, &resp_len);
        }

        /* Client 用 XOR 加密送來，就用加密回去 */
        int encrypt = (h.flags & FLAG_ENCRYPTED) ? 1 : 0;
        if (proto_send(fd, h.opcode | OP_RESPONSE, status, h.req_id, resp, resp_len, encrypt) != PROTO_OK) {
            break;
        }
        if (h.opcode == OP_LOGOUT) {
            break;
        }
    }
    log_info("worker #%d：%s 連線結束（處理 %lu 個請求）", slot, peer, handled);
}

void worker_main(market_t *m, int slot, int listen_fd)
{
    pid_t master = getppid();

    /* 1. 裝好自己的訊號處理（fork 前 Master 已經先擋住 SIGTERM、SIGUSR1、SIGINT，
     *    所以在這之前就算有訊號來也只會先擱著，不會被 Master 的處理函式接走） */
    set_handler(SIGTERM, on_sigterm);
    set_handler(SIGUSR1, on_sigusr1);
    signal(SIGINT, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    /* 2. Master 如果意外死掉（例如被 kill -9），系統會送 SIGTERM 給我們，worker 不會變成沒人管的孤兒 */
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0) {
        log_error("prctl(PR_SET_PDEATHSIG) 失敗: %s", strerror(errno));
    }
    if (getppid() != master) {
        exit(0);   /* Master 在我們設定之前就已經死了 */
    }

    /* 3. 放行 SIGTERM、SIGINT；SIGUSR1 只在「閒置等客人」的時候放行 */
    sigset_t term_set, usr1_set;
    sigemptyset(&term_set);
    sigaddset(&term_set, SIGTERM);
    sigaddset(&term_set, SIGINT);
    sigemptyset(&usr1_set);
    sigaddset(&usr1_set, SIGUSR1);
    if (sigprocmask(SIG_UNBLOCK, &term_set, NULL) < 0) {
        log_error("sigprocmask 失敗: %s", strerror(errno));
    }

    worker_slot_t *me = &m->workers[slot];
    atomic_store(&me->pid, (int)getpid());

    while (!g_stop) {
        /* 閒置中：在記分板標記「閒置」，並允許被請下班 */
        atomic_store(&me->state, SLOT_IDLE);
        sigprocmask(SIG_UNBLOCK, &usr1_set, NULL);   /* 之前擱著的 SIGUSR1 會在這裡送達 */
        if (g_retire) {
            break;
        }

        struct sockaddr_in addr;
        socklen_t addr_len = sizeof(addr);
        int fd = accept(listen_fd, (struct sockaddr *)&addr, &addr_len);

        /* 服務客人期間擋住 SIGUSR1：「請下班」的通知先擱著，服務完回到上面才處理 */
        sigprocmask(SIG_BLOCK, &usr1_set, NULL);

        if (fd < 0) {
            if (errno != EINTR) {
                log_error("worker #%d accept 失敗: %s", slot, strerror(errno));
                usleep(100000);   /* 例如檔案描述子用完了，稍等一下再試，避免空轉 */
            }
            continue;   /* EINTR：被訊號打斷，回到迴圈開頭檢查旗標 */
        }

        atomic_store(&me->state, SLOT_BUSY);
        char ip[INET_ADDRSTRLEN] = "?";
        if (inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip)) == NULL) {
            snprintf(ip, sizeof(ip), "?");
        }
        char peer[64];
        snprintf(peer, sizeof(peer), "%s:%u", ip, (unsigned)ntohs(addr.sin_port));
        log_info("worker #%d 接受連線 %s", slot, peer);

        serve_client(m, slot, fd, peer);
        if (close(fd) < 0) {
            log_error("close 失敗: %s", strerror(errno));
        }
    }

    if (g_stop) {
        log_info("worker #%d 收到結束通知，離開", slot);
    }
    exit(0);
}
