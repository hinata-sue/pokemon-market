#ifndef COMMON_H
#define COMMON_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

// 每個封包建立一次，header 與 body 共用同一個期限。
typedef struct {
    int seconds;
    int64_t end_ns;
} ReceiveDeadline;

int connect_to_server(const char *host, uint16_t port, int timeout);
int create_listen_socket(uint16_t *port);
int set_socket_timeout(int fd, int seconds);
ssize_t send_all(int fd, const void *buffer, size_t length, const volatile sig_atomic_t *stop);
ssize_t recv_all(int fd, void *buffer, size_t length, ReceiveDeadline *deadline,
                 const volatile sig_atomic_t *stop);
void *shm_create(const char *name, size_t size);
void *shm_open_existing(const char *name, size_t size);
int shm_destroy(const char *name, void *address, size_t size);
void log_message(const char *level, const char *format, ...);
void log_error(const char *operation, int error);
void raise_fd_limit(void);

#endif
