/*
 * fake_server.c —— 假伺服器（A 的測試工具，不是系統的一部分）
 *
 * 用途：還沒有真正的 Server 時，用它測試文字選單的畫面和錯誤處理。
 *   - 一次只服務一條連線，服務完再等下一條。
 *   - 只有 trainer0042／pokemon 能登入。
 *   - 每個指令回傳固定的假資料，也會回一些錯誤狀態碼，方便測選單的錯誤訊息：
 *       BUY #12 成功、#15 金幣不足、#21 不能買自己的商品、其他找不到
 *       CANCEL #21 成功、其他「不是你的商品」
 *       BID 金額 <= 2500 出價太低
 *
 * 用法：./bin/tools/fake_server [port]（預設 9000），另一個終端機執行 ./bin/tools/menu_main
 */
#include "log.h"
#include "net.h"
#include "protocol.h"

#include <arpa/inet.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void put_u32(uint8_t *p, uint32_t v)
{
    uint32_t n = htonl(v);
    memcpy(p, &n, 4);
}

static uint32_t get_u32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return ntohl(v);
}

static uint32_t fake_bag(uint8_t *out)
{
    /* 3 隻寶可夢：編號 126～128 是 trainer0042 的御三家（42 × 3 = 126） */
    struct { uint32_t id; uint16_t species; uint8_t level, rarity; uint32_t listing; } items[] = {
        { 126, 25, 25, RARITY_RARE, 0 },
        { 127, 10, 5, RARITY_COMMON, 21 },
        { 128, 150, 50, RARITY_LEGENDARY, 0 },
    };
    put_u32(out, 1000);
    put_u32(out + 4, 3);
    for (int i = 0; i < 3; i++) {
        pokemon_info_t p;
        memset(&p, 0, sizeof(p));
        p.pokemon_id = htonl(items[i].id);
        p.species = htons(items[i].species);
        p.level = items[i].level;
        p.rarity = items[i].rarity;
        p.listing = htonl(items[i].listing);
        memcpy(out + 8 + i * sizeof(p), &p, sizeof(p));
    }
    return 8 + 3 * sizeof(pokemon_info_t);
}

static uint32_t fake_market(uint8_t *out)
{
    struct { uint32_t id, pid, seller, price; uint16_t species; uint8_t level, rarity, type; } items[] = {
        { 12, 200, 7, 300, 25, 25, RARITY_RARE, 0 },
        { 15, 300, 123, 2500, 150, 50, RARITY_LEGENDARY, 1 },
        { 21, 127, 42, 10, 10, 5, RARITY_COMMON, 0 },
    };
    put_u32(out, 3);
    for (int i = 0; i < 3; i++) {
        listing_info_t l;
        memset(&l, 0, sizeof(l));
        l.listing_id = htonl(items[i].id);
        l.pokemon_id = htonl(items[i].pid);
        l.seller = htonl(items[i].seller);
        l.price = htonl(items[i].price);
        l.end_time = htonl(items[i].type ? (uint32_t)time(NULL) + 120 : 0);
        l.species = htons(items[i].species);
        l.level = items[i].level;
        l.rarity = items[i].rarity;
        l.type = items[i].type;
        memcpy(out + 4 + i * sizeof(l), &l, sizeof(l));
    }
    return 4 + 3 * sizeof(listing_info_t);
}

static uint32_t fake_history(uint8_t *out)
{
    trade_info_t t;
    memset(&t, 0, sizeof(t));
    t.listing_id = htonl(9);
    t.pokemon_id = htonl(55);
    t.seller = htonl(42);
    t.buyer = htonl(7);
    t.price = htonl(120);
    t.time = htonl((uint32_t)time(NULL) - 3600);
    t.species = htons(133);
    t.level = 18;
    t.rarity = RARITY_RARE;
    put_u32(out, 1);
    memcpy(out + 4, &t, sizeof(t));
    return 4 + sizeof(t);
}

static void serve(int fd)
{
    uint8_t body[PROTO_MAX_BODY], resp[PROTO_MAX_BODY];
    int logged_in = 0;
    net_set_timeout(fd, 30);
    for (;;) {
        pkt_header_t h;
        int rc = proto_recv(fd, &h, body, sizeof(body));
        if (rc != PROTO_OK) {
            if (rc == PROTO_BAD_PACKET) {
                proto_send(fd, h.opcode | OP_RESPONSE, ST_BAD_REQUEST, h.req_id, NULL, 0, 0);
            }
            return;
        }
        int enc = (h.flags & FLAG_ENCRYPTED) ? 1 : 0;
        uint16_t st = ST_OK;
        uint32_t len = 0;
        log_info("假伺服器收到 %s（req_id=%u）", proto_opcode_str(h.opcode), (unsigned)h.req_id);

        if (h.opcode == OP_LOGIN && h.length == sizeof(login_req_t)) {
            login_req_t req;
            memcpy(&req, body, sizeof(req));
            req.username[31] = '\0';
            req.password[31] = '\0';
            if (strcmp(req.username, "trainer0042") == 0 && strcmp(req.password, "pokemon") == 0) {
                logged_in = 1;
                put_u32(resp, 42);
                put_u32(resp + 4, 1000);
                len = 8;
            } else {
                st = ST_AUTH_FAILED;
            }
        } else if (!logged_in) {
            st = ST_NOT_LOGGED_IN;
        } else {
            uint32_t id = (h.length >= 4) ? get_u32(body) : 0;
            switch (h.opcode) {
            case OP_MY_BAG:  len = fake_bag(resp); break;
            case OP_MARKET:  len = fake_market(resp); break;
            case OP_HISTORY: len = fake_history(resp); break;
            case OP_SELL:    put_u32(resp, 99); len = 4; break;
            case OP_AUCTION: put_u32(resp, 100); len = 4; break;
            case OP_CANCEL:  st = (id == 21) ? ST_OK : ST_NOT_OWNER; break;
            case OP_BUY:
                if (id == 12) {
                    put_u32(resp, 200);
                    put_u32(resp + 4, 700);
                    len = 8;
                } else if (id == 15) {
                    st = ST_NO_MONEY;
                } else if (id == 21) {
                    st = ST_BUY_OWN;
                } else {
                    st = ST_NOT_FOUND;
                }
                break;
            case OP_BID:
                {
                    uint32_t amount = (h.length >= 8) ? get_u32(body + 4) : 0;
                    st = (amount <= 2500) ? ST_BID_TOO_LOW : ST_OK;
                    put_u32(resp, amount <= 2500 ? 2500 : amount);
                    len = 4;
                }
                break;
            case OP_HEARTBEAT:
            case OP_LOGOUT:
                break;
            default:
                st = ST_BAD_REQUEST;
                break;
            }
        }
        if (proto_send(fd, h.opcode | OP_RESPONSE, st, h.req_id, resp, len, enc) != PROTO_OK ||
            h.opcode == OP_LOGOUT) {
            return;
        }
    }
}

int main(int argc, char **argv)
{
    uint16_t port = (uint16_t)((argc > 1) ? atoi(argv[1]) : 9000);
    log_init(NULL);
    signal(SIGPIPE, SIG_IGN);
    int lfd = net_listen(port, 8);
    if (lfd < 0) {
        return 1;
    }
    log_info("假伺服器在 port %u 等待連線（帳號 trainer0042／密碼 pokemon）", (unsigned)port);
    for (;;) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) {
            continue;
        }
        log_info("假伺服器接受一條連線");
        serve(fd);
        close(fd);
        log_info("連線結束");
    }
}
