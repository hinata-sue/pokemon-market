/*
 * menu.h —— Client 的互動式文字選單（A 負責，實作在 client/menu.c）
 *
 * D 的 client/main.c 在沒有 -t 參數時呼叫 menu_run(host, port)。
 */
#ifndef MENU_H
#define MENU_H

#include <stdint.h>

/* 互動模式主程式：連線 → 登入 → 主選單。正常離開回傳 0，連線失敗等錯誤回傳非 0。 */
int menu_run(const char *host, uint16_t port);

#endif /* MENU_H */
