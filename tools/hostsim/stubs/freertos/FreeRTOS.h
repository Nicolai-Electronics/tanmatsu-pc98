/* hostsim stub of FreeRTOS: the host harness is single threaded, locks are no-ops. */
#pragma once

#include <stdint.h>

typedef uint32_t TickType_t;
typedef int      BaseType_t;
#define portMAX_DELAY ((TickType_t)0xffffffffu)
#define pdTRUE        1
#define pdFALSE       0
#define pdPASS        1
