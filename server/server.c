#include "common.h"
#include "protocol.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_PLAYERS 10000
#define KINDS 5

static const int ids[KINDS] = {1, 4, 7, 25, 133};
static const int prices[KINDS] = {300, 500, 400, 600, 800};
static const char *names[KINDS] = {"Bulbasaur", "Charmander", "Squirtle", "Pikachu", "Eevee"};

typedef struct {
    int64_t balance;
    int inventory[KINDS];
} Player;

typedef struct {
    uint64_t total_requests, successful_trades, rejected_trades;
    int active_connections, peak_connections;
    uint64_t total_connections;
} Counters;

typedef struct {
    atomic_int valid;
    int player_index, kind, stock;
    Player player;
    uint64_t successful_trades;
} Undo;

typedef struct {
    pthread_mutex_t mutex;
    Undo undo;
    Player players[MAX_PLAYERS];
    int stock[KINDS];
    Counters counters;
} Shared;

typedef struct {
    int player, pokemon, quantity;
} Request;

typedef struct {
    Player player;
    int stock[KINDS];
    Counters counters;
    int64_t total_balance, held[KINDS];
} Snapshot;

static Shared *state;
static volatile sig_atomic_t stopping;
static volatile sig_atomic_t child_changed;
static pid_t *children;
static int child_count;
static int max_clients = 2000;
static int idle_timeout = 30;
static int initial_stock = 100;
static uint16_t port = DEFAULT_PORT;
static const char *save_path;

#define SAVE_MAGIC "PKSAVE1"

// 存檔內容：檔頭＋所有玩家＋5 種庫存。計數器與連線數不存，重啟後重新計算。
typedef struct {
    char magic[8];
    Player players[MAX_PLAYERS];
    int stock[KINDS];
} SaveFile;

static SaveFile save_data;

// 有存檔就讀回來；沒有存檔就用初始資料。檔案壞掉時拒絕啟動，避免關機時蓋掉舊檔。
static int load_state(void)
{
    FILE *file = save_path ? fopen(save_path, "rb") : NULL;
    if (!file)
        return save_path && errno != ENOENT ? -1 : 0;
    int ok = fread(&save_data, sizeof(save_data), 1, file) == 1 && fgetc(file) == EOF &&
             memcmp(save_data.magic, SAVE_MAGIC, sizeof(save_data.magic)) == 0;
    fclose(file);
    if (!ok) {
        errno = EINVAL;
        return -1;
    }
    memcpy(state->players, save_data.players, sizeof(save_data.players));
    memcpy(state->stock, save_data.stock, sizeof(save_data.stock));
    log_message("INFO", "Loaded %s", save_path);
    return 0;
}

// 先寫到 .tmp 並 fsync，最後 rename 成正式檔名。rename 是原子操作，
// 寫到一半當機時舊的存檔仍然完好。呼叫者須持有鎖。
static int save_state(void)
{
    char temp[4096];
    snprintf(temp, sizeof(temp), "%s.tmp", save_path);
    memcpy(save_data.magic, SAVE_MAGIC, sizeof(save_data.magic));
    memcpy(save_data.players, state->players, sizeof(save_data.players));
    memcpy(save_data.stock, state->stock, sizeof(save_data.stock));
    FILE *file = fopen(temp, "wb");
    if (!file)
        return -1;
    int ok = fwrite(&save_data, sizeof(save_data), 1, file) == 1;
    ok = fflush(file) == 0 && ok;
    ok = fsync(fileno(file)) == 0 && ok;
    ok = fclose(file) == 0 && ok;
    if (!ok || rename(temp, save_path) < 0) {
        int saved = errno;
        unlink(temp);
        errno = saved;
        return -1;
    }
    return 0;
}

#ifdef TEST_OWNER_DEATH
// 僅供測試版在新連線的第一筆請求持鎖時暫停，讓測試端精準送出 SIGKILL。
static int first_request = 1;
#endif

static int initialize(void)
{
    // 新建的共享記憶體由系統清零，所有 child 繼承同一份映射。
    atomic_init(&state->undo.valid, 0);
    if (!atomic_is_lock_free(&state->undo.valid))
        return ENOTSUP;
    for (int i = 0; i < MAX_PLAYERS; i++)
        state->players[i].balance = 10000;
    for (int i = 0; i < KINDS; i++)
        state->stock[i] = initial_stock;

    pthread_mutexattr_t attr;
    int err = pthread_mutexattr_init(&attr);
    if (err != 0)
        return err;
    err = pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    if (!err)
        err = pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
    if (!err)
        err = pthread_mutex_init(&state->mutex, &attr);
    pthread_mutexattr_destroy(&attr);
    return err;
}

static void lock_state(void)
{
    const char *operation = "pthread_mutex_lock";
    int err = pthread_mutex_lock(&state->mutex);
    if (err == EOWNERDEAD) {
        Undo *u = &state->undo;
        if (atomic_load_explicit(&u->valid, memory_order_acquire)) {
            // 復原途中若再次被終止，下一位持鎖者仍可重做相同的還原。
            state->players[u->player_index] = u->player;
            state->stock[u->kind] = u->stock;
            state->counters.successful_trades = u->successful_trades;
            atomic_store_explicit(&u->valid, 0, memory_order_release);
        }
        operation = "pthread_mutex_consistent";
        err = pthread_mutex_consistent(&state->mutex);
    }
    if (err) {
        log_error(operation, err);
        _exit(1);
    }
}

static void unlock_state(void)
{
    int err = pthread_mutex_unlock(&state->mutex);
    if (err) {
        log_error("pthread_mutex_unlock", err);
        _exit(1);
    }
}

static int parse_request(Header h, const char *body, Request *r)
{
    if (h.status != 0 || memchr(body, '\0', h.length))
        return INVALID_REQUEST;
    if (h.opcode == LIST || h.opcode == STATS || h.opcode == QUIT)
        return h.length == 0 ? SUCCESS : INVALID_REQUEST;
    if (h.opcode < BALANCE || h.opcode > SELL)
        return INVALID_REQUEST;
    int trade = h.opcode == BUY || h.opcode == SELL;
    if (parse_field(&body, "player_id", !trade, &r->player) != 0)
        return INVALID_REQUEST;
    if (!trade)
        return SUCCESS;
    if (parse_field(&body, "pokemon_id", 0, &r->pokemon) != 0)
        return INVALID_REQUEST;
    int result = parse_field(&body, "quantity", 1, &r->quantity);
    if (result == -2)
        return INVALID_QUANTITY;
    return result == 0 ? SUCCESS : INVALID_REQUEST;
}

// 呼叫端已鎖住整份狀態，任何檢查失敗都在第一次寫入前返回。
static int trade_locked(int op, Request r, Player *player)
{
    int i = 0;
    while (i < KINDS && ids[i] != r.pokemon)
        i++;
    if (i == KINDS)
        return INVALID_POKEMON;
    int q = r.quantity;
    if (q < 1 || q > 100)
        return INVALID_QUANTITY;
    if (q > INT64_MAX / prices[i])
        return INTERNAL_ERROR;
    int64_t amount = (int64_t)q * prices[i];
    if (op == BUY) {
        if (player->balance < amount)
            return INSUFFICIENT_BALANCE;
        if (state->stock[i] < q)
            return INSUFFICIENT_STOCK;
        if (player->inventory[i] > INT_MAX - q)
            return INTERNAL_ERROR;
    } else {
        if (player->inventory[i] < q)
            return INSUFFICIENT_INVENTORY;
        if (player->balance > INT64_MAX - amount || state->stock[i] > INT_MAX - q)
            return INTERNAL_ERROR;
        amount = -amount;
        q = -q;
    }

    // 單一 mutex 保證同時最多一筆交易。先發布完整備份，再允許修改資產。
    Undo *u = &state->undo;
    u->player_index = r.player - 1;
    u->kind = i;
    u->player = *player;
    u->stock = state->stock[i];
    u->successful_trades = state->counters.successful_trades;
    atomic_store_explicit(&u->valid, 1, memory_order_release);
    atomic_thread_fence(memory_order_seq_cst);
    player->balance -= amount;
#ifdef TEST_OWNER_DEATH
    if (first_request && op == BUY)
        raise(SIGSTOP);
#endif
    player->inventory[i] += q;
    state->stock[i] -= q;
    state->counters.successful_trades++;
#ifdef TEST_OWNER_DEATH
    if (first_request && op == SELL)
        raise(SIGSTOP);
#endif
    atomic_store_explicit(&u->valid, 0, memory_order_release);
    return SUCCESS;
}

static int process_request(int op, Request r, int status, Snapshot *s)
{
    lock_state();
    state->counters.total_requests++;
    if (status == SUCCESS) {
        if (op == STATS || op == LIST) {
            memcpy(s->stock, state->stock, sizeof(s->stock));
            if (op == STATS) {
                // 統計與庫存在同一次上鎖期間讀取，避免跨交易的快照。
                s->counters = state->counters;
#ifdef TEST_OWNER_DEATH
                if (first_request)
                    raise(SIGSTOP);
#endif
                for (int i = 0; i < MAX_PLAYERS; i++) {
                    s->total_balance += state->players[i].balance;
                    for (int j = 0; j < KINDS; j++)
                        s->held[j] += state->players[i].inventory[j];
                }
            }
        } else if (op != QUIT) {
            if (r.player < 1 || r.player > MAX_PLAYERS) {
                status = INVALID_PLAYER;
            } else {
                Player *p = &state->players[r.player - 1];
                if (op == BUY || op == SELL)
                    status = trade_locked(op, r, p);
                s->player = *p;
            }
        }
    }
    if ((op == BUY || op == SELL) && status >= INVALID_PLAYER &&
        status <= INSUFFICIENT_INVENTORY)
        state->counters.rejected_trades++;
    unlock_state();
    return status;
}

static void format_body(char *body, int op, Request r, const Snapshot *s)
{
    const int *v = s->player.inventory;
    Counters c = s->counters;
    int used = 0;
    // 五個固定品種的輸出即使每個數字佔 20 個字元，也遠小於 4096。
    switch (op) {
    case LIST:
        for (int i = 0; i < KINDS; i++)
            used += snprintf(body + used, MAX_PAYLOAD + 1 - used,
                             "id=%d name=%s price=%d stock=%d\n",
                             ids[i], names[i], prices[i], s->stock[i]);
        break;
    case BALANCE:
        snprintf(body, MAX_PAYLOAD + 1, "player_id=%d balance=%" PRId64,
                 r.player, s->player.balance);
        break;
    case INVENTORY:
        snprintf(body, MAX_PAYLOAD + 1, "player_id=%d p1=%d p4=%d p7=%d p25=%d p133=%d",
                 r.player, v[0], v[1], v[2], v[3], v[4]);
        break;
    case BUY:
    case SELL:
        snprintf(body, MAX_PAYLOAD + 1, "pokemon_id=%d quantity=%d balance=%" PRId64,
                 r.pokemon, r.quantity, s->player.balance);
        break;
    case STATS:
        used = snprintf(body, MAX_PAYLOAD + 1,
                        "total_requests=%" PRIu64 "\nsuccessful_trades=%" PRIu64
                        "\nrejected_trades=%" PRIu64 "\nactive_connections=%d\n"
                        "peak_connections=%d\ntotal_connections=%" PRIu64
                        "\ntotal_balance=%" PRId64 "\n",
                        c.total_requests, c.successful_trades, c.rejected_trades,
                        c.active_connections, c.peak_connections,
                        c.total_connections, s->total_balance);
        for (int i = 0; i < KINDS; i++)
            used += snprintf(body + used, MAX_PAYLOAD + 1 - used,
                             "stock_%d=%d\nheld_%d=%" PRId64 "\n",
                             ids[i], s->stock[i], ids[i], s->held[i]);
        break;
    case QUIT:
        body[0] = '\0';
        break;
    }
}

static int reply(int fd, int op, int status, const char *body)
{
    uint8_t packet[MAX_PACKET];
    char error[64];
    if (status != SUCCESS) {
        snprintf(error, sizeof(error), "error=%s", status_name(status));
        body = error;
    }
    size_t size = encode_packet(packet, op, status, body);
    // 已執行的請求仍要送完回覆，傳送時間受 SO_SNDTIMEO 與父行程限制。
    return size && send_all(fd, packet, size, NULL) == (ssize_t)size;
}

static void serve(int fd)
{
    if (set_socket_timeout(fd, idle_timeout) < 0) {
        log_error("socket timeout", errno);
        return;
    }
    uint8_t packet[MAX_PACKET + 1];
    while (!stopping) {
        ReceiveDeadline deadline = {.seconds = idle_timeout};
        if (recv_all(fd, packet, HEADER_SIZE, &deadline, &stopping) <= 0)
            break;
        Header h = decode_header(packet);
        if (h.length > MAX_PAYLOAD) {
            reply(fd, h.opcode, INVALID_REQUEST, "");
            break;
        }
        if (h.length && recv_all(fd, packet + HEADER_SIZE, h.length, &deadline, &stopping) <= 0)
            break;
        if (!checksum_ok(packet, h)) {
            reply(fd, h.opcode, INVALID_CHECKSUM, "");
            break;
        }
        // CRC 通過後才解密 Body，之後的解析都使用明文。
        xor_body(packet + HEADER_SIZE, h.length);
        packet[HEADER_SIZE + h.length] = '\0';
        Request r = {0};
        Snapshot s = {0};
        int status = parse_request(h, (char *)packet + HEADER_SIZE, &r);
        status = process_request(h.opcode, r, status, &s);
#ifdef TEST_OWNER_DEATH
        first_request = 0;
#endif
        char body[MAX_PAYLOAD + 1] = "";
        if (status == SUCCESS)
            format_body(body, h.opcode, r, &s);
        if (!reply(fd, h.opcode, status, body) || (h.opcode == QUIT && status == SUCCESS))
            break;
    }
}

static void handle_signal(int sig)
{
    if (sig == SIGCHLD)
        child_changed = 1;
    else
        stopping = 1;
}

static int install_signals(void)
{
    struct sigaction action = {0};
    sigemptyset(&action.sa_mask);
    action.sa_handler = handle_signal;
    if (sigaction(SIGINT, &action, NULL) < 0 ||
        sigaction(SIGTERM, &action, NULL) < 0 ||
        sigaction(SIGCHLD, &action, NULL) < 0)
        return -1;
    action.sa_handler = SIG_IGN;
    return sigaction(SIGPIPE, &action, NULL);
}

static void reap(void)
{
    child_changed = 0;
    while (child_count > 0) {
        int status;
        pid_t pid = waitpid(-1, &status, WNOHANG);
        if (pid < 0 && errno == EINTR)
            continue;
        if (pid <= 0)
            break;
        for (int i = 0; i < child_count; i++) {
            if (children[i] == pid) {
                children[i] = children[--child_count];
                break;
            }
        }
        lock_state();
        state->counters.active_connections--;
        unlock_state();
    }
}

static void start_child(int listener, int fd)
{
    if (child_count >= max_clients) {
        if (set_socket_timeout(fd, 1) == 0)
            reply(fd, 0, SERVER_BUSY, "");
        close(fd);
        return;
    }

    // 讓 child 的第一次快照一定能看到 parent 已登記本次連線。
    pid_t parent = getpid();
    lock_state();
    pid_t pid = fork();
    if (pid == 0) {
        // 鎖由 parent 持有並釋放，child 不可代為解鎖。
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0) {
            log_error("prctl(PR_SET_PDEATHSIG)", errno);
            _exit(1);
        }
        // parent 可能在 fork 與設定死亡通知之間就已退出。
        if (getppid() != parent)
            _exit(0);
        close(listener);
        serve(fd);
        close(fd);
        munmap(state, sizeof(*state));
        _exit(0);
    }
    int saved = errno;
    if (pid > 0) {
        children[child_count++] = pid;
        Counters *c = &state->counters;
        c->total_connections++;
        c->active_connections++;
        if (c->active_connections > c->peak_connections)
            c->peak_connections = c->active_connections;
    }
    unlock_state();
    close(fd);
    if (pid < 0)
        log_error("fork", saved);
}

static void stop_children(void)
{
    for (int i = 0; i < child_count; i++)
        if (kill(children[i], SIGTERM) < 0 && errno != ESRCH)
            log_error("SIGTERM", errno);
    struct timespec end, now;
    clock_gettime(CLOCK_MONOTONIC, &end);
    end.tv_sec += 5;
    struct timespec pause_time = {.tv_nsec = 10000000};
    while (child_count) {
        reap();
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (!child_count || now.tv_sec > end.tv_sec ||
            (now.tv_sec == end.tv_sec && now.tv_nsec >= end.tv_nsec))
            break;
        nanosleep(&pause_time, NULL);
    }
    for (int i = 0; i < child_count; i++)
        if (kill(children[i], SIGKILL) < 0 && errno != ESRCH)
            log_error("SIGKILL", errno);
    while (child_count) {
        pid_t pid = children[--child_count];
        while (waitpid(pid, NULL, 0) < 0) {
            if (errno != EINTR) {
                log_error("waitpid", errno);
                break;
            }
        }
    }
}

static int options(int argc, char **argv)
{
    for (int i = 1; i < argc; i += 2) {
        if (i + 1 == argc)
            return 0;
        if (!strcmp(argv[i], "--save")) {
            save_path = argv[i + 1];
            continue;
        }
        char *end;
        errno = 0;
        long n = strtol(argv[i + 1], &end, 10);
        if (errno || end == argv[i + 1] || *end || n < 0 || n > INT_MAX)
            return 0;
        if (!strcmp(argv[i], "--port") && n <= 65535)
            port = n;
        else if (!strcmp(argv[i], "--stock"))
            initial_stock = n;
        else if (!strcmp(argv[i], "--max-clients") && n > 0)
            max_clients = n;
        else if (!strcmp(argv[i], "--idle-timeout") && n > 0)
            idle_timeout = n;
        else
            return 0;
    }
    return 1;
}

static int retry_accept(int error)
{
    switch (error) {
    case EMFILE: case ENFILE: case ENOBUFS: case ENOMEM: case EPROTO:
    case ENETDOWN: case ENONET: case ENETUNREACH: case EHOSTDOWN:
    case EHOSTUNREACH: case ENOPROTOOPT: case EOPNOTSUPP:
        log_message("WARN", "accept: errno=%d (%s), retrying", error, strerror(error));
        nanosleep(&(struct timespec){.tv_nsec = 100000000}, NULL);
        return 1;
    default:
        return 0;
    }
}

static int run_server(void)
{
    if (install_signals() < 0) {
        log_error("sigaction", errno);
        return 1;
    }
    if (load_state() < 0) {
        log_error(save_path, errno);
        return 1;
    }
    int listener = create_listen_socket(&port);
    // 訊號若剛好在檢查旗標後、accept 前送達，最多再等一秒。
    if (listener < 0 || set_socket_timeout(listener, 1) < 0) {
        log_error("listen setup", errno);
        if (listener >= 0)
            close(listener);
        return 1;
    }
    printf("READY port=%u shm=/pokemon_trading_%ld\n", (unsigned)port, (long)getpid());
    fflush(stdout);
    int result = 0;
    while (!stopping) {
        if (child_changed)
            reap();
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ||
                errno == ECONNABORTED || retry_accept(errno))
                continue;
            log_error("accept", errno);
            result = 1;
            break;
        }
        reap();
        if (stopping)
            close(fd);
        else
            start_child(listener, fd);
    }
    close(listener);
    stopping = 1;
    stop_children();
    // 最後一個 child 也可能持鎖退出。先完成復原，再輸出關機時的總數。
    lock_state();
    uint64_t total = state->counters.total_requests;
    if (save_path && save_state() < 0) {
        log_error("save", errno);
        result = 1;
    } else if (save_path) {
        log_message("INFO", "Saved %s", save_path);
    }
    unlock_state();
    printf("Shutdown total_requests=%" PRIu64 "\n", total);
    return result;
}

int main(int argc, char **argv)
{
    if (!options(argc, argv)) {
        fprintf(stderr, "Usage: server [--port P] [--stock N] [--idle-timeout SEC] [--max-clients N] [--save FILE]\n");
        return 1;
    }
    children = calloc(max_clients, sizeof(*children));
    if (!children) {
        log_error("calloc", errno);
        return 1;
    }
    char name[64];
    snprintf(name, sizeof(name), "/pokemon_trading_%ld", (long)getpid());
    state = shm_create(name, sizeof(*state));
    if (state == MAP_FAILED) {
        log_error("shm_create", errno);
        free(children);
        return 1;
    }
    int result = 1;
    int error = initialize();
    if (error) {
        log_error("mutex setup", error);
    } else {
        result = run_server();
        error = pthread_mutex_destroy(&state->mutex);
        if (error) {
            log_error("pthread_mutex_destroy", error);
            result = 1;
        }
    }
    if (shm_destroy(name, state, sizeof(*state)) < 0) {
        log_error("shm_destroy", errno);
        result = 1;
    }
    free(children);
    if (!result)
        puts("Server shutdown complete");
    return result;
}
