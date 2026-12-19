// Host mock of the FreeRTOS bits the usermod uses: a mutex that records whether it is held.
// Single-threaded tests: taking a held mutex fails at once (the real code only waits in loop()/OTA).
#pragma once
#include <cstdint>
typedef uint32_t TickType_t;
typedef int BaseType_t;
#define pdTRUE  1
#define pdFALSE 0
#define portMAX_DELAY 0xFFFFFFFFu
struct FakeMutex { bool held = false; int takes = 0, refused = 0; };
typedef FakeMutex *SemaphoreHandle_t;
inline SemaphoreHandle_t xSemaphoreCreateMutex() { return new FakeMutex(); }
inline BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t) { if (m->held) { m->refused++; return pdFALSE; } m->held = true; m->takes++; return pdTRUE; }
inline BaseType_t xSemaphoreGive(SemaphoreHandle_t m) { m->held = false; return pdTRUE; }
