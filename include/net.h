/*
 * net.h —— TCP socket 的包裝函式
 *
 * 為什麼需要包裝：TCP 是一條「沒有分隔的位元組水管」，一次 send 不保證對方一次 recv 就收完。
 * net_send_all / net_recv_all 用迴圈收送到滿為止，其他人就不用每次自己寫迴圈。
 */
#ifndef NET_H
#define NET_H

#include <stddef.h>      /* size_t */
#include <stdint.h>      /* uint16_t */
#include <sys/types.h>   /* ssize_t */

/* 建立監聽 socket（有設 SO_REUSEADDR，Server 重開時不用等 port 釋放）。
 * port 傳 0 代表讓作業系統隨便挑一個空的 port（測試用）。
 * 回傳監聽 fd，失敗回傳 -1。 */
int net_listen(uint16_t port, int backlog);

/* 連線到 host:port，host 可以是 "127.0.0.1" 或 "localhost"。回傳連線 fd，失敗 -1。 */
int net_connect(const char *host, uint16_t port);

/* 設定收、送的逾時秒數（SO_RCVTIMEO 與 SO_SNDTIMEO）。seconds 為 0 代表不逾時。成功 0，失敗 -1。 */
int net_set_timeout(int fd, int seconds);

/* 送滿 len bytes 才回傳 len；失敗回傳 -1（errno 說明原因）。 */
ssize_t net_send_all(int fd, const void *buf, size_t len);

/* 收滿 len bytes 回傳 len；對方關閉回傳 0；錯誤或逾時回傳 -1
 * （逾時時 errno 為 EAGAIN 或 EWOULDBLOCK；被訊號打斷時 errno 為 EINTR）。 */
ssize_t net_recv_all(int fd, void *buf, size_t len);

#endif /* NET_H */
