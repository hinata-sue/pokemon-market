/*
 * persist.c —— 存檔與讀檔（B 負責，加分項）
 *
 * 存檔：所有 worker 都結束後，Master 把整塊 market_t 寫到「暫存檔」，寫完再 rename 成正式檔名。
 *   rename 是原子操作：檔案要嘛是舊的、要嘛是新的，寫到一半當機也不會留下壞掉的存檔。
 * 讀檔：下次啟動時檔案存在就讀回來；檔頭有 magic、版本、大小、CRC32，任何一項不對就當作沒有存檔。
 *
 * 因為 market_t 全部是固定大小的陣列、沒有指標，所以可以整塊照原樣寫進檔案、再整塊讀回來。
 */
#include "server.h"
#include "crypto.h"
#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SAVE_MAGIC   0x504B4D44u   /* "PKMD"：Pokemon Market Data */
#define SAVE_VERSION 1u

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t size;    /* sizeof(market_t)：程式改過結構大小，舊存檔就不能用 */
    uint32_t crc;     /* 整塊資料的 CRC32：檔案損壞讀得出來 */
} save_header_t;

/* write 可能一次只寫一部分，用迴圈寫完；被訊號打斷（EINTR）就重試 */
static int write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;   /* 檔案比預期短 */
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* 確保存檔所在的資料夾存在（例如 data/），已經存在就沒事 */
static void make_parent_dir(const char *path)
{
    char dir[256];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash == NULL || slash == dir) {
        return;   /* 檔案就在目前資料夾或根目錄 */
    }
    *slash = '\0';
    if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
        log_error("建立資料夾 %s 失敗: %s", dir, strerror(errno));
    }
}

int persist_save(const market_t *m, const char *path)
{
    char tmp[300];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    make_parent_dir(path);

    save_header_t h;
    h.magic   = SAVE_MAGIC;
    h.version = SAVE_VERSION;
    h.size    = (uint32_t)sizeof(market_t);
    h.crc     = crc32(m, sizeof(market_t));

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        log_error("開啟暫存檔 %s 失敗: %s", tmp, strerror(errno));
        return -1;
    }
    if (write_all(fd, &h, sizeof(h)) < 0 || write_all(fd, m, sizeof(market_t)) < 0) {
        log_error("寫入 %s 失敗: %s", tmp, strerror(errno));
        close(fd);
        unlink(tmp);
        return -1;
    }
    /* fsync：確定資料真的寫到磁碟上，而不是還留在作業系統的快取裡 */
    if (fsync(fd) < 0) {
        log_error("fsync %s 失敗: %s", tmp, strerror(errno));
    }
    if (close(fd) < 0) {
        log_error("close %s 失敗: %s", tmp, strerror(errno));
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) < 0) {
        log_error("rename %s → %s 失敗: %s", tmp, path, strerror(errno));
        unlink(tmp);
        return -1;
    }
    log_info("資料已存檔：%s（交易 %u 筆、商品 %u 筆）", path,
             (unsigned)m->trade_count, (unsigned)m->listing_count);
    return 0;
}

int persist_load(market_t *m, const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        if (errno == ENOENT) {
            return 0;   /* 第一次啟動，還沒有存檔 */
        }
        log_error("開啟存檔 %s 失敗: %s", path, strerror(errno));
        return -1;
    }

    save_header_t h;
    if (read_all(fd, &h, sizeof(h)) < 0) {
        log_error("存檔 %s 太短，忽略", path);
        close(fd);
        return -1;
    }
    if (h.magic != SAVE_MAGIC || h.version != SAVE_VERSION || h.size != sizeof(market_t)) {
        log_error("存檔 %s 格式不符（可能是舊版程式留下的），忽略", path);
        close(fd);
        return -1;
    }
    if (read_all(fd, m, sizeof(market_t)) < 0) {
        log_error("讀取存檔 %s 失敗，忽略", path);
        close(fd);
        return -1;
    }
    close(fd);

    if (crc32(m, sizeof(market_t)) != h.crc) {
        log_error("存檔 %s 的 CRC32 不符（檔案損壞），忽略", path);
        return -1;
    }
    log_info("讀取存檔 %s：交易 %u 筆、商品 %u 筆、進行中的拍賣 %u 個", path,
             (unsigned)m->trade_count, (unsigned)m->listing_count, (unsigned)m->open_auctions);
    return 1;
}
