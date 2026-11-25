#pragma once
#include <chrono>
#include <thread>
inline int xTaskCreate(void (*entry)(void*), const char*, int, void* arg, int, void*) {
    std::thread(entry, arg).detach();
    return 1;
}
inline void vTaskDelay(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
