/*
 * test_net.c —— 測試 socket 包裝函式
 *
 * 1. 子行程一次送 100000 bytes，父行程用 net_recv_all 收完並逐 byte 比對。
 * 2. 對方關閉連線時，net_recv_all 回傳 0。
 * 3. 設 1 秒逾時、對方不送資料，net_recv_all 大約 1 秒後回傳 -1。
 * 4. 連到沒有人在聽的 port，net_connect 回傳 -1。
 * 另外印出「一次 send、好幾次 recv」的實驗結果，說明為什麼需要 net_recv_all。
 */
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "net.h"

#define BIG_SIZE 100000

static int failures = 0;

static void check(int ok, const char *what)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        failures++;
    }
}

/* 傳 port 0 給 net_listen 會讓系統挑一個空的 port，用 getsockname 問出是哪一個 */
static uint16_t get_port(int listen_fd)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    if (getsockname(listen_fd, (struct sockaddr *)&addr, &len) < 0) {
        perror("getsockname");
        exit(1);
    }
    return ntohs(addr.sin_port);
}

/* 現在時間（秒，含小數），用來量逾時花了多久 */
static double now_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* 測試 1、2：大量資料收送，以及對方關閉 */
static void test_big_transfer(void)
{
    int lfd = net_listen(0, 8);
    check(lfd >= 0, "net_listen 成功");
    if (lfd < 0) {
        return;
    }
    uint16_t port = get_port(lfd);

    pid_t pid = fork();
    if (pid == 0) {
        /* 子行程：連線 → 一次送 100000 bytes → 關閉 */
        static unsigned char data[BIG_SIZE];
        for (int i = 0; i < BIG_SIZE; i++) {
            data[i] = (unsigned char)(i % 251);
        }
        int fd = net_connect("127.0.0.1", port);
        if (fd < 0) {
            _exit(1);
        }
        ssize_t n = net_send_all(fd, data, BIG_SIZE);
        close(fd);
        _exit(n == BIG_SIZE ? 0 : 1);
    }

    int cfd = accept(lfd, NULL, NULL);
    check(cfd >= 0, "accept 成功");
    if (cfd < 0) {
        close(lfd);
        waitpid(pid, NULL, 0);
        return;
    }

    static unsigned char got[BIG_SIZE];
    ssize_t n = net_recv_all(cfd, got, BIG_SIZE);
    check(n == BIG_SIZE, "net_recv_all 收滿 100000 bytes");

    int same = 1;
    for (int i = 0; i < BIG_SIZE; i++) {
        if (got[i] != (unsigned char)(i % 251)) {
            same = 0;
            break;
        }
    }
    check(same, "100000 bytes 逐 byte 比對都正確");

    /* 子行程已經 close，再收就應該回傳 0 */
    unsigned char one;
    n = net_recv_all(cfd, &one, 1);
    check(n == 0, "對方關閉後 net_recv_all 回傳 0");

    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "子行程用 net_send_all 送完 100000 bytes");

    close(cfd);
    close(lfd);
}

/* 實驗：子行程一次送 200000 bytes，父行程只用單純的 recv，看要收幾次 */
static void demo_partial_recv(void)
{
    int lfd = net_listen(0, 8);
    if (lfd < 0) {
        return;
    }
    uint16_t port = get_port(lfd);

    pid_t pid = fork();
    if (pid == 0) {
        static unsigned char data[200000];
        memset(data, 'A', sizeof(data));
        int fd = net_connect("127.0.0.1", port);
        if (fd < 0) {
            _exit(1);
        }
        net_send_all(fd, data, sizeof(data));
        close(fd);
        _exit(0);
    }

    int cfd = accept(lfd, NULL, NULL);
    if (cfd >= 0) {
        static unsigned char buf[200000];
        size_t total = 0;
        int times = 0;
        printf("--- 實驗：對方一次 send 200000 bytes，單純用 recv 收 ---\n");
        while (total < sizeof(buf)) {
            ssize_t n = recv(cfd, buf + total, sizeof(buf) - total, 0);
            if (n <= 0) {
                break;
            }
            times++;
            total += (size_t)n;
            printf("  第 %d 次 recv 收到 %zd bytes（累計 %zu）\n", times, n, total);
        }
        printf("  共 recv %d 次才收完 → 這就是需要 net_recv_all 用迴圈收到滿的原因\n", times);
        close(cfd);
    }
    waitpid(pid, NULL, 0);
    close(lfd);
}

/* 測試 3：逾時 */
static void test_timeout(void)
{
    int lfd = net_listen(0, 8);
    if (lfd < 0) {
        check(0, "net_listen 成功（逾時測試）");
        return;
    }
    uint16_t port = get_port(lfd);

    pid_t pid = fork();
    if (pid == 0) {
        /* 子行程：連上之後什麼都不送，睡 5 秒 */
        int fd = net_connect("127.0.0.1", port);
        sleep(5);
        if (fd >= 0) {
            close(fd);
        }
        _exit(0);
    }

    int cfd = accept(lfd, NULL, NULL);
    if (cfd >= 0) {
        check(net_set_timeout(cfd, 1) == 0, "net_set_timeout(1 秒) 成功");

        unsigned char buf[16];
        double start = now_seconds();
        ssize_t n = net_recv_all(cfd, buf, sizeof(buf));
        int saved_errno = errno;
        double elapsed = now_seconds() - start;

        printf("  等了 %.2f 秒，net_recv_all 回傳 %zd\n", elapsed, n);
        check(n == -1, "對方不送資料時 net_recv_all 回傳 -1");
        check(saved_errno == EAGAIN || saved_errno == EWOULDBLOCK, "errno 是 EAGAIN／EWOULDBLOCK（逾時）");
        check(elapsed > 0.8 && elapsed < 2.0, "大約 1 秒後逾時");
        close(cfd);
    } else {
        check(0, "accept 成功（逾時測試）");
    }

    kill(pid, SIGTERM);   /* 不用等子行程睡滿 5 秒 */
    waitpid(pid, NULL, 0);
    close(lfd);
}

/* 測試 4：連線失敗 */
static void test_connect_fail(void)
{
    /* 先開一個 port 再關掉，這個 port 就確定沒有人在聽 */
    int lfd = net_listen(0, 8);
    if (lfd < 0) {
        check(0, "net_listen 成功（連線失敗測試）");
        return;
    }
    uint16_t port = get_port(lfd);
    close(lfd);

    printf("（下面這行 ERROR 是故意的）\n");
    int fd = net_connect("127.0.0.1", port);
    check(fd == -1, "連到沒人在聽的 port，net_connect 回傳 -1");
    if (fd >= 0) {
        close(fd);
    }
}

int main(void)
{
    test_big_transfer();
    demo_partial_recv();
    test_timeout();
    test_connect_fail();

    if (failures == 0) {
        printf("test_net：全部通過\n");
        return 0;
    }
    printf("test_net：%d 項失敗\n", failures);
    return 1;
}
