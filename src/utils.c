#include "utils.h"
#include <time.h>

uint64_t getticks_us(void)
{
    struct timespec tp;
    clock_gettime(CLOCK_MONOTONIC, &tp);
    return (uint64_t)tp.tv_sec * 1000000ULL + (uint64_t)(tp.tv_nsec / 1000L);
}
