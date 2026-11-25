#pragma once
#include <mutex>
using SemaphoreHandle_t = std::recursive_mutex*;
inline auto xSemaphoreCreateRecursiveMutex() { return new std::recursive_mutex; }
inline void xSemaphoreTakeRecursive(SemaphoreHandle_t handle, int) { handle->lock(); }
inline void xSemaphoreGiveRecursive(SemaphoreHandle_t handle) { handle->unlock(); }
inline void vSemaphoreDelete(SemaphoreHandle_t handle) { delete handle; }
