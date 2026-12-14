/*
 * net.c —— TCP socket 的包裝函式
 *
 * 打電話比喻：
 *   Server：socket（買電話機）→ bind（申請號碼：IP＋port）→ listen（開始等電話）→ accept（接起來）
 *   Client：socket（買電話機）→ connect（撥號）
 */
#include "net.h"
#include "log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

int net_listen(uint16_t port, int backlog)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);   /* AF_INET = IPv4，SOCK_STREAM = TCP */
    if (fd < 0) {
        log_error("socket 失敗: %s", strerror(errno));
        return -1;
    }

    /* SO_REUSEADDR：Server 關掉後 port 會被系統保留一陣子（TIME_WAIT），
     * 沒設這個的話，馬上重開 Server 會出現 "Address already in use"。 */
    int yes = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0) {
        log_error("setsockopt(SO_REUSEADDR) 失敗: %s", strerror(errno));
        close(fd);
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);   /* 接受這台電腦所有網路卡進來的連線 */
    addr.sin_port        = htons(port);         /* port 也是多 byte 整數，要轉網路順序 */

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        log_error("bind port %u 失敗: %s", (unsigned)port, strerror(errno));
        close(fd);
        return -1;
    }

    /* backlog：還沒被 accept 的連線最多可以排幾條隊 */
    if (listen(fd, backlog) < 0) {
        log_error("listen 失敗: %s", strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

int net_connect(const char *host, uint16_t port)
{
    /* getaddrinfo 會把 "localhost" 或 "127.0.0.1" 這種文字轉成可以連線的位址 */
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;       /* 只用 IPv4 */
    hints.ai_socktype = SOCK_STREAM;   /* TCP */

    char port_str[16];   /* port 最大 65535，5 個字就夠；留大一點讓編譯器不會警告可能被截斷 */
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    int rc = getaddrinfo(host, port_str, &hints, &res);
    if (rc != 0) {
        log_error("找不到主機 %s: %s", host, gai_strerror(rc));
        return -1;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        log_error("socket 失敗: %s", strerror(errno));
        freeaddrinfo(res);
        return -1;
    }

    if (connect(fd, res->ai_addr, res->ai_addrlen) < 0) {
        log_error("連線到 %s:%u 失敗: %s", host, (unsigned)port, strerror(errno));
        close(fd);
        freeaddrinfo(res);
        return -1;
    }

    freeaddrinfo(res);   /* getaddrinfo 配置的記憶體要還回去 */
    return fd;
}

int net_set_timeout(int fd, int seconds)
{
    struct timeval tv;
    tv.tv_sec  = seconds;
    tv.tv_usec = 0;

    /* 設好之後，recv 等超過 seconds 秒會回傳 -1，errno 為 EAGAIN／EWOULDBLOCK，
     * 程式就不會永遠卡在 recv 上。沒有逾時的話，一個不送資料的 Client 會霸佔 worker。 */
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        log_error("setsockopt(SO_RCVTIMEO) 失敗: %s", strerror(errno));
        return -1;
    }
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0) {
        log_error("setsockopt(SO_SNDTIMEO) 失敗: %s", strerror(errno));
        return -1;
    }
    return 0;
}

/*
 * 送滿 len bytes。
 * send 可能只送出一部分（例如對方的接收緩衝區快滿了），所以要用迴圈把剩下的繼續送。
 *
 * MSG_NOSIGNAL：對方已經斷線時再 send，Linux 預設會送 SIGPIPE 訊號把整個行程殺掉；
 * 加了這個旗標就改成回傳 -1（errno＝EPIPE），worker 可以正常處理斷線，不會整個掛掉。
 */
ssize_t net_send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    size_t sent = 0;

    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            /* 包含逾時（EAGAIN）與被訊號打斷（EINTR），一律交給呼叫者判斷 errno */
            return -1;
        }
        sent += (size_t)n;
    }
    return (ssize_t)len;
}

/*
 * 收滿 len bytes。
 * recv 的回傳值：
 *   > 0：收到幾個 bytes（可能比要求的少，所以要用迴圈繼續收）
 *   = 0：對方關閉連線
 *   < 0：錯誤或逾時
 * 被訊號打斷（EINTR）時直接回傳 -1 而不重試：Server 按 Ctrl+C 時，
 * worker 才能馬上從 recv 跳出來收尾，不用等到逾時。
 */
ssize_t net_recv_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    size_t got = 0;

    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n == 0) {
            return 0;
        }
        if (n < 0) {
            return -1;
        }
        got += (size_t)n;
    }
    return (ssize_t)len;
}
