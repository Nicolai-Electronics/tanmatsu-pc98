/* hostsim stub of FreeRTOS semaphores: single threaded, every lock is free. */
#pragma once

#include "freertos/FreeRTOS.h"

typedef struct {
    int unused;
} StaticSemaphore_t;
typedef StaticSemaphore_t* SemaphoreHandle_t;

#define xSemaphoreCreateMutexStatic(buf)          (buf)
#define xSemaphoreCreateRecursiveMutexStatic(buf) (buf)
#define xSemaphoreTake(sem, ticks)                ((void)(sem), (void)(ticks), pdTRUE)
#define xSemaphoreGive(sem)                       ((void)(sem), pdTRUE)
#define xSemaphoreTakeRecursive(sem, ticks)       ((void)(sem), (void)(ticks), pdTRUE)
#define xSemaphoreGiveRecursive(sem)              ((void)(sem), pdTRUE)
