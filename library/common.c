#include "common.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

void log_error(const char *operation, int error)
{
    fprintf(stderr, "%s: errno=%d (%s)\n", operation, error, strerror(error));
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
    fprintf(stderr, "RLIMIT_NOFILE soft=%llu\n", (unsigned long long)limit.rlim_cur);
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

// 正常訊號中斷時重試，關機時讓 child 離開。逾時保留 EAGAIN 給呼叫端。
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

ssize_t recv_all(int fd, void *buffer, size_t length, const volatile sig_atomic_t *stop)
{
    uint8_t *bytes = buffer;
    size_t received = 0;
    while (received < length) {
        if (stop && *stop) {
            errno = EINTR;
            return -1;
        }
        ssize_t n = recv(fd, bytes + received, length - received, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n;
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
