/*
 * log.c —— 日誌系統
 *
 * 多行程同時寫同一個檔案不交錯的兩個關鍵：
 *   1. 用 O_APPEND 開檔：每次 write() 之前，作業系統會先把寫入位置移到檔案最尾端，
 *      而且「移到尾端＋寫入」是一起完成的，兩個行程不會寫到同一個位置互相蓋掉。
 *   2. 一整行先在記憶體裡組好，再用「一次」write() 寫出：
 *      如果分成「先寫時間、再寫訊息」兩次 write，別的行程可能插在中間，一行就被切斷了。
 */
#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOG_LINE_MAX 1024   /* 一行最長 1024 bytes，超過的部分會被截掉 */

/* static：這個變數只有 log.c 看得到，別的檔案不會不小心改到。-1 代表沒有開 log 檔。 */
static int log_fd = -1;

void log_init(const char *path)
{
    /* 重複呼叫時，先關掉舊的檔案 */
    if (log_fd >= 0) {
        close(log_fd);
        log_fd = -1;
    }
    if (path == NULL) {
        return;   /* 只印到 stderr */
    }

    /* O_CREAT：檔案不存在就建立；0644：自己可讀寫、別人只能讀 */
    log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (log_fd < 0) {
        /* log 系統自己壞了，只能直接印到 stderr */
        fprintf(stderr, "log_init: 無法開啟 %s: %s\n", path, strerror(errno));
    }
}

/* 把 buf 寫進 fd。正常情況一次 write 就寫完；
 * 萬一只寫了一部分（極少見），把剩下的補寫完。寫失敗也沒有地方可以記錄，只能放棄。 */
static void write_line(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n <= 0) {
            return;
        }
        buf += n;
        len -= (size_t)n;
    }
}

/*
 * log_info 和 log_error 共用的部分。
 * level 是放在 [pid N] 後面的標記：info 是空字串，error 是 " ERROR"。
 * ap 是 log_info / log_error 收到的「...」那串參數（va_list）。
 */
static void log_write(const char *level, const char *fmt, va_list ap)
{
    char line[LOG_LINE_MAX];

    /* 1. 取得現在時間。localtime_r 是 localtime 的安全版，多執行緒同時呼叫也不會互相蓋掉結果 */
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    /* 2. 先寫開頭：[時:分:秒][pid N] */
    int head = snprintf(line, sizeof(line), "[%02d:%02d:%02d][pid %d]%s ",
                        tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec,
                        (int)getpid(), level);
    if (head < 0) {
        return;
    }

    /* 3. 接在開頭後面寫訊息本體。vsnprintf 就是「吃 va_list 的 snprintf」 */
    int body = vsnprintf(line + head, sizeof(line) - (size_t)head, fmt, ap);
    if (body < 0) {
        return;
    }

    /* 4. 算出總長度。snprintf 回傳的是「本來想寫多少」，訊息太長時要以陣列大小為上限，
     *    並且留 1 格給結尾的 '\n'。 */
    size_t len = (size_t)head + (size_t)body;
    if (len > sizeof(line) - 2) {
        len = sizeof(line) - 2;
    }
    line[len] = '\n';
    len++;

    /* 5. 一整行用一次 write() 寫出：檔案一次、stderr 一次 */
    if (log_fd >= 0) {
        write_line(log_fd, line, len);
    }
    write_line(STDERR_FILENO, line, len);
}

/*
 * 可變參數（...）的固定寫法：
 *   va_list ap;          宣告一個「參數清單」
 *   va_start(ap, fmt);   從 fmt 後面那個參數開始
 *   ...把 ap 交給 vsnprintf 使用...
 *   va_end(ap);          用完收尾
 */
void log_info(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_write("", fmt, ap);
    va_end(ap);
}

void log_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_write(" ERROR", fmt, ap);
    va_end(ap);
}
