/*
 * pokedex.c —— 寶可夢圖鑑表（第一代，台灣官方譯名）
 *
 * 普通 15 種、稀有 10 種、傳說 5 種，共 30 種。
 */
#include "pokedex.h"
#include "protocol.h"   /* RARITY_COMMON 等稀有度常數 */

const dex_entry_t POKEDEX[] = {
    /* 普通（15 種） */
    {  10, "綠毛蟲",   RARITY_COMMON },
    {  16, "波波",     RARITY_COMMON },
    {  19, "小拉達",   RARITY_COMMON },
    {  21, "烈雀",     RARITY_COMMON },
    {  23, "阿柏蛇",   RARITY_COMMON },
    {  39, "胖丁",     RARITY_COMMON },
    {  41, "超音蝠",   RARITY_COMMON },
    {  43, "走路草",   RARITY_COMMON },
    {  52, "喵喵",     RARITY_COMMON },
    {  54, "可達鴨",   RARITY_COMMON },
    {  63, "凱西",     RARITY_COMMON },
    {  66, "腕力",     RARITY_COMMON },
    {  74, "小拳石",   RARITY_COMMON },
    {  79, "呆呆獸",   RARITY_COMMON },
    {  92, "鬼斯",     RARITY_COMMON },

    /* 稀有（10 種） */
    {   1, "妙蛙種子", RARITY_RARE },
    {   4, "小火龍",   RARITY_RARE },
    {   7, "傑尼龜",   RARITY_RARE },
    {  25, "皮卡丘",   RARITY_RARE },
    {  58, "卡蒂狗",   RARITY_RARE },
    {  94, "耿鬼",     RARITY_RARE },
    { 131, "拉普拉斯", RARITY_RARE },
    { 133, "伊布",     RARITY_RARE },
    { 143, "卡比獸",   RARITY_RARE },
    { 149, "快龍",     RARITY_RARE },

    /* 傳說（5 種） */
    { 144, "急凍鳥",   RARITY_LEGENDARY },
    { 145, "閃電鳥",   RARITY_LEGENDARY },
    { 146, "火焰鳥",   RARITY_LEGENDARY },
    { 150, "超夢",     RARITY_LEGENDARY },
    { 151, "夢幻",     RARITY_LEGENDARY },
};

/* 整個陣列的大小 ÷ 一筆的大小 = 筆數。以後增減寶可夢，這個數字會自動跟著變。 */
const int POKEDEX_COUNT = (int)(sizeof(POKEDEX) / sizeof(POKEDEX[0]));

const char *pokedex_name(uint16_t no)
{
    /* 只有 30 筆，從頭找到尾就夠快了 */
    for (int i = 0; i < POKEDEX_COUNT; i++) {
        if (POKEDEX[i].no == no) {
            return POKEDEX[i].name;
        }
    }
    return "???";
}

const char *rarity_name(uint8_t rarity)
{
    switch (rarity) {
    case RARITY_COMMON:    return "普通";
    case RARITY_RARE:      return "稀有";
    case RARITY_LEGENDARY: return "傳說";
    default:               return "???";
    }
}
