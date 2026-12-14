/*
 * protocol.c —— 封包的收送
 *
 * 送出順序：準備 Body →（要加密就）XOR → 對 Body 算 CRC32 → 填 Header 並轉網路順序 → 送出
 * 收到順序：收滿 20 bytes Header → 轉主機順序 → 檢查 magic、version、length
 *           → 收滿 Body → 比對 CRC32 →（有加密旗標就）XOR 解密
 *
 * 為什麼「先加密再算 CRC」：收方不用先解密，就能判斷封包在路上有沒有壞掉。
 */
#include "protocol.h"
#include "crypto.h"
#include "log.h"
#include "net.h"

#include <arpa/inet.h>   /* htons、htonl、ntohs、ntohl */
#include <errno.h>
#include <string.h>

/* net_send_all / net_recv_all 失敗（回傳 -1）時，依 errno 換成 PROTO_ 開頭的結果 */
static int errno_to_proto(void)
{
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return PROTO_TIMEOUT;   /* net_set_timeout 設的秒數到了 */
    }
    if (errno == ECONNRESET || errno == EPIPE) {
        return PROTO_CLOSED;    /* 對方強制斷線 */
    }
    return PROTO_ERROR;         /* 其他錯誤，包含被訊號打斷（EINTR） */
}

int proto_send(int fd, uint16_t opcode, uint16_t status, uint32_t req_id,
               const void *body, uint32_t len, int encrypt)
{
    if (len > PROTO_MAX_BODY || (body == NULL && len > 0)) {
        log_error("proto_send: 參數錯誤（opcode=%s, len=%u）", proto_opcode_str(opcode), (unsigned)len);
        return PROTO_ERROR;
    }

    /*
     * 把 Header 和 Body 放進同一塊記憶體，一次送出。
     * 如果分兩次 send（先 Header 再 Body），TCP 的 Nagle 演算法可能讓第二段延遲約 40 毫秒才送，
     * 壓力測試的延遲數字會變得很難看。封包在線路上的樣子和分兩次送完全一樣，只是送得比較快。
     */
    unsigned char packet[sizeof(pkt_header_t) + PROTO_MAX_BODY];
    unsigned char *payload = packet + sizeof(pkt_header_t);   /* Body 放在 Header 後面 */

    /* 1. 複製 Body：之後加密是在 packet 裡改，不會動到呼叫者傳進來的資料 */
    if (len > 0) {
        memcpy(payload, body, len);
    }

    /* 2. 要加密就 XOR，並在 flags 設 bit 0 */
    uint8_t flags = 0;
    if (encrypt) {
        xor_crypt(payload, len);
        flags |= FLAG_ENCRYPTED;
    }

    /* 3. 對「加密後」的 Body 算 CRC32；沒有 Body 時固定為 0 */
    uint32_t checksum = (len > 0) ? crc32(payload, len) : 0;

    /* 4. 填 Header，多 byte 欄位都要轉成網路順序 */
    pkt_header_t hdr;
    hdr.magic    = htons(PROTO_MAGIC);
    hdr.version  = PROTO_VERSION;   /* 1 byte，不用轉 */
    hdr.flags    = flags;           /* 1 byte，不用轉 */
    hdr.length   = htonl(len);
    hdr.opcode   = htons(opcode);
    hdr.status   = htons(status);
    hdr.req_id   = htonl(req_id);
    hdr.checksum = htonl(checksum);
    memcpy(packet, &hdr, sizeof(hdr));

    /* 5. 一次送出 Header + Body */
    if (net_send_all(fd, packet, sizeof(hdr) + len) < 0) {
        int rc = errno_to_proto();
        if (rc == PROTO_ERROR) {
            log_error("proto_send %s 失敗: %s", proto_opcode_str(opcode), strerror(errno));
        }
        return rc;
    }
    return PROTO_OK;
}

int proto_recv(int fd, pkt_header_t *hdr, void *body, uint32_t max_len)
{
    pkt_header_t h;

    /* 1. 先收滿 20 bytes Header。知道 Body 有多長之後，才知道接下來要收多少 */
    ssize_t n = net_recv_all(fd, &h, sizeof(h));
    if (n == 0) {
        return PROTO_CLOSED;
    }
    if (n < 0) {
        return errno_to_proto();
    }

    /* 2. 轉回主機順序（1 byte 的 version、flags 不用轉）。
     *    先把結果交給呼叫者：就算後面檢查失敗，Server 也能用 opcode、req_id 回一個 ST_BAD_REQUEST */
    h.magic    = ntohs(h.magic);
    h.length   = ntohl(h.length);
    h.opcode   = ntohs(h.opcode);
    h.status   = ntohs(h.status);
    h.req_id   = ntohl(h.req_id);
    h.checksum = ntohl(h.checksum);
    *hdr = h;

    /* 3. 檢查 Header。不是我們的封包、或 length 大得離譜，就不要照單全收，
     *    否則對方送一個 length = 40 億，我們就會傻傻地一直等、或寫爆緩衝區。 */
    if (h.magic != PROTO_MAGIC) {
        log_error("收到錯誤的 magic 0x%04X（應為 0x%04X）", (unsigned)h.magic, (unsigned)PROTO_MAGIC);
        return PROTO_BAD_PACKET;
    }
    if (h.version != PROTO_VERSION) {
        log_error("不支援的協定版本 %u", (unsigned)h.version);
        return PROTO_BAD_PACKET;
    }
    if (h.length > PROTO_MAX_BODY || h.length > max_len) {
        log_error("Body 長度 %u 超過上限（PROTO_MAX_BODY=%d, max_len=%u）",
                  (unsigned)h.length, PROTO_MAX_BODY, (unsigned)max_len);
        return PROTO_BAD_PACKET;
    }

    /* 4. 沒有 Body 的封包，checksum 規定是 0 */
    if (h.length == 0) {
        if (h.checksum != 0) {
            log_error("%s: 沒有 Body 但 checksum 不是 0", proto_opcode_str(h.opcode));
            return PROTO_BAD_PACKET;
        }
        return PROTO_OK;
    }

    if (body == NULL) {
        log_error("proto_recv: body 為 NULL 但封包有 %u bytes 的 Body", (unsigned)h.length);
        return PROTO_ERROR;
    }

    /* 5. 收滿 Body */
    n = net_recv_all(fd, body, h.length);
    if (n == 0) {
        return PROTO_CLOSED;
    }
    if (n < 0) {
        return errno_to_proto();
    }

    /* 6. 比對 CRC32：算出來的和 Header 裡的不一樣，代表 Body 在路上壞掉了 */
    uint32_t crc = crc32(body, h.length);
    if (crc != h.checksum) {
        log_error("%s（req_id=%u）checksum 不符：收到 0x%08X，算出 0x%08X",
                  proto_opcode_str(h.opcode), (unsigned)h.req_id,
                  (unsigned)h.checksum, (unsigned)crc);
        return PROTO_BAD_PACKET;
    }

    /* 7. 有加密旗標就解密（XOR 做第二次就還原） */
    if (h.flags & FLAG_ENCRYPTED) {
        xor_crypt(body, h.length);
    }
    return PROTO_OK;
}

const char *proto_status_str(uint16_t status)
{
    switch (status) {
    case ST_OK:             return "成功";
    case ST_BAD_REQUEST:    return "請求格式錯誤";
    case ST_AUTH_FAILED:    return "帳號或密碼錯誤";
    case ST_NOT_LOGGED_IN:  return "請先登入";
    case ST_NOT_FOUND:      return "找不到這個商品或寶可夢";
    case ST_NOT_OWNER:      return "這不是你的寶可夢或商品";
    case ST_ALREADY_LISTED: return "這隻寶可夢已經在上架或拍賣中";
    case ST_ALREADY_SOLD:   return "商品已被買走或已下架";
    case ST_NO_MONEY:       return "金幣不足";
    case ST_BUY_OWN:        return "不能買自己的商品";
    case ST_BID_TOO_LOW:    return "出價必須高於目前最高價";
    case ST_AUCTION_ENDED:  return "拍賣已結束";
    case ST_SERVER_BUSY:    return "伺服器忙碌，請稍後再試";
    default:                return "未知的錯誤";
    }
}

const char *proto_opcode_str(uint16_t opcode)
{
    /* 回應的 opcode 多了 0x8000，用 & 0x7FFF 把那個 bit 清掉，請求和回應就印出同一個名字 */
    switch (opcode & 0x7FFF) {
    case OP_LOGIN:     return "LOGIN";
    case OP_MY_BAG:    return "MY_BAG";
    case OP_MARKET:    return "MARKET";
    case OP_SELL:      return "SELL";
    case OP_CANCEL:    return "CANCEL";
    case OP_BUY:       return "BUY";
    case OP_HISTORY:   return "HISTORY";
    case OP_STATS:     return "STATS";
    case OP_HEARTBEAT: return "HEARTBEAT";
    case OP_LOGOUT:    return "LOGOUT";
    case OP_AUCTION:   return "AUCTION";
    case OP_BID:       return "BID";
    default:           return "UNKNOWN";
    }
}
