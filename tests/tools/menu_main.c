/*
 * menu_main.c —— 單獨測試文字選單用的小程式（A 的測試工具）
 *
 * 用法：./bin/tools/menu_main [host] [port]（預設 127.0.0.1 9000）
 * 搭配 ./bin/tools/fake_server 使用，不需要真正的 Server 也能測選單畫面。
 */
#include <stdio.h>
#include <stdlib.h>

#include "log.h"
#include "menu.h"

int main(int argc, char **argv)
{
    const char *host = (argc > 1) ? argv[1] : "127.0.0.1";
    uint16_t port = (uint16_t)((argc > 2) ? atoi(argv[2]) : 9000);
    log_init(NULL);
    return menu_run(host, port);
}
