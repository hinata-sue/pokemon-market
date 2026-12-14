/*
 * auction.c —— 拍賣（C 負責，加分項）
 *
 * 規則：
 *   - 賣家設起標價和持續秒數（30～600）。
 *   - 出價必須高於目前最高價（還沒人出價時，至少要等於起標價）。
 *   - 出價時金幣先「凍結」（從出價者身上扣掉）；被別人超過就退回。
 *   - 時間到由最高出價者得標；沒人出價就流標，寶可夢留在賣家背包。
 *   - 有人出價後賣家不能取消。
 *
 * 結算方式「順便結算」：不另外開計時行程，也不主動推播；
 * 每次有人逛市場、查背包、出價……就先在鎖內把已經到期的拍賣結算掉。
 */
#include "market.h"
#include "log.h"
#include "pokedex.h"

uint16_t auction_create(market_t *m, uint32_t user, uint32_t pokemon_id,
                        uint32_t start_price, uint32_t seconds, uint32_t *listing_id)
{
    if (start_price < PRICE_MIN || start_price > PRICE_MAX) {
        return ST_BAD_REQUEST;
    }
    if (seconds < AUCTION_MIN_SEC || seconds > AUCTION_MAX_SEC) {
        return ST_BAD_REQUEST;
    }

    market_lock(m);
    uint32_t now = market_now();
    auction_settle_locked(m, now);
    uint16_t rc = market_check_listable_locked(m, user, pokemon_id);
    if (rc == ST_OK) {
        *listing_id = market_new_listing_locked(m, user, pokemon_id, LIST_AUCTION,
                                                start_price, now + seconds);
        m->open_auctions++;
    }
    market_unlock(m);

    if (rc == ST_OK) {
        log_info("trainer%04u 建立拍賣 #%u：%s，起標價 %u，%u 秒後結標",
                 (unsigned)user, (unsigned)*listing_id,
                 pokedex_name(m->pokemon[pokemon_id].species),
                 (unsigned)start_price, (unsigned)seconds);
    }
    return rc;
}

uint16_t auction_bid(market_t *m, uint32_t bidder, uint32_t listing_id, uint32_t amount,
                     uint32_t *current_price)
{
    if (listing_id == 0 || listing_id > MAX_LISTINGS) {
        return ST_NOT_FOUND;
    }
    uint16_t rc = ST_OK;

    market_lock(m);
    auction_settle_locked(m, market_now());   /* 先結算：到期的拍賣不能再出價 */
    listing_t *l = &m->listings[listing_id - 1];

    if (listing_id > m->listing_count || l->type != LIST_AUCTION) {
        rc = ST_NOT_FOUND;
    } else if (l->status != L_OPEN) {
        rc = ST_AUCTION_ENDED;
    } else if (l->seller == bidder) {
        rc = ST_BUY_OWN;
    } else if ((l->top_bidder < 0 && amount < l->price) ||
               (l->top_bidder >= 0 && amount <= l->price)) {
        rc = ST_BID_TOO_LOW;
    } else {
        /* 如果自己就是目前最高出價者（自己加價），之前凍結的那筆也算在可用金幣裡 */
        uint32_t available = m->users[bidder].coins;
        if (l->top_bidder == (int32_t)bidder) {
            available += l->price;
        }
        if (available < amount) {
            rc = ST_NO_MONEY;
        } else {
            if (l->top_bidder >= 0) {
                m->users[l->top_bidder].coins += l->price;   /* 退還上一位最高出價者 */
            }
            m->users[bidder].coins -= amount;                /* 凍結新的出價 */
            l->price      = amount;
            l->top_bidder = (int32_t)bidder;
        }
    }
    if (listing_id <= m->listing_count) {
        *current_price = l->price;   /* 出價太低時也告訴對方目前最高價 */
    }
    market_unlock(m);
    return rc;
}

void auction_settle_locked(market_t *m, uint32_t now)
{
    if (m->open_auctions == 0) {
        return;   /* 沒有進行中的拍賣，不用掃整個商品陣列 */
    }
    for (uint32_t i = 0; i < m->listing_count; i++) {
        listing_t *l = &m->listings[i];
        if (l->type != LIST_AUCTION || l->status != L_OPEN || now < l->end_time) {
            continue;
        }
        pokemon_t *p = &m->pokemon[l->pokemon];
        if (l->top_bidder >= 0) {
            /* 得標：凍結的出價交給賣家、寶可夢過戶給最高出價者、寫交易紀錄 */
            m->users[l->seller].coins += l->price;
            p->owner  = (uint32_t)l->top_bidder;
            l->status = L_SOLD;
            market_add_trade_locked(m, i + 1, (uint32_t)l->top_bidder, l->price);
            log_info("拍賣 #%u 結標：%s 由 trainer%04d 以 %u 金幣得標",
                     (unsigned)(i + 1), pokedex_name(p->species),
                     (int)l->top_bidder, (unsigned)l->price);
        } else {
            /* 流標：沒人出價，寶可夢留在賣家背包 */
            l->status = L_CANCELLED;
            log_info("拍賣 #%u 流標（沒有人出價），%s 留在 trainer%04u 的背包",
                     (unsigned)(i + 1), pokedex_name(p->species), (unsigned)l->seller);
        }
        p->listing = 0;
        m->open_auctions--;
    }
}
