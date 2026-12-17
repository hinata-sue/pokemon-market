#include "common.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

void log_message(const char *level, const char *format, ...)
{
    int saved = errno;
    time_t now = time(NULL);
    struct tm local;
    char stamp[32] = "unknown-time", text[512];
    if (localtime_r(&now, &local))
        strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%S%z", &local);
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    fprintf(stderr, "%s pid=%ld %s %s\n", stamp, (long)getpid(), level, text);
    errno = saved;
}

void log_error(const char *operation, int error)
{
    log_message("ERROR", "%s: errno=%d (%s)", operation, error, strerror(error));
}

void raise_fd_limit(void)
{
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) < 0) {
        log_error("getrlimit", errno);
        return;
    }
    if (limit.rlim_cur < limit.rlim_max) {
        limit.rlim_cur = limit.rlim_max;
        if (setrlimit(RLIMIT_NOFILE, &limit) < 0) {
            log_error("setrlimit", errno);
            return;
        }
    }
    log_message("INFO", "RLIMIT_NOFILE soft=%llu", (unsigned long long)limit.rlim_cur);
}

int set_socket_timeout(int fd, int seconds)
{
    struct timeval tv = {.tv_sec = seconds};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0)
        return -1;
    return setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int close_on_error(int fd)
{
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

int connect_to_server(const char *host, uint16_t port, int timeout)
{
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(port)};
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        errno = EINVAL;
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    // Linux 的傳送逾時也限制阻塞式 connect。
    if (set_socket_timeout(fd, timeout) < 0 ||
        connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
        return close_on_error(fd);
    return fd;
}

int create_listen_socket(uint16_t *port)
{
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(*port)};
    socklen_t size = sizeof(addr);
    int enabled = 1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) < 0 ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(fd, SOMAXCONN) < 0 ||
        getsockname(fd, (struct sockaddr *)&addr, &size) < 0)
        return close_on_error(fd);
    *port = ntohs(addr.sin_port);
    return fd;
}

// EINTR 後重試。已執行請求的回覆傳入 NULL，避免停止旗標中斷傳送。
ssize_t send_all(int fd, const void *buffer, size_t length, const volatile sig_atomic_t *stop)
{
    const uint8_t *bytes = buffer;
    size_t sent = 0;
    while (sent < length) {
        if (stop && *stop) {
            errno = EINTR;
            return -1;
        }
        ssize_t n = send(fd, bytes + sent, length - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n;
        sent += n;
    }
    return sent;
}

static int64_t monotonic_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return -1;
    // 先擴成 64 位元，避免在 32 位元 time_t 上加長逾時造成溢位。
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static int receive_timeout(int fd, const ReceiveDeadline *deadline)
{
    // 新封包先還原閒置逾時。收到首批資料後只准等待剩餘時間。
    struct timeval tv = {.tv_sec = deadline->seconds};
    if (deadline->end_ns) {
        int64_t now = monotonic_ns();
        if (now < 0)
            return -1;
        int64_t ns = deadline->end_ns - now;
        if (ns <= 0) {
            errno = EAGAIN;
            return -1;
        }
        // 向上取整，避免零值使 SO_RCVTIMEO 失效。
        int64_t us = (ns + 999) / 1000;
        tv.tv_sec = us / 1000000;
        tv.tv_usec = us % 1000000;
    }
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

ssize_t recv_all(int fd, void *buffer, size_t length, ReceiveDeadline *deadline,
                 const volatile sig_atomic_t *stop)
{
    uint8_t *bytes = buffer;
    size_t received = 0;
    while (received < length) {
        if (receive_timeout(fd, deadline) < 0)
            return -1;
        if (stop && *stop) {
            errno = EINTR;
            return -1;
        }
        ssize_t n = recv(fd, bytes + received, length - received, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n;
        int64_t now = monotonic_ns();
        if (now < 0)
            return -1;
        if (!deadline->end_ns) {
            deadline->end_ns = now + (int64_t)deadline->seconds * 1000000000;
        } else if (now >= deadline->end_ns) {
            errno = EAGAIN;
            return -1;
        }
        received += n;
    }
    return received;
}

// mmap 成功後可關閉 fd。映射會保留到 munmap 或行程結束。
void *shm_create(const char *name, size_t size)
{
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return MAP_FAILED;
    void *address = MAP_FAILED;
    if (ftruncate(fd, size) == 0)
        address = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int saved = errno;
    close(fd);
    if (address == MAP_FAILED)
        shm_unlink(name);
    errno = saved;
    return address;
}

void *shm_open_existing(const char *name, size_t size)
{
    int fd = shm_open(name, O_RDWR, 0);
    if (fd < 0)
        return MAP_FAILED;
    struct stat info;
    void *address = MAP_FAILED;
    if (fstat(fd, &info) == 0) {
        if (info.st_size >= (off_t)size)
            address = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        else
            errno = EINVAL;
    }
    close_on_error(fd);
    return address;
}

int shm_destroy(const char *name, void *address, size_t size)
{
    int result = munmap(address, size);
    if (shm_unlink(name) < 0)
        return -1;
    return result;
}
