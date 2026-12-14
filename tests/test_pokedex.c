/*
 * test_pokedex.c —— 測試寶可夢圖鑑表
 */
#include <stdio.h>
#include <string.h>

#include "pokedex.h"
#include "protocol.h"

static int failures = 0;

static void check(int ok, const char *what)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        failures++;
    }
}

int main(void)
{
    check(strcmp(pokedex_name(25), "皮卡丘") == 0, "pokedex_name(25) 是「皮卡丘」");
    check(strcmp(pokedex_name(150), "超夢") == 0, "pokedex_name(150) 是「超夢」");
    check(strcmp(pokedex_name(999), "???") == 0, "pokedex_name(999) 是「???」");
    check(POKEDEX_COUNT == 30, "圖鑑共 30 種");

    /* 數每種稀有度有幾隻 */
    int common = 0, rare = 0, legendary = 0;
    for (int i = 0; i < POKEDEX_COUNT; i++) {
        if (POKEDEX[i].rarity == RARITY_COMMON) {
            common++;
        } else if (POKEDEX[i].rarity == RARITY_RARE) {
            rare++;
        } else if (POKEDEX[i].rarity == RARITY_LEGENDARY) {
            legendary++;
        }
    }
    printf("普通 %d 種、稀有 %d 種、傳說 %d 種\n", common, rare, legendary);
    check(common == 15 && rare == 10 && legendary == 5, "稀有度分別是 15、10、5 種");

    /* 圖鑑編號不能重複 */
    int duplicated = 0;
    for (int i = 0; i < POKEDEX_COUNT; i++) {
        for (int j = i + 1; j < POKEDEX_COUNT; j++) {
            if (POKEDEX[i].no == POKEDEX[j].no) {
                duplicated = 1;
            }
        }
    }
    check(!duplicated, "圖鑑編號沒有重複");

    check(strcmp(rarity_name(RARITY_COMMON), "普通") == 0, "rarity_name(1) 是「普通」");
    check(strcmp(rarity_name(RARITY_RARE), "稀有") == 0, "rarity_name(2) 是「稀有」");
    check(strcmp(rarity_name(RARITY_LEGENDARY), "傳說") == 0, "rarity_name(3) 是「傳說」");
    check(strcmp(rarity_name(9), "???") == 0, "rarity_name(9) 是「???」");

    if (failures == 0) {
        printf("test_pokedex：全部通過\n");
        return 0;
    }
    printf("test_pokedex：%d 項失敗\n", failures);
    return 1;
}
