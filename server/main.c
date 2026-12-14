/*
 * main.c —— Server 的 Master 行程（B 負責）
 *
 * Master 做的事：
 *   1. 建立監聽 socket、建立共享記憶體並放入初始資料（或讀回存檔）
 *   2. fork 出 -w 個 worker（Preforking）
 *   3. 每 0.1 秒看一次「記分板」，調整 worker 池大小（動態 worker 池）：
 *        閒置的 worker 太少 → fork 補（最多 -m 個）
 *        閒置的 worker 太多 → 請多的下班（最少留 -w 個）
 *        worker 異常死亡    → 立刻補一個（worker 自動重生）
 *   4. 收到 Ctrl+C（SIGINT）：通知所有 worker 結束、等它們離開、存檔、刪除共享記憶體（優雅關閉）
 *
 * 用法：./bin/server [-p port] [-w 起始 worker 數] [-m 最大 worker 數] [-d 存檔路徑] [-r] [-l log 檔]
 */
#include "server.h"
#include "log.h"
#include "net.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TICK_MS           100   /* Master 每 0.1 秒看一次記分板 */
#define MIN_SPARE         2     /* 至少要有幾個閒置的 worker 等著接客 */
#define MAX_SPAWN_BATCH   32    /* 一次最多 fork 幾個 */
#define SHRINK_AFTER_TICKS 10   /* 閒置太多的狀態持續 1 秒才縮小，避免一下長大一下縮小 */
#define SHUTDOWN_WAIT_MS  5000  /* 優雅關閉時最多等 worker 5 秒 */

typedef struct {
    uint16_t    port;
    int         start_workers;   /* -w：起始數量，也是池子的最小數量 */
    int         max_workers;     /* -m：池子的上限 */
    const char *data_file;       /* -d：存檔路徑 */
    int         reset;           /* -r：不讀存檔，重新產生初始資料 */
    const char *log_file;        /* -l：log 另外寫一份到檔案 */
} options_t;

typedef struct {
    int total;      /* 活著的 worker（不含已請下班的） */
    int idle;       /* 閒置中（含剛 fork、還在啟動的） */
    int busy;       /* 正在服務連線 */
    int retiring;   /* 已請下班、還沒離開 */
} pool_count_t;

static volatile sig_atomic_t g_shutdown = 0;

static void on_shutdown(int sig)
{
    (void)sig;
    g_shutdown = 1;
}

static void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec  = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);   /* 被訊號打斷就提早醒來，剛好可以馬上檢查 g_shutdown */
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "用法：%s [-p port] [-w 起始 worker 數] [-m 最大 worker 數] [-d 存檔路徑] [-r] [-l log 檔]\n"
            "  -p  監聽的 port（預設 %d）\n"
            "  -w  一開始 fork 幾個 worker，也是池子的最小數量（預設 %d）\n"
            "  -m  worker 池的上限，1～%d（預設 %d）；-w 和 -m 一樣時就是固定大小的池子\n"
            "  -d  存檔路徑（預設 %s）\n"
            "  -r  不讀存檔，重新產生初始資料（srand(42)）\n"
            "  -l  log 除了印在終端機，也寫一份到這個檔案\n",
            prog, DEFAULT_PORT, DEFAULT_WORKERS, MAX_WORKERS, MAX_WORKERS, DEFAULT_DATA_FILE);
}

/* 把字串轉成整數並檢查範圍；格式錯誤回傳 -1 */
static long parse_long(const char *s, long min, long max)
{
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < min || v > max) {
        return -1;
    }
    return v;
}

static int parse_args(int argc, char **argv, options_t *opt)
{
    opt->port          = DEFAULT_PORT;
    opt->start_workers = DEFAULT_WORKERS;
    opt->max_workers   = MAX_WORKERS;
    opt->data_file     = DEFAULT_DATA_FILE;
    opt->reset         = 0;
    opt->log_file      = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int has_value = (i + 1 < argc);
        long v;
        if (strcmp(a, "-p") == 0 && has_value) {
            if ((v = parse_long(argv[++i], 1, 65535)) < 0) return -1;
            opt->port = (uint16_t)v;
        } else if (strcmp(a, "-w") == 0 && has_value) {
            if ((v = parse_long(argv[++i], 1, MAX_WORKERS)) < 0) return -1;
            opt->start_workers = (int)v;
        } else if (strcmp(a, "-m") == 0 && has_value) {
            if ((v = parse_long(argv[++i], 1, MAX_WORKERS)) < 0) return -1;
            opt->max_workers = (int)v;
        } else if (strcmp(a, "-d") == 0 && has_value) {
            opt->data_file = argv[++i];
        } else if (strcmp(a, "-l") == 0 && has_value) {
            opt->log_file = argv[++i];
        } else if (strcmp(a, "-r") == 0) {
            opt->reset = 1;
        } else {
            return -1;
        }
    }
    if (opt->max_workers < opt->start_workers) {
        fprintf(stderr, "-m（%d）不能小於 -w（%d）\n", opt->max_workers, opt->start_workers);
        return -1;
    }
    return 0;
}

/* ===================== worker 池 ===================== */

static pool_count_t count_pool(market_t *m)
{
    pool_count_t c = {0, 0, 0, 0};
    for (int s = 0; s < MAX_WORKERS; s++) {
        int state = atomic_load(&m->workers[s].state);
        if (state == SLOT_EMPTY) {
            continue;
        }
        if (atomic_load(&m->workers[s].retiring)) {
            c.retiring++;
            continue;
        }
        c.total++;
        if (state == SLOT_BUSY) {
            c.busy++;
        } else {
            c.idle++;   /* SLOT_IDLE 或 SLOT_STARTING（馬上就會變閒置） */
        }
    }
    return c;
}

/* fork 一個新的 worker，放進記分板的空位；成功回傳槽位編號，失敗 -1 */
static int spawn_worker(market_t *m, int listen_fd)
{
    int slot = -1;
    for (int s = 0; s < MAX_WORKERS; s++) {
        if (atomic_load(&m->workers[s].state) == SLOT_EMPTY) {
            slot = s;
            break;
        }
    }
    if (slot < 0) {
        return -1;   /* 記分板滿了 */
    }
    worker_slot_t *w = &m->workers[slot];
    atomic_store(&w->retiring, 0);
    atomic_store(&w->pid, 0);
    atomic_store(&w->state, SLOT_STARTING);

    /* fork 前先擋住這三個訊號：子行程一出生還在用 Master 的訊號處理函式，
     * 等它在 worker_main 裝好自己的之後才放行，中間來的訊號會先擱著不會遺失 */
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGUSR1);
    sigaddset(&block, SIGINT);
    sigprocmask(SIG_BLOCK, &block, &old);

    pid_t pid = fork();
    if (pid < 0) {
        log_error("fork 失敗: %s", strerror(errno));
        atomic_store(&w->state, SLOT_EMPTY);
        sigprocmask(SIG_SETMASK, &old, NULL);
        return -1;
    }
    if (pid == 0) {
        worker_main(m, slot, listen_fd);   /* 子行程：變成 worker，不會回來 */
    }
    atomic_store(&w->pid, (int)pid);
    sigprocmask(SIG_SETMASK, &old, NULL);
    return slot;
}

static int find_slot_by_pid(market_t *m, pid_t pid)
{
    for (int s = 0; s < MAX_WORKERS; s++) {
        if (atomic_load(&m->workers[s].state) != SLOT_EMPTY && atomic_load(&m->workers[s].pid) == pid) {
            return s;
        }
    }
    return -1;
}

/* 送訊號給某一格的 worker。一定要先確認 pid > 0：
 * kill(0, 訊號) 會送給「整個行程群組」，連 Master 自己都會收到。 */
static void signal_slot(market_t *m, int slot, int sig)
{
    pid_t pid = atomic_load(&m->workers[slot].pid);
    if (pid > 0) {
        kill(pid, sig);
    }
}

static void clear_slot(market_t *m, int slot)
{
    atomic_store(&m->workers[slot].pid, 0);
    atomic_store(&m->workers[slot].retiring, 0);
    atomic_store(&m->workers[slot].state, SLOT_EMPTY);
}

/* 收屍：結束的子行程要用 waitpid 回收，否則會變成殭屍行程。
 * 異常死亡（被訊號殺掉、或 exit 非 0）就立刻補一個新的 worker。 */
static void reap_children(market_t *m, int listen_fd)
{
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        int slot = find_slot_by_pid(m, pid);
        if (slot >= 0) {
            clear_slot(m, slot);
        }

        int crashed = 0;
        if (WIFSIGNALED(status)) {
            log_error("worker #%d（pid %d）被訊號 %d（%s）終止", slot, (int)pid,
                      WTERMSIG(status), strsignal(WTERMSIG(status)));
            crashed = 1;
        } else if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
            log_error("worker #%d（pid %d）異常結束，exit code %d", slot, (int)pid, WEXITSTATUS(status));
            crashed = 1;
        }
        if (crashed && !g_shutdown) {
            int s = spawn_worker(m, listen_fd);
            if (s >= 0) {
                log_info("worker 自動重生：補上 worker #%d（pid %d）",
                         s, atomic_load(&m->workers[s].pid));
            }
        }
    }
}

/* 依記分板調整池子大小（類似 Apache prefork 的作法） */
static void balance_pool(market_t *m, int listen_fd, const options_t *opt,
                         int *spawn_batch, int *too_idle_ticks)
{
    pool_count_t c = count_pool(m);
    int min_spare = (opt->start_workers < MIN_SPARE) ? opt->start_workers : MIN_SPARE;
    int max_spare = (opt->start_workers > MIN_SPARE * 2) ? opt->start_workers : MIN_SPARE * 2;

    /* 1. 要 fork 幾個 */
    int need = 0;
    if (c.total < opt->start_workers) {
        need = opt->start_workers - c.total;          /* 至少要維持 -w 個 */
    }
    if (c.idle < min_spare) {
        /* 閒置不夠：第一次補 1 個，如果下一次還是不夠就補 2、4、8…個（指數成長），
         * 100 條連線同時湧進來時，不到 1 秒池子就能長到 100 個 */
        if (need < *spawn_batch) {
            need = *spawn_batch;
        }
        *spawn_batch *= 2;
        if (*spawn_batch > MAX_SPAWN_BATCH) {
            *spawn_batch = MAX_SPAWN_BATCH;
        }
    } else {
        *spawn_batch = 1;
    }
    if (need > opt->max_workers - (c.total + c.retiring)) {
        need = opt->max_workers - (c.total + c.retiring);   /* 不能超過 -m */
    }

    if (need > 0) {
        int made = 0;
        for (int i = 0; i < need; i++) {
            if (spawn_worker(m, listen_fd) >= 0) {
                made++;
            }
        }
        if (made > 0) {
            log_info("worker 池擴充：新增 %d 個（目前 %d 個，忙碌 %d、閒置 %d）",
                     made, c.total + made, c.busy, c.idle + made);
        }
        *too_idle_ticks = 0;
        return;
    }

    /* 2. 閒置太多：持續 1 秒才縮小，一次請多出來的全部下班（但至少留 -w 個） */
    if (c.idle > max_spare && c.total > opt->start_workers) {
        (*too_idle_ticks)++;
    } else {
        *too_idle_ticks = 0;
    }
    if (*too_idle_ticks >= SHRINK_AFTER_TICKS) {
        int extra = c.idle - max_spare;
        if (extra > c.total - opt->start_workers) {
            extra = c.total - opt->start_workers;
        }
        int asked = 0;
        /* 從編號大的槽位開始請下班，編號小的 worker 會一直留著，比較好觀察 */
        for (int s = MAX_WORKERS - 1; s >= 0 && asked < extra; s--) {
            worker_slot_t *w = &m->workers[s];
            if (atomic_load(&w->state) == SLOT_IDLE && !atomic_load(&w->retiring)) {
                atomic_store(&w->retiring, 1);
                signal_slot(m, s, SIGUSR1);
                asked++;
            }
        }
        if (asked > 0) {
            log_info("worker 池縮小：閒置太多，請 %d 個 worker 下班（目前 %d 個）", asked, c.total - asked);
        }
        *too_idle_ticks = 0;
    }

    /* 3. 已經請下班但還沒走的（可能剛好錯過訊號、還卡在 accept），再提醒一次 */
    for (int s = 0; s < MAX_WORKERS; s++) {
        worker_slot_t *w = &m->workers[s];
        if (atomic_load(&w->state) == SLOT_IDLE && atomic_load(&w->retiring)) {
            signal_slot(m, s, SIGUSR1);
        }
    }
}

/* 優雅關閉：通知所有 worker 結束，等它們一個一個離開 */
static void stop_all_workers(market_t *m)
{
    int alive = 0;
    for (int s = 0; s < MAX_WORKERS; s++) {
        if (atomic_load(&m->workers[s].state) != SLOT_EMPTY) {
            alive++;
        }
    }
    log_info("通知 %d 個 worker 結束（SIGTERM）", alive);
    for (int s = 0; s < MAX_WORKERS; s++) {
        if (atomic_load(&m->workers[s].state) != SLOT_EMPTY) {
            signal_slot(m, s, SIGTERM);
        }
    }

    int waited = 0;
    while (alive > 0 && waited < SHUTDOWN_WAIT_MS) {
        int status;
        pid_t pid = waitpid(-1, &status, WNOHANG);
        if (pid > 0) {
            int slot = find_slot_by_pid(m, pid);
            if (slot >= 0) {
                clear_slot(m, slot);
            }
            alive--;
            log_info("worker #%d（pid %d）已結束，還剩 %d 個", slot, (int)pid, alive);
            continue;
        }
        if (pid < 0 && errno == ECHILD) {
            break;   /* 已經沒有子行程了 */
        }
        sleep_ms(50);
        waited += 50;
        if (waited % 500 == 0) {
            /* 少數 worker 可能剛好在「檢查旗標」和「accept」之間收到訊號而沒醒來，再提醒一次 */
            for (int s = 0; s < MAX_WORKERS; s++) {
                if (atomic_load(&m->workers[s].state) != SLOT_EMPTY) {
                    signal_slot(m, s, SIGTERM);
                }
            }
        }
    }

    /* 等太久還不走的，只好強制結束 */
    for (int s = 0; s < MAX_WORKERS; s++) {
        if (atomic_load(&m->workers[s].state) != SLOT_EMPTY) {
            pid_t pid = atomic_load(&m->workers[s].pid);
            log_error("worker #%d（pid %d）超過 %d 秒沒有結束，強制結束（SIGKILL）",
                      s, (int)pid, SHUTDOWN_WAIT_MS / 1000);
            if (pid > 0) {
                kill(pid, SIGKILL);
                waitpid(pid, NULL, 0);
            }
            clear_slot(m, s);
        }
    }
}

static void install_master_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_shutdown;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;   /* 不加 SA_RESTART：nanosleep 會被打斷，Master 可以馬上開始收尾 */
    if (sigaction(SIGINT, &sa, NULL) < 0 || sigaction(SIGTERM, &sa, NULL) < 0) {
        log_error("sigaction 失敗: %s", strerror(errno));
    }
    signal(SIGPIPE, SIG_IGN);
}

int main(int argc, char **argv)
{
    options_t opt;
    if (parse_args(argc, argv, &opt) < 0) {
        usage(argv[0]);
        return 1;
    }
    log_init(opt.log_file);
    install_master_signals();

    /* 1. 先開監聽 socket：port 被占用（例如已經有一個 Server 在跑）就直接結束，不會動到共享記憶體 */
    int listen_fd = net_listen(opt.port, LISTEN_BACKLOG);
    if (listen_fd < 0) {
        return 1;
    }

    /* 2. 共享記憶體：讀存檔，沒有存檔（或加了 -r）就產生初始資料 */
    market_t *m = market_shm_create();
    if (m == NULL) {
        close(listen_fd);
        return 1;
    }
    int loaded = opt.reset ? 0 : persist_load(m, opt.data_file);
    if (loaded <= 0) {
        memset(m, 0, sizeof(*m));   /* 讀到一半失敗的話，把讀進來的半套資料清掉 */
        market_seed(m);
    }
    market_reset_runtime(m);        /* 存檔裡的記分板、pid 都是上一次的，清掉重來 */
    if (market_init_lock(m) < 0) {  /* 存檔裡的鎖也是舊的，一定要重新初始化 */
        market_shm_destroy(m);
        close(listen_fd);
        return 1;
    }

    log_info("Server 啟動：port %u、起始 worker %d 個、上限 %d 個、共享記憶體 /dev/shm%s（%zu bytes）",
             (unsigned)opt.port, opt.start_workers, opt.max_workers, SHM_NAME, sizeof(market_t));
#ifdef NO_LOCK
    log_info("注意：這是「不加鎖」的對照版（make NO_LOCK=1），交易不加鎖，可能發生重複成交！");
#endif

    /* 3. Preforking：先 fork 好 -w 個 worker 等著接客 */
    for (int i = 0; i < opt.start_workers; i++) {
        int s = spawn_worker(m, listen_fd);
        if (s >= 0) {
            log_info("啟動 worker #%d（pid %d）", s, atomic_load(&m->workers[s].pid));
        }
    }

    /* 4. Master 主迴圈：收屍、補人、調整池子大小 */
    int spawn_batch = 1;
    int too_idle_ticks = 0;
    while (!g_shutdown) {
        reap_children(m, listen_fd);
        balance_pool(m, listen_fd, &opt, &spawn_batch, &too_idle_ticks);
        sleep_ms(TICK_MS);
    }

    /* 5. 優雅關閉 */
    log_info("收到結束訊號，開始優雅關閉");
    close(listen_fd);           /* 不再接新的連線 */
    stop_all_workers(m);
    persist_save(m, opt.data_file);   /* 所有 worker 都離開了，資料不會再變，可以安心存檔 */
    pthread_mutex_destroy(&m->lock);
    market_shm_destroy(m);      /* 刪除 /dev/shm/pokemon_market，釋放 IPC 資源 */
    log_info("Server 已安全關閉");
    return 0;
}
