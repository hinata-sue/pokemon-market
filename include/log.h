/*
 * log.h —— 日誌系統
 *
 * 每行自動加上 [時:分:秒][pid N]，同時寫到 log 檔和 stderr。
 * 多個 worker 行程同時寫同一個 log 檔也不會在行中間交錯（實作見 lib/log.c）。
 *
 * 用法和 printf 一樣，結尾不用加 '\n'：
 *   log_info("worker %d 開始服務", id);
 *   log_error("accept 失敗: %s", strerror(errno));
 */
#ifndef LOG_H
#define LOG_H

/* path 為 NULL 時只印到 stderr。可以重複呼叫，會換成新的檔案。 */
void log_init(const char *path);

/* 後面的 __attribute__((format(printf, 1, 2))) 是 gcc 的功能：
 * 讓編譯器像檢查 printf 一樣，檢查 %d、%s 和後面的參數型別對不對得上，
 * 寫錯會出現警告，不會等到執行時才當掉。 */
void log_info(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   /* 多一個 ERROR 標記 */

#endif /* LOG_H */
