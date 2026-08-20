#pragma once
// http_server.hpp ── LAN HTTP 控制接口
//
// 启动内置网页控制台与 REST 接口（esp_http_server 自带独立任务）。
// 须在网络就绪、bot_control::Init() 之后调用。
// CONFIG_MC_HTTP_ENABLE=n 时不要调用（调用点由 #if 保护）。

void http_server_start();
