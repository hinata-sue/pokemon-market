/*
 * pokedex.h —— 寶可夢圖鑑表（30 種第一代寶可夢）
 *
 * 封包裡只傳圖鑑編號（species），Client 自己查表印出名字，封包比較小。
 * C 的 market.c 初始化寶可夢時，也可以走訪 POKEDEX 依稀有度抽籤。
 */
#ifndef POKEDEX_H
#define POKEDEX_H

#include <stdint.h>

typedef struct {
    uint16_t    no;       /* 圖鑑編號，例如皮卡丘是 25 */
    const char *name;     /* 台灣官方譯名（UTF-8） */
    uint8_t     rarity;   /* RARITY_COMMON / RARITY_RARE / RARITY_LEGENDARY（定義在 protocol.h） */
} dex_entry_t;

extern const dex_entry_t POKEDEX[];   /* 圖鑑表本體，定義在 lib/pokedex.c */
extern const int POKEDEX_COUNT;       /* 圖鑑表有幾筆（30） */

const char *pokedex_name(uint16_t no);      /* 圖鑑編號 → 名字，找不到回傳 "???" */
const char *rarity_name(uint8_t rarity);    /* 1 普通、2 稀有、3 傳說，其他回傳 "???" */

#endif /* POKEDEX_H */
