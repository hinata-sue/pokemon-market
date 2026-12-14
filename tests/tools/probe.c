/*
 * probe.c —— 整合測試用的「一次一個指令」小 Client（測試工具，不是系統的一部分）
 *
 * 用法：probe [-h host] [-p port] [-P 密碼] [--plain] <帳號|-> <指令> [參數...]
 *   帳號寫 - 代表不登入（測 NOT_LOGGED_IN、逾時用）
 *
 * 指令：
 *   login                        只登入
 *   bag                          我的背包
 *   market [稀有度] [頁]          逛市場
 *   sell <寶可夢編號> <價格>
 *   cancel <商品編號>
 *   buy <商品編號>
 *   history
 *   stats
 *   auction <寶可夢編號> <起標價> <秒數>
 *   bid <商品編號> <金額>
 *   heartbeat
 *   xor                          用原始 bytes 送一個加密的 LOGIN，檢查線路上不是明文、回應能解密
 *   idle                         連上後什麼都不送，量 Server 幾秒後關閉連線
 *
 * 輸出是「KEY=VALUE」一行一個，方便 shell 腳本用 grep 檢查；第一行一定是 STATUS=。
 */
#include "crypto.h"
#include "log.h"
#include "net.h"
#include "pokedex.h"
#include "protocol.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int g_encrypt = 1;
static uint32_t g_req_id = 0;

static const char *status_name(int st)
{
    static const char *names[] = {
        "OK", "BAD_REQUEST", "AUTH_FAILED", "NOT_LOGGED_IN", "NOT_FOUND", "NOT_OWNER",
        "ALREADY_LISTED", "ALREADY_SOLD", "NO_MONEY", "BUY_OWN", "BID_TOO_LOW",
        "AUCTION_ENDED", "SERVER_BUSY"
    };
    if (st >= 0 && st <= ST_SERVER_BUSY) {
        return names[st];
    }
    return "UNKNOWN";
}

static uint32_t get_u32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return ntohl(v);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    uint32_t n = htonl(v);
    memcpy(p, &n, 4);
}

/* 送一個請求、收回應；網路錯誤時印 STATUS=NET_ERROR 並結束程式 */
static uint16_t request(int fd, uint16_t op, const void *body, uint32_t len, uint8_t *resp, uint32_t *resp_len)
{
    uint32_t id = ++g_req_id;
    if (proto_send(fd, op, 0, id, body, len, g_encrypt) != PROTO_OK) {
        printf("STATUS=NET_ERROR\n");
        exit(2);
    }
    pkt_header_t h;
    int rc = proto_recv(fd, &h, resp, PROTO_MAX_BODY);
    if (rc != PROTO_OK) {
        printf("STATUS=NET_ERROR\nPROTO=%d\n", rc);
        exit(2);
    }
    if (h.opcode != (op | OP_RESPONSE) || h.req_id != id) {
        printf("STATUS=NET_ERROR\nMISMATCH=1\n");
        exit(2);
    }
    *resp_len = h.length;
    return h.status;
}

/* buf 裡面有沒有出現字串 s（用來檢查線路上是不是明文） */
static int contains(const uint8_t *buf, size_t len, const char *s)
{
    size_t n = strlen(s);
    for (size_t i = 0; n > 0 && i + n <= len; i++) {
        if (memcmp(buf + i, s, n) == 0) {
            return 1;
        }
    }
    return 0;
}

static int cmd_xor(int fd, const char *user, const char *password)
{
    login_req_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.username, sizeof(req.username), "%s", user);
    snprintf(req.password, sizeof(req.password), "%s", password);

    /* 自己組封包：Body XOR 加密 → 算 CRC32 → Header */
    uint8_t packet[sizeof(pkt_header_t) + sizeof(req)];
    uint8_t *body = packet + sizeof(pkt_header_t);
    memcpy(body, &req, sizeof(req));
    xor_crypt(body, sizeof(req));
    pkt_header_t h;
    h.magic = htons(PROTO_MAGIC);
    h.version = PROTO_VERSION;
    h.flags = FLAG_ENCRYPTED;
    h.length = htonl(sizeof(req));
    h.opcode = htons(OP_LOGIN);
    h.status = 0;
    h.req_id = htonl(77);
    h.checksum = htonl(crc32(body, sizeof(req)));
    memcpy(packet, &h, sizeof(h));

    int plain_in_wire = contains(body, sizeof(req), user) || contains(body, sizeof(req), password);
    printf("REQ_HEX=");
    for (size_t i = 0; i < 32; i++) {
        printf("%02X", body[i]);
    }
    printf("\n");

    if (net_send_all(fd, packet, sizeof(packet)) < 0) {
        printf("STATUS=NET_ERROR\n");
        return 2;
    }

    /* 收原始 bytes：先不經過 proto_recv，看線路上的樣子 */
    pkt_header_t rh;
    if (net_recv_all(fd, &rh, sizeof(rh)) != (ssize_t)sizeof(rh)) {
        printf("STATUS=NET_ERROR\n");
        return 2;
    }
    uint32_t len = ntohl(rh.length);
    uint8_t rbody[PROTO_MAX_BODY];
    if (len > sizeof(rbody) || (len > 0 && net_recv_all(fd, rbody, len) != (ssize_t)len)) {
        printf("STATUS=NET_ERROR\n");
        return 2;
    }
    int crc_ok = (len == 0) ? (ntohl(rh.checksum) == 0) : (crc32(rbody, len) == ntohl(rh.checksum));
    printf("RESP_FLAGS=%u\nRESP_LEN=%u\nRESP_CRC_OK=%d\n", (unsigned)rh.flags, (unsigned)len, crc_ok);
    printf("RESP_HEX=");
    for (uint32_t i = 0; i < len; i++) {
        printf("%02X", rbody[i]);
    }
    printf("\n");
    xor_crypt(rbody, len);   /* 解密 */
    uint16_t st = ntohs(rh.status);
    printf("STATUS=%s\nREQ_PLAINTEXT_VISIBLE=%d\n", status_name(st), plain_in_wire);
    if (st == ST_OK && len == sizeof(login_resp_t)) {
        printf("DECRYPTED_USER_ID=%u\nDECRYPTED_COINS=%u\n", get_u32(rbody), get_u32(rbody + 4));
    }
    return 0;
}

static int cmd_idle(int fd)
{
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    char c;
    ssize_t n = recv(fd, &c, 1, 0);   /* Server 關閉連線時 recv 回傳 0 */
    clock_gettime(CLOCK_MONOTONIC, &b);
    double sec = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
    printf("STATUS=%s\nCLOSED_AFTER=%.2f\n", n == 0 ? "CLOSED" : "UNEXPECTED", sec);
    return 0;
}

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1";
    uint16_t port = 9000;
    const char *password = "pokemon";
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 && i + 1 < argc) {
            host = argv[++i];
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            port = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "-P") == 0 && i + 1 < argc) {
            password = argv[++i];
        } else if (strcmp(argv[i], "--plain") == 0) {
            g_encrypt = 0;
        } else {
            break;
        }
    }
    if (argc - i < 2) {
        fprintf(stderr, "用法：probe [-h host] [-p port] [-P 密碼] [--plain] <帳號|-> <指令> [參數...]\n");
        return 2;
    }
    const char *user = argv[i];
    const char *cmd = argv[i + 1];
    char **args = argv + i + 2;
    int nargs = argc - i - 2;

    log_init(NULL);
    int fd = net_connect(host, port);
    if (fd < 0) {
        printf("STATUS=CONNECT_FAILED\n");
        return 2;
    }

    if (strcmp(cmd, "idle") == 0) {
        return cmd_idle(fd);
    }
    net_set_timeout(fd, 10);
    if (strcmp(cmd, "xor") == 0) {
        return cmd_xor(fd, user, password);
    }

    uint8_t resp[PROTO_MAX_BODY];
    uint32_t rlen = 0;
    uint16_t st;

    if (strcmp(user, "-") != 0) {
        login_req_t req;
        memset(&req, 0, sizeof(req));
        snprintf(req.username, sizeof(req.username), "%s", user);
        snprintf(req.password, sizeof(req.password), "%s", password);
        st = request(fd, OP_LOGIN, &req, sizeof(req), resp, &rlen);
        if (st != ST_OK || strcmp(cmd, "login") == 0) {
            printf("STATUS=%s\n", status_name(st));
            if (st == ST_OK) {
                printf("USER_ID=%u\nCOINS=%u\n", get_u32(resp), get_u32(resp + 4));
            }
            return 0;
        }
    }

    uint8_t body[16];
    memset(body, 0, sizeof(body));

    if (strcmp(cmd, "bag") == 0) {
        st = request(fd, OP_MY_BAG, NULL, 0, resp, &rlen);
        printf("STATUS=%s\n", status_name(st));
        if (st == ST_OK) {
            uint32_t count = get_u32(resp + 4);
            printf("COINS=%u\nCOUNT=%u\n", get_u32(resp), count);
            for (uint32_t k = 0; k < count; k++) {
                pokemon_info_t p;
                memcpy(&p, resp + 8 + k * sizeof(p), sizeof(p));
                printf("PK %u %u %u %u %u %s\n", ntohl(p.pokemon_id), ntohs(p.species), p.level,
                       p.rarity, ntohl(p.listing), pokedex_name(ntohs(p.species)));
            }
        }
    } else if (strcmp(cmd, "market") == 0) {
        put_u32(body, nargs > 0 ? (uint32_t)atoi(args[0]) : 0);
        put_u32(body + 4, nargs > 1 ? (uint32_t)atoi(args[1]) : 0);
        st = request(fd, OP_MARKET, body, 8, resp, &rlen);
        printf("STATUS=%s\n", status_name(st));
        if (st == ST_OK) {
            uint32_t count = get_u32(resp);
            printf("COUNT=%u\n", count);
            for (uint32_t k = 0; k < count; k++) {
                listing_info_t l;
                memcpy(&l, resp + 4 + k * sizeof(l), sizeof(l));
                printf("LS %u %u %u %u %u %u %u %u %s\n", ntohl(l.listing_id), ntohl(l.pokemon_id),
                       ntohl(l.seller), ntohl(l.price), ntohl(l.end_time), l.type, ntohs(l.species),
                       l.rarity, pokedex_name(ntohs(l.species)));
            }
        }
    } else if (strcmp(cmd, "sell") == 0 && nargs >= 2) {
        put_u32(body, (uint32_t)atoi(args[0]));
        put_u32(body + 4, (uint32_t)atoi(args[1]));
        st = request(fd, OP_SELL, body, 8, resp, &rlen);
        printf("STATUS=%s\n", status_name(st));
        if (st == ST_OK) {
            printf("LISTING=%u\n", get_u32(resp));
        }
    } else if (strcmp(cmd, "cancel") == 0 && nargs >= 1) {
        put_u32(body, (uint32_t)atoi(args[0]));
        st = request(fd, OP_CANCEL, body, 4, resp, &rlen);
        printf("STATUS=%s\n", status_name(st));
    } else if (strcmp(cmd, "buy") == 0 && nargs >= 1) {
        put_u32(body, (uint32_t)atoi(args[0]));
        st = request(fd, OP_BUY, body, 4, resp, &rlen);
        printf("STATUS=%s\n", status_name(st));
        if (st == ST_OK) {
            printf("POKEMON=%u\nCOINS_LEFT=%u\n", get_u32(resp), get_u32(resp + 4));
        }
    } else if (strcmp(cmd, "history") == 0) {
        st = request(fd, OP_HISTORY, NULL, 0, resp, &rlen);
        printf("STATUS=%s\n", status_name(st));
        if (st == ST_OK) {
            uint32_t count = get_u32(resp);
            printf("COUNT=%u\n", count);
            for (uint32_t k = 0; k < count; k++) {
                trade_info_t t;
                memcpy(&t, resp + 4 + k * sizeof(t), sizeof(t));
                printf("TR %u %u %u %u %u\n", ntohl(t.listing_id), ntohl(t.pokemon_id),
                       ntohl(t.seller), ntohl(t.buyer), ntohl(t.price));
            }
        }
    } else if (strcmp(cmd, "stats") == 0) {
        st = request(fd, OP_STATS, NULL, 0, resp, &rlen);
        printf("STATUS=%s\n", status_name(st));
        if (st == ST_OK) {
            stats_resp_t s;
            memcpy(&s, resp, sizeof(s));
            printf("TOTAL_REQUESTS=%u\nTRADES=%u\nTOTAL_COINS=%u\nPOKEMON=%u\nDOUBLE_SOLD=%u\nWORKERS=%u\n",
                   ntohl(s.total_requests), ntohl(s.trade_count), ntohl(s.total_coins),
                   ntohl(s.pokemon_count), ntohl(s.double_sold), ntohl(s.worker_count));
            uint32_t busy_slots = 0;
            for (uint32_t k = 0; k < ntohl(s.worker_count) && k < MAX_WORKERS; k++) {
                if (ntohl(s.worker_requests[k]) > 0) {
                    busy_slots++;
                }
            }
            printf("SLOTS_WITH_REQUESTS=%u\n", busy_slots);
        }
    } else if (strcmp(cmd, "auction") == 0 && nargs >= 3) {
        put_u32(body, (uint32_t)atoi(args[0]));
        put_u32(body + 4, (uint32_t)atoi(args[1]));
        put_u32(body + 8, (uint32_t)atoi(args[2]));
        st = request(fd, OP_AUCTION, body, 12, resp, &rlen);
        printf("STATUS=%s\n", status_name(st));
        if (st == ST_OK) {
            printf("LISTING=%u\n", get_u32(resp));
        }
    } else if (strcmp(cmd, "bid") == 0 && nargs >= 2) {
        put_u32(body, (uint32_t)atoi(args[0]));
        put_u32(body + 4, (uint32_t)atoi(args[1]));
        st = request(fd, OP_BID, body, 8, resp, &rlen);
        printf("STATUS=%s\n", status_name(st));
        if (rlen == 4) {
            printf("PRICE=%u\n", get_u32(resp));
        }
    } else if (strcmp(cmd, "heartbeat") == 0) {
        st = request(fd, OP_HEARTBEAT, NULL, 0, resp, &rlen);
        printf("STATUS=%s\n", status_name(st));
    } else {
        fprintf(stderr, "不認識的指令或參數不夠：%s\n", cmd);
        return 2;
    }

    request(fd, OP_LOGOUT, NULL, 0, resp, &rlen);
    close(fd);
    return 0;
}
