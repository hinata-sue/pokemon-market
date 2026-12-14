/*
 * protocol.h —— 寶可夢交易所的自訂通訊協定（全組共用的合約）
 *
 * 每個封包 = 20 bytes 固定 Header + 0～4096 bytes Body。
 * Header 與 Body 裡所有多 byte 整數一律用「網路位元組順序」（big-endian）：
 *   送出前 htons/htonl，收到後 ntohs/ntohl；字串與 uint8_t 不用轉。
 *
 * 這個檔案的內容（封包格式、OpCode、狀態碼、Body 結構、函式宣告）
 * 是四個人的程式接在一起的依據，要修改請先在群組講好，再由 A 修改。
 */
#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdint.h>

/* ===================== 一、Header ===================== */

#define PROTO_MAGIC     0x504B   /* "PK"：收到的封包開頭不是這個值，就代表不是我們的封包 */
#define PROTO_VERSION   1
#define PROTO_MAX_BODY  4096     /* Body 上限；限制大小才不會被一個超大 length 騙去收一大堆資料 */
#define FLAG_ENCRYPTED  0x01     /* flags 的 bit 0：Body 已用 XOR 加密 */
#define OP_RESPONSE     0x8000   /* 回應的 opcode = 請求的 opcode | 0x8000，一看就知道是請求還是回應 */

typedef struct {
    uint16_t magic;      /* 位移 0：固定 0x504B */
    uint8_t  version;    /* 位移 2：固定 1 */
    uint8_t  flags;      /* 位移 3：bit 0 = 1 表示 Body 已加密 */
    uint32_t length;     /* 位移 4：Body 長度，上限 4096 */
    uint16_t opcode;     /* 位移 8：操作代碼 */
    uint16_t status;     /* 位移 10：回應的狀態碼；請求填 0 */
    uint32_t req_id;     /* 位移 12：請求編號，回應帶回同一個值 */
    uint32_t checksum;   /* 位移 16：Body「加密後內容」的 CRC32；Body 長度 0 時為 0 */
} pkt_header_t;

/* 每個欄位都剛好放在「自己大小的倍數」的位置，編譯器不需要補空白（padding），
 * 所以剛好 20 bytes。如果有人改了欄位順序讓大小變了，這行會讓編譯直接失敗。 */
_Static_assert(sizeof(pkt_header_t) == 20, "header must be 20 bytes");

/* ===================== 二、OpCode ===================== */

enum {
    OP_LOGIN     = 0x0001,   /* 請求 login_req_t       → 回應 login_resp_t */
    OP_MY_BAG    = 0x0002,   /* 請求 無                → 回應 bag_resp_head_t + count 筆 pokemon_info_t */
    OP_MARKET    = 0x0003,   /* 請求 market_req_t      → 回應 uint32_t count + count 筆 listing_info_t（最多 100） */
    OP_SELL      = 0x0004,   /* 請求 sell_req_t        → 回應 uint32_t listing_id */
    OP_CANCEL    = 0x0005,   /* 請求 uint32_t listing_id → 回應 無，看 status */
    OP_BUY       = 0x0006,   /* 請求 uint32_t listing_id → 回應 buy_resp_t */
    OP_HISTORY   = 0x0007,   /* 請求 無                → 回應 uint32_t count + count 筆 trade_info_t（最近 20 筆） */
    OP_STATS     = 0x0008,   /* 請求 無                → 回應 stats_resp_t */
    OP_HEARTBEAT = 0x0009,   /* 請求 無                → 回應 無（加分） */
    OP_LOGOUT    = 0x000A,   /* 請求 無                → 回應 無 */
    OP_AUCTION   = 0x0011,   /* 請求 auction_req_t     → 回應 uint32_t listing_id（加分） */
    OP_BID       = 0x0012    /* 請求 bid_req_t         → 回應 uint32_t current_price（加分） */
};

/* ===================== 三、狀態碼 ===================== */

enum {
    ST_OK             = 0,
    ST_BAD_REQUEST    = 1,
    ST_AUTH_FAILED    = 2,
    ST_NOT_LOGGED_IN  = 3,
    ST_NOT_FOUND      = 4,
    ST_NOT_OWNER      = 5,
    ST_ALREADY_LISTED = 6,
    ST_ALREADY_SOLD   = 7,
    ST_NO_MONEY       = 8,
    ST_BUY_OWN        = 9,
    ST_BID_TOO_LOW    = 10,
    ST_AUCTION_ENDED  = 11,
    ST_SERVER_BUSY    = 12
};

/* ===================== 四、Body 結構 ===================== */
/* 注意：以下結構裡的多 byte 欄位，放進封包前都要 htonl/htons，收到後都要 ntohl/ntohs。 */

/* 稀有度只在這裡定義一次；server/market.h 請直接 #include "protocol.h"，不要再定義，
 * 否則同一個名字定義兩次會編譯失敗。 */
enum { RARITY_COMMON = 1, RARITY_RARE = 2, RARITY_LEGENDARY = 3 };

typedef struct { char username[32]; char password[32]; } login_req_t;   /* 字串不足的部分補 0 */
typedef struct { uint32_t user_id; uint32_t coins; } login_resp_t;

typedef struct { uint32_t coins; uint32_t count; } bag_resp_head_t;
typedef struct {                 /* 12 bytes */
    uint32_t pokemon_id;
    uint16_t species;            /* 圖鑑編號，用 pokedex_name() 查名字 */
    uint8_t  level;              /* 5～50 */
    uint8_t  rarity;
    uint32_t listing;            /* 0 = 沒有上架 */
} pokemon_info_t;

typedef struct { uint32_t rarity; uint32_t page; } market_req_t;   /* rarity 0 = 全部；page 從 0 開始 */
typedef struct {                 /* 32 bytes */
    uint32_t listing_id;
    uint32_t pokemon_id;
    uint32_t seller;
    uint32_t price;              /* 拍賣時為目前最高價 */
    uint32_t end_time;           /* 拍賣結束時間（Unix 秒），一口價為 0 */
    uint16_t species;
    uint8_t  level;
    uint8_t  rarity;
    uint8_t  type;               /* 0 = 一口價，1 = 拍賣 */
    uint8_t  pad[7];             /* 補到 32 bytes，一頁 100 筆 + 4 bytes count = 3204 bytes，不超過 4096 */
} listing_info_t;

typedef struct { uint32_t pokemon_id; uint32_t price; } sell_req_t;      /* price 1～99999 */
typedef struct { uint32_t pokemon_id; uint32_t coins_left; } buy_resp_t;

typedef struct {                 /* 28 bytes */
    uint32_t listing_id, pokemon_id, seller, buyer, price, time;
    uint16_t species;
    uint8_t  level;
    uint8_t  rarity;
} trade_info_t;

/* server/market.h 也會用到 MAX_WORKERS；加上 #ifndef，誰先被 include 都不會重複定義。
 * Server 是「動態 worker 池」，一個 worker 一次只服務一條連線；
 * 壓力測試的 100 條連線要真的同時被服務，上限就要超過 100，所以給 128。
 * （stats_resp_t 因此是 6 × 4 + 128 × 4 = 536 bytes，仍然放得進一個 Body。） */
#ifndef MAX_WORKERS
#define MAX_WORKERS 128
#endif

typedef struct {
    uint32_t total_requests;
    uint32_t trade_count;
    uint32_t total_coins;        /* 所有人金幣 + 拍賣凍結金幣，應永遠是 1000000 */
    uint32_t pokemon_count;      /* 應永遠是 3000 */
    uint32_t double_sold;        /* 同一商品成交超過一次的數量，應永遠是 0 */
    uint32_t worker_count;       /* worker_requests 前幾格有意義（＝worker 池曾經用到的槽位數） */
    uint32_t worker_requests[MAX_WORKERS];   /* 每個 worker 槽位處理過的請求數 */
} stats_resp_t;

typedef struct { uint32_t pokemon_id; uint32_t start_price; uint32_t seconds; } auction_req_t;  /* seconds 30～600 */
typedef struct { uint32_t listing_id; uint32_t amount; } bid_req_t;

/* 結構大小寫錯，四個人的程式就會對不起來，讓編譯器幫忙檢查 */
_Static_assert(sizeof(login_req_t)    == 64, "login_req_t must be 64 bytes");
_Static_assert(sizeof(pokemon_info_t) == 12, "pokemon_info_t must be 12 bytes");
_Static_assert(sizeof(listing_info_t) == 32, "listing_info_t must be 32 bytes");
_Static_assert(sizeof(trade_info_t)   == 28, "trade_info_t must be 28 bytes");
_Static_assert(sizeof(stats_resp_t)   <= PROTO_MAX_BODY, "stats_resp_t must fit in one body");

/* ===================== 五、收送函式（實作在 lib/protocol.c） ===================== */

enum {
    PROTO_OK         = 0,
    PROTO_CLOSED     = -1,   /* 對方關閉連線 */
    PROTO_TIMEOUT    = -2,   /* 等太久沒收到（net_set_timeout 設的秒數到了） */
    PROTO_BAD_PACKET = -3,   /* magic、version、length 或 CRC 不對 */
    PROTO_ERROR      = -4    /* 其他錯誤（參數錯、系統呼叫失敗、被訊號打斷） */
};

/*
 * 送出一個封包。
 *   body 可為 NULL（此時 len 必須為 0）；len 不可超過 PROTO_MAX_BODY。
 *   encrypt 非 0 時，Body 會先 XOR 加密再算 CRC32（呼叫者的 body 內容不會被改到）。
 *   不會轉換 Body 內的欄位：Body 裡的整數請呼叫者自己先 htonl/htons。
 * 回傳：PROTO_OK；或 PROTO_CLOSED / PROTO_TIMEOUT / PROTO_ERROR。
 */
int proto_send(int fd, uint16_t opcode, uint16_t status, uint32_t req_id,
               const void *body, uint32_t len, int encrypt);

/*
 * 收一個封包。
 *   成功（PROTO_OK）：hdr 已轉回主機順序；body 已驗證 CRC 並解密（Body 欄位仍是網路順序，呼叫者自己 ntohl）。
 *   length 大於 max_len 或 PROTO_MAX_BODY → PROTO_BAD_PACKET。
 *   逾時 → PROTO_TIMEOUT；對方關閉 → PROTO_CLOSED。
 *   回傳 PROTO_BAD_PACKET 時，只要 Header 有收到，hdr 仍會填好，
 *   Server 可以用 hdr->opcode | OP_RESPONSE 和 hdr->req_id 回一個 ST_BAD_REQUEST，然後關閉這條連線。
 */
int proto_recv(int fd, pkt_header_t *hdr, void *body, uint32_t max_len);

const char *proto_status_str(uint16_t status);   /* 狀態碼 → 中文訊息，例如 ST_NO_MONEY → "金幣不足" */
const char *proto_opcode_str(uint16_t opcode);   /* 例如 0x0006（或回應 0x8006）→ "BUY"，給 log 用 */

#endif /* PROTOCOL_H */
