#include "common.h"
#include "protocol.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_PLAYERS 10000
#define INTERACTIVE_TIMEOUT 30
#define STRESS_TIMEOUT 15

static const char *host = "127.0.0.1";
static uint16_t port = DEFAULT_PORT;
static int player, threads, requests, race;
static int pokemon = 25;
static int interactive;
static int menu_fd = -1;
static int heartbeat_seconds = 10;

typedef struct {
    uint64_t sent, completed, success, rejected, stock_rejections;
    double latency_sum, latency_max, finish;
    double *samples;
} Metrics;

typedef struct {
    int player;
    Metrics metrics;
} Worker;

// 兩組等待者分開，避免單次就緒通知喚醒另一個 worker。
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static pthread_cond_t gate = PTHREAD_COND_INITIALIZER;
static int ready_count, failed_count, start_flag, abort_flag;
static int open_count, peak;

static double seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec / 1e9;
}

static void check_thread(int err)
{
    if (err) {
        log_error("pthread", err);
        exit(1);
    }
}

static int receive_packet(int fd, uint8_t *packet, int op);

// 心跳：悄悄送一個 LIST 讓 server 知道連線還活著，不印出結果也不算進統計。
// 失敗時 shutdown 連線，下一個指令送出前 peer_closed 就會發現並自動重連。
static void heartbeat(void)
{
    uint8_t packet[MAX_PACKET + 1];
    size_t len = encode_packet(packet, LIST, 0, "");
    if (send_all(menu_fd, packet, len, NULL) != (ssize_t)len ||
        receive_packet(menu_fd, packet, LIST) != SUCCESS)
        shutdown(menu_fd, SHUT_RDWR);
}

// 等使用者輸入時，每 heartbeat_seconds 秒沒有輸入就送一次心跳，
// 避免使用者想很久時被 server 的閒置逾時踢掉。
static void wait_for_input(void)
{
    struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};
    while (menu_fd >= 0 && poll(&input, 1, heartbeat_seconds * 1000) == 0)
        heartbeat();
}

static int read_number(const char *prompt, int min, int max, int *result)
{
    char line[128];
    for (;;) {
        printf("%s", prompt);
        fflush(stdout);
        wait_for_input();
        if (!fgets(line, sizeof(line), stdin))
            return 0;
        if (!strchr(line, '\n') && !feof(stdin)) {
            int ch;
            while ((ch = getchar()) != '\n' && ch != EOF) {
            }
        } else {
            errno = 0;
            char *end;
            long n = strtol(line, &end, 10);
            if (!errno && end != line && (*end == '\n' || !*end) && n >= min && n <= max) {
                *result = n;
                return 1;
            }
        }
        printf("Invalid input. Enter an integer from %d to %d.\n", min, max);
    }
}

static int receive_packet(int fd, uint8_t *packet, int op)
{
    ReceiveDeadline deadline = {.seconds = interactive ? INTERACTIVE_TIMEOUT : STRESS_TIMEOUT};
    if (recv_all(fd, packet, HEADER_SIZE, &deadline, NULL) <= 0)
        return -1;
    Header h = decode_header(packet);
    if (h.length > MAX_PAYLOAD) {
        errno = EMSGSIZE;
        return -1;
    }
    if (h.length && recv_all(fd, packet + HEADER_SIZE, h.length, &deadline, NULL) <= 0)
        return -1;
    if (!checksum_ok(packet, h)) {
        errno = EBADMSG;
        return -1;
    }
    xor_body(packet + HEADER_SIZE, h.length);
    // 成功回覆必須對應送出的指令，避免把其他回覆誤認為 LIST 暖身成功。
    if (h.status == SUCCESS && h.opcode != op) {
        errno = EPROTO;
        return -1;
    }
    packet[HEADER_SIZE + h.length] = '\0';
    return h.status;
}

static int exchange(int fd, int op, int id, int kind, int amount, Metrics *metrics)
{
    char body[128] = "";
    if (op == BUY || op == SELL)
        snprintf(body, sizeof(body), "player_id=%d pokemon_id=%d quantity=%d", id, kind, amount);
    else if (op == BALANCE || op == INVENTORY)
        snprintf(body, sizeof(body), "player_id=%d", id);

    uint8_t packet[MAX_PACKET + 1];
    size_t len = encode_packet(packet, op, 0, body);
    double before = seconds();
    errno = 0;
    if (send_all(fd, packet, len, NULL) != (ssize_t)len) {
        log_error("send", errno);
        return -1;
    }
    metrics->sent++;
    errno = 0;
    int status = receive_packet(fd, packet, op);
    if (status < 0) {
        if (errno)
            log_error("receive", errno);
        else
            log_message("ERROR", "Connection closed before response");
        return -1;
    }
    double ms = (seconds() - before) * 1000;
    if (metrics->samples)
        metrics->samples[metrics->completed] = ms;
    metrics->completed++;
    metrics->latency_sum += ms;
    if (ms > metrics->latency_max)
        metrics->latency_max = ms;
    if (status == SUCCESS)
        metrics->success++;
    else if (status >= INVALID_PLAYER && status <= INSUFFICIENT_INVENTORY)
        metrics->rejected++;
    if (status == INSUFFICIENT_STOCK)
        metrics->stock_rejections++;
    if (interactive)
        printf("%s\n%s\n", status_name(status), (char *)packet + HEADER_SIZE);
    if (status == SERVER_BUSY)
        return -1;
    return status;
}

static int peer_closed(int fd)
{
    // 只探測已到達的 EOF 或錯誤，不消耗待讀資料，也不改變 socket 模式。
    char byte;
    ssize_t n;
    do {
        n = recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    return n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK);
}

static int menu(void)
{
    int fd = connect_to_server(host, port, INTERACTIVE_TIMEOUT);
    if (fd < 0) {
        log_error("connect", errno);
        return 1;
    }
    // stdin 不做緩衝，poll 才能正確知道「還有沒有沒讀的輸入」。
    setvbuf(stdin, NULL, _IONBF, 0);
    menu_fd = fd;
    Metrics metrics = {0};
    int result = 0;
    for (;;) {
        puts("1 View Market   2 Check Balance   3 View Inventory\n"
             "4 Buy           5 Sell            6 Server Statistics   7 Exit");
        int op, kind = 0, amount = 0;
        if (!read_number("Choice: ", LIST, QUIT, &op))
            break;
        if (op == BUY || op == SELL) {
            if (!read_number("Pokemon ID: ", 1, INT_MAX, &kind) ||
                !read_number("Quantity: ", 1, 100, &amount))
                break;
        }
        // 只在送出前重連。若之後失去回覆，交易可能已成交，不可重送。
        if (peer_closed(fd)) {
            close(fd);
            fd = connect_to_server(host, port, INTERACTIVE_TIMEOUT);
            if (fd < 0) {
                log_error("reconnect", errno);
                return 1;
            }
            menu_fd = fd;
            log_message("INFO", "Reconnected before sending command");
        }
        if (exchange(fd, op, player, kind, amount, &metrics) < 0) {
            result = 1;
            break;
        }
        if (op == QUIT)
            break;
    }
    close(fd);
    return result;
}

static void *worker_main(void *arg)
{
    Worker *w = arg;
    Metrics local = w->metrics;
    Metrics warmup = {0};
    int fd = connect_to_server(host, port, STRESS_TIMEOUT);
    // TCP 交握完成時可能仍在 backlog，收到 LIST 回覆才算就緒。
    if (fd < 0) {
        log_error("connect", errno);
    } else if (exchange(fd, LIST, 0, 0, 0, &warmup) != SUCCESS) {
        close(fd);
        fd = -1;
    }
    check_thread(pthread_mutex_lock(&mutex));
    if (fd < 0) {
        failed_count++;
        check_thread(pthread_cond_signal(&changed));
        check_thread(pthread_mutex_unlock(&mutex));
        return NULL;
    }
    ready_count++;
    open_count++;
    if (open_count > peak)
        peak = open_count;
    check_thread(pthread_cond_signal(&changed));
    while (!start_flag && !abort_flag)
        check_thread(pthread_cond_wait(&gate, &mutex));
    int run = !abort_flag;
    check_thread(pthread_mutex_unlock(&mutex));

    const int ops[] = {LIST, BALANCE, BUY, SELL};
    const int ids[] = {1, 4, 7, 25, 133};
    int kind = race ? pokemon : ids[(w->player - 1) % 5];
    for (int k = 0; run && k < requests; k++) {
        int op = race ? BUY : ops[k % 4];
        if (exchange(fd, op, w->player, kind, 1, &local) < 0)
            break;
    }
    close(fd);
    check_thread(pthread_mutex_lock(&mutex));
    open_count--;
    check_thread(pthread_mutex_unlock(&mutex));
    local.finish = seconds();
    w->metrics = local;
    return NULL;
}

static double open_gate(int created, struct timespec deadline)
{
    check_thread(pthread_mutex_lock(&mutex));
    while (ready_count + failed_count < created) {
        int err = pthread_cond_timedwait(&changed, &mutex, &deadline);
        if (err == ETIMEDOUT) {
            abort_flag = 1;
            break;
        }
        check_thread(err);
    }
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    if (now.tv_sec > deadline.tv_sec ||
        (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec))
        abort_flag = 1;
    if (!abort_flag)
        start_flag = 1;
    double start = seconds();
    check_thread(pthread_cond_broadcast(&gate));
    check_thread(pthread_mutex_unlock(&mutex));
    if (abort_flag)
        log_message("ERROR", "Start gate timed out");
    return start;
}

static void merge(Metrics *sum, Metrics m)
{
    // 依 worker 順序將有效樣本向前緊縮，略過中途斷線留下的空位。
    if (m.completed && sum->samples + sum->completed != m.samples)
        memmove(sum->samples + sum->completed, m.samples, m.completed * sizeof(double));
    sum->sent += m.sent;
    sum->completed += m.completed;
    sum->success += m.success;
    sum->rejected += m.rejected;
    sum->stock_rejections += m.stock_rejections;
    sum->latency_sum += m.latency_sum;
    if (m.latency_max > sum->latency_max)
        sum->latency_max = m.latency_max;
    if (m.finish > sum->finish)
        sum->finish = m.finish;
}

static int compare_latency(const void *a, const void *b)
{
    double x = *(const double *)a;
    double y = *(const double *)b;
    return (x > y) - (x < y);
}

static double percentile(Metrics m, unsigned percent)
{
    // 取排序後第 ceil(N * percent / 100) 筆。
    return m.completed ? m.samples[(m.completed * percent - 1) / 100] : 0;
}

static int report(Metrics m, int created, double start, double begin)
{
    uint64_t planned = (uint64_t)threads * requests;
    uint64_t failed = m.sent - m.success - m.rejected;
    double span = m.finish - start;
    qsort(m.samples, m.completed, sizeof(double), compare_latency);
    printf("Target Connections: %d\n", threads);
    printf("Threads Created: %d\n", created);
    printf("Connections Established: %d\n", ready_count);
    printf("Peak Concurrent Connections (client): %d\n", peak);
    printf("Planned Requests: %" PRIu64 "\n", planned);
    printf("Sent Requests: %" PRIu64 "\n", m.sent);
    printf("Unsent Requests: %" PRIu64 "\n", planned - m.sent);
    printf("Completed Requests: %" PRIu64 "\n", m.completed);
    printf("Successful Operations: %" PRIu64 "\n", m.success);
    printf("Rejected Operations: %" PRIu64 "\n", m.rejected);
    printf("INSUFFICIENT_STOCK: %" PRIu64 "\n", m.stock_rejections);
    printf("Failed Requests: %" PRIu64 "\n", failed);
    printf("Success Rate: %.4f %%\n", 100.0 * m.success / planned);
    printf("Average Latency: %.6f ms\n", m.completed ? m.latency_sum / m.completed : 0);
    printf("P95 Latency: %.6f ms\n", percentile(m, 95));
    printf("P99 Latency: %.6f ms\n", percentile(m, 99));
    printf("Max Latency: %.6f ms\n", m.latency_max);
    printf("Throughput: %.3f req/s\n", span > 0 ? m.completed / span : 0);
    printf("Total Execution Time: %.6f s\n", seconds() - begin);
    return abort_flag || failed || m.completed != planned;
}

static int stress(double begin)
{
    raise_fd_limit();
    uint64_t planned = (uint64_t)threads * requests;
    if (planned > SIZE_MAX / sizeof(double)) {
        log_error("latency samples", EOVERFLOW);
        return 1;
    }
    Worker *workers = calloc(threads, sizeof(*workers));
    pthread_t *tids = calloc(threads, sizeof(*tids));
    double *samples = calloc(planned, sizeof(double));
    if (!workers || !tids || !samples) {
        log_error("calloc", errno);
        free(workers);
        free(tids);
        free(samples);
        return 1;
    }
    pthread_attr_t attr;
    check_thread(pthread_attr_init(&attr));
    check_thread(pthread_attr_setstacksize(&attr, 256 * 1024));
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 20;
    int created = 0;
    for (int i = 0; i < threads; i++) {
        workers[i].player = i + 1;
        workers[i].metrics.samples = samples + (size_t)i * requests;
        int err = pthread_create(&tids[i], &attr, worker_main, &workers[i]);
        if (err) {
            log_error("pthread_create", err);
            break;
        }
        created++;
    }
    check_thread(pthread_attr_destroy(&attr));
    double start = open_gate(created, deadline);
    Metrics sum = {.samples = samples};
    for (int i = 0; i < created; i++) {
        check_thread(pthread_join(tids[i], NULL));
        merge(&sum, workers[i].metrics);
    }
    free(tids);
    free(workers);
    int result = report(sum, created, start, begin);
    free(samples);
    return result;
}

static int options(int argc, char **argv)
{
    if (argc < 2)
        return 0;
    interactive = !strcmp(argv[1], "--interactive");
    if (!interactive && strcmp(argv[1], "--stress"))
        return 0;
    for (int i = 2; i < argc; i += 2) {
        if (i + 1 == argc)
            return 0;
        const char *key = argv[i];
        const char *value = argv[i + 1];
        if (!strcmp(key, "--host")) {
            host = value;
            continue;
        }
        if (!interactive && !strcmp(key, "--workload")) {
            race = !strcmp(value, "race");
            if (!race && strcmp(value, "mixed"))
                return 0;
            continue;
        }
        char *end;
        errno = 0;
        long n = strtol(value, &end, 10);
        if (errno || *end || n < 1 || n > INT_MAX)
            return 0;
        if (!strcmp(key, "--port") && n <= 65535)
            port = n;
        else if (interactive && !strcmp(key, "--player") && n <= MAX_PLAYERS)
            player = n;
        else if (interactive && !strcmp(key, "--heartbeat") && n <= 3600)
            heartbeat_seconds = n;
        else if (!interactive && !strcmp(key, "--threads") && n <= MAX_PLAYERS)
            threads = n;
        else if (!interactive && !strcmp(key, "--requests"))
            requests = n;
        else if (!interactive && !strcmp(key, "--pokemon"))
            pokemon = n;
        else
            return 0;
    }
    if (race)
        requests = 1;
    return interactive ? player > 0 : threads > 0 && requests > 0;
}

int main(int argc, char **argv)
{
    double begin = seconds();
    if (!options(argc, argv)) {
        fprintf(stderr, "Usage: client --interactive --player ID [--heartbeat SEC] [--host IPv4] [--port P]\n"
                "       client --stress --threads N --requests M [--workload mixed|race] "
                "[--pokemon ID] [--host IPv4] [--port P]\n");
        return 1;
    }
    return interactive ? menu() : stress(begin);
}
