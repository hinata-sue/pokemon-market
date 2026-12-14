/*
 * test_log.c —— 測試多個行程同時寫同一個 log 檔，每一行都完整
 *
 * 父行程先寫 1 行，再 fork 3 個子行程各寫 5 行，最後檢查檔案剛好 16 行、每行都完整。
 */
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "log.h"

#define CHILDREN        3
#define LINES_PER_CHILD 5

static int failures = 0;

static void check(int ok, const char *what)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        failures++;
    }
}

int main(void)
{
    char path[64];
    snprintf(path, sizeof(path), "/tmp/test_log_%d.log", (int)getpid());
    unlink(path);   /* 先刪掉舊檔，避免上次的結果混進來 */

    log_init(path);
    log_info("parent line 0 END");

    /* fork 出 3 個子行程，同時寫同一個檔案 */
    for (int c = 0; c < CHILDREN; c++) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return 1;
        }
        if (pid == 0) {
            /* 子行程：寫 5 行就結束。用 _exit 是為了不要重複執行父行程的收尾動作 */
            for (int i = 0; i < LINES_PER_CHILD; i++) {
                log_info("child %d line %d END", c, i);
            }
            log_error("child %d 測試 ERROR 標記 END", c);
            _exit(0);
        }
    }

    /* 父行程：等 3 個子行程都結束 */
    for (int c = 0; c < CHILDREN; c++) {
        wait(NULL);
    }
    log_init(NULL);   /* 關閉 log 檔 */

    /* 讀回檔案，逐行檢查 */
    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        perror("fopen");
        return 1;
    }

    char line[1100];
    int total = 0;
    int complete = 0;
    int errors = 0;
    while (fgets(line, sizeof(line), fp) != NULL) {
        total++;
        /* 一行完整的條件：以 [ 開頭、有 [pid、以 "END\n" 結尾 */
        size_t len = strlen(line);
        if (line[0] == '[' && strstr(line, "[pid ") != NULL &&
            len >= 4 && strcmp(line + len - 4, "END\n") == 0) {
            complete++;
        }
        if (strstr(line, "] ERROR ") != NULL) {
            errors++;
        }
    }
    fclose(fp);

    int expected = 1 + CHILDREN * (LINES_PER_CHILD + 1);   /* 父 1 行 + 每個子行程 5 行 info + 1 行 error */
    printf("檔案 %s 共 %d 行，完整的有 %d 行，ERROR 行 %d 行\n", path, total, complete, errors);
    check(total == expected, "總行數正確（1 + 3 × 6 = 19）");
    check(complete == expected, "每一行都完整，沒有交錯");
    check(errors == CHILDREN, "log_error 的行有 ERROR 標記");

    unlink(path);

    if (failures == 0) {
        printf("test_log：全部通過\n");
        return 0;
    }
    printf("test_log：%d 項失敗\n", failures);
    return 1;
}
