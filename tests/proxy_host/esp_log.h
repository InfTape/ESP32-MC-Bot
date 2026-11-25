#pragma once
#include <cstdio>
#define ESP_LOGI(tag, ...) do { std::fprintf(stderr, "%s: ", tag); std::fprintf(stderr, __VA_ARGS__); std::fputc('\n', stderr); } while (false)
#define ESP_LOGW(...) ESP_LOGI(__VA_ARGS__)
#define ESP_LOGE(...) ESP_LOGI(__VA_ARGS__)
