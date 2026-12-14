/*
 * test_protocol.c —— 測試封包收送
 *
 * 用 socketpair() 建立「一對已經連好的 socket」：從一端寫進去的資料，從另一端讀得到。
 * 不用真的開 Server，就能測試 proto_send / proto_recv。
 *
 * 1. 送 OP_LOGIN，收方拿到的 opcode、req_id、Body 都正確
 * 2. 開加密再送一次：線路上不是明文，收方解密後一樣正確
 * 3. 手動送一個 CRC 錯誤的封包 → PROTO_BAD_PACKET，而且 hdr 的 req_id 還是拿得到
 * 4. 手動送一個 length = 5000 的 Header → PROTO_BAD_PACKET
 * 5. Body 比收方的 max_len 大 → PROTO_BAD_PACKET
 * 6. 錯誤的 magic → PROTO_BAD_PACKET
 * 7. 沒有 Body 的回應封包（opcode | 0x8000、status）
 * 8. 對方關閉 → PROTO_CLOSED
 * 9. proto_status_str、proto_opcode_str
 * 最後印出一個 LOGIN 封包前 20 bytes 的樣子。
 */
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "crypto.h"
#include "net.h"
#include "protocol.h"

static int failures = 0;

static void check(int ok, const char *what)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        failures++;
    }
}

/* 建立一對連好的 socket：sv[0] 當送方、sv[1] 當收方 */
static void make_pair(int sv[2])
{
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        perror("socketpair");
        exit(1);
    }
    /* 萬一程式有 bug 收不到資料，2 秒後逾時，測試不會永遠卡住 */
    net_set_timeout(sv[0], 2);
    net_set_timeout(sv[1], 2);
}

static void close_pair(int sv[2])
{
    close(sv[0]);
    close(sv[1]);
}

/* 準備一個 LOGIN 請求的 Body：字串不足的部分補 0 */
static login_req_t make_login(void)
{
    login_req_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.username, sizeof(req.username), "%s", "trainer0042");
    snprintf(req.password, sizeof(req.password), "%s", "pokemon");
    return req;
}

/* 自己組一個 Header（測試壞封包用），欄位都先轉成網路順序 */
static pkt_header_t make_raw_header(uint16_t magic, uint32_t length, uint16_t opcode,
                                   uint32_t req_id, uint32_t checksum)
{
    pkt_header_t h;
    memset(&h, 0, sizeof(h));
    h.magic    = htons(magic);
    h.version  = PROTO_VERSION;
    h.flags    = 0;
    h.length   = htonl(length);
    h.opcode   = htons(opcode);
    h.status   = 0;
    h.req_id   = htonl(req_id);
    h.checksum = htonl(checksum);
    return h;
}

static void test_plain_login(void)
{
    int sv[2];
    make_pair(sv);
    login_req_t req = make_login();

    int rc = proto_send(sv[0], OP_LOGIN, 0, 7, &req, sizeof(req), 0);
    check(rc == PROTO_OK, "1. proto_send(LOGIN) 成功");

    pkt_header_t hdr;
    unsigned char body[PROTO_MAX_BODY];
    rc = proto_recv(sv[1], &hdr, body, sizeof(body));
    check(rc == PROTO_OK, "1. proto_recv 成功");
    check(hdr.opcode == OP_LOGIN, "1. opcode 是 LOGIN");
    check(hdr.req_id == 7, "1. req_id 是 7");
    check(hdr.length == sizeof(req), "1. length 是 64");
    check((hdr.flags & FLAG_ENCRYPTED) == 0, "1. 沒有加密旗標");
    check(memcmp(body, &req, sizeof(req)) == 0, "1. Body 內容和送出的一樣");

    close_pair(sv);
}

static void test_encrypted_login(void)
{
    int sv[2];
    login_req_t req = make_login();

    /* 2a. 用 net_recv_all 直接看線路上的原始 bytes：Body 應該不是明文 */
    make_pair(sv);
    proto_send(sv[0], OP_LOGIN, 0, 8, &req, sizeof(req), 1);
    unsigned char raw[sizeof(pkt_header_t) + sizeof(login_req_t)];
    ssize_t n = net_recv_all(sv[1], raw, sizeof(raw));
    check(n == (ssize_t)sizeof(raw), "2. 收到 20 + 64 bytes 原始封包");
    check(memcmp(raw + sizeof(pkt_header_t), &req, sizeof(req)) != 0, "2. 線路上的 Body 不是明文");
    close_pair(sv);

    /* 2b. 用 proto_recv 收：會自動解密 */
    make_pair(sv);
    proto_send(sv[0], OP_LOGIN, 0, 8, &req, sizeof(req), 1);
    pkt_header_t hdr;
    unsigned char body[PROTO_MAX_BODY];
    int rc = proto_recv(sv[1], &hdr, body, sizeof(body));
    check(rc == PROTO_OK, "2. 加密封包 proto_recv 成功");
    check((hdr.flags & FLAG_ENCRYPTED) != 0, "2. 有加密旗標");
    check(memcmp(body, &req, sizeof(req)) == 0, "2. 解密後 Body 和原本一樣");
    close_pair(sv);
}

static void test_bad_crc(void)
{
    int sv[2];
    make_pair(sv);
    login_req_t req = make_login();

    /* checksum 故意 +1，讓它和真正的 CRC 對不上 */
    uint32_t wrong = crc32(&req, sizeof(req)) + 1;
    pkt_header_t h = make_raw_header(PROTO_MAGIC, sizeof(req), OP_LOGIN, 99, wrong);
    net_send_all(sv[0], &h, sizeof(h));
    net_send_all(sv[0], &req, sizeof(req));

    printf("（下面這行 ERROR 是故意的）\n");
    pkt_header_t hdr;
    unsigned char body[PROTO_MAX_BODY];
    int rc = proto_recv(sv[1], &hdr, body, sizeof(body));
    check(rc == PROTO_BAD_PACKET, "3. CRC 錯誤 → PROTO_BAD_PACKET");
    check(hdr.req_id == 99 && hdr.opcode == OP_LOGIN, "3. CRC 錯誤時 hdr 仍有 opcode 與 req_id，可以回 ST_BAD_REQUEST");
    close_pair(sv);
}

static void test_too_long(void)
{
    int sv[2];
    make_pair(sv);

    pkt_header_t h = make_raw_header(PROTO_MAGIC, 5000, OP_LOGIN, 1, 0);
    net_send_all(sv[0], &h, sizeof(h));

    printf("（下面這行 ERROR 是故意的）\n");
    pkt_header_t hdr;
    unsigned char body[PROTO_MAX_BODY];
    int rc = proto_recv(sv[1], &hdr, body, sizeof(body));
    check(rc == PROTO_BAD_PACKET, "4. length = 5000 → PROTO_BAD_PACKET");
    close_pair(sv);
}

static void test_over_max_len(void)
{
    int sv[2];
    make_pair(sv);
    login_req_t req = make_login();
    proto_send(sv[0], OP_LOGIN, 0, 1, &req, sizeof(req), 0);

    printf("（下面這行 ERROR 是故意的）\n");
    pkt_header_t hdr;
    unsigned char small[10];
    int rc = proto_recv(sv[1], &hdr, small, sizeof(small));
    check(rc == PROTO_BAD_PACKET, "5. Body 64 bytes 但 max_len 只有 10 → PROTO_BAD_PACKET");
    close_pair(sv);
}

static void test_bad_magic(void)
{
    int sv[2];
    make_pair(sv);

    pkt_header_t h = make_raw_header(0x4745, 0, OP_LOGIN, 1, 0);   /* 0x4745 是 "GE"，像 HTTP 的 GET */
    net_send_all(sv[0], &h, sizeof(h));

    printf("（下面這行 ERROR 是故意的）\n");
    pkt_header_t hdr;
    unsigned char body[PROTO_MAX_BODY];
    int rc = proto_recv(sv[1], &hdr, body, sizeof(body));
    check(rc == PROTO_BAD_PACKET, "6. magic 錯誤 → PROTO_BAD_PACKET");
    close_pair(sv);
}

static void test_empty_response(void)
{
    int sv[2];
    make_pair(sv);

    int rc = proto_send(sv[0], OP_BUY | OP_RESPONSE, ST_NO_MONEY, 42, NULL, 0, 0);
    check(rc == PROTO_OK, "7. 送出沒有 Body 的回應");

    pkt_header_t hdr;
    unsigned char body[PROTO_MAX_BODY];
    rc = proto_recv(sv[1], &hdr, body, sizeof(body));
    check(rc == PROTO_OK, "7. proto_recv 成功");
    check(hdr.opcode == (OP_BUY | OP_RESPONSE), "7. opcode 是 0x8006（BUY 的回應）");
    check(hdr.status == ST_NO_MONEY, "7. status 是 ST_NO_MONEY");
    check(hdr.length == 0 && hdr.checksum == 0, "7. length 與 checksum 都是 0");
    close_pair(sv);
}

static void test_closed(void)
{
    int sv[2];
    make_pair(sv);
    close(sv[0]);   /* 送方直接關掉 */

    pkt_header_t hdr;
    unsigned char body[PROTO_MAX_BODY];
    int rc = proto_recv(sv[1], &hdr, body, sizeof(body));
    check(rc == PROTO_CLOSED, "8. 對方關閉 → PROTO_CLOSED");
    close(sv[1]);
}

static void test_strings(void)
{
    check(strcmp(proto_status_str(ST_NO_MONEY), "金幣不足") == 0, "9. proto_status_str(ST_NO_MONEY) 是「金幣不足」");
    check(strcmp(proto_status_str(999), "未知的錯誤") == 0, "9. 未知的狀態碼");
    check(strcmp(proto_opcode_str(OP_BUY), "BUY") == 0, "9. proto_opcode_str(0x0006) 是 BUY");
    check(strcmp(proto_opcode_str(OP_BUY | OP_RESPONSE), "BUY") == 0, "9. proto_opcode_str(0x8006) 也是 BUY");
}

/* 印出一個加密 LOGIN 封包（req_id = 7）的前 20 bytes，簡報可以用 */
static void dump_login_header(void)
{
    int sv[2];
    make_pair(sv);
    login_req_t req = make_login();
    proto_send(sv[0], OP_LOGIN, 0, 7, &req, sizeof(req), 1);

    unsigned char raw[sizeof(pkt_header_t) + sizeof(login_req_t)];
    if (net_recv_all(sv[1], raw, sizeof(raw)) == (ssize_t)sizeof(raw)) {
        printf("--- 加密的 LOGIN 封包（req_id = 7）前 20 bytes ---\n  ");
        for (size_t i = 0; i < sizeof(pkt_header_t); i++) {
            printf("%02X ", raw[i]);
        }
        printf("\n");
        printf("  magic=50 4B  version=01  flags=01(加密)  length=00 00 00 40(64)\n");
        printf("  opcode=00 01(LOGIN)  status=00 00  req_id=00 00 00 07  checksum=後 4 bytes\n");
    }
    close_pair(sv);
}

int main(void)
{
    test_plain_login();
    test_encrypted_login();
    test_bad_crc();
    test_too_long();
    test_over_max_len();
    test_bad_magic();
    test_empty_response();
    test_closed();
    test_strings();
    dump_login_header();

    if (failures == 0) {
        printf("test_protocol：全部通過\n");
        return 0;
    }
    printf("test_protocol：%d 項失敗\n", failures);
    return 1;
}
