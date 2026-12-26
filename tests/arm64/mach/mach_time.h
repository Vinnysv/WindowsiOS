#pragma once
#include <stdint.h>
#include <time.h>
#include <pthread.h>
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t;
static inline int mach_timebase_info(mach_timebase_info_data_t *tb) {
    tb->numer=125; tb->denom=3; return 0;
}
static inline uint64_t mach_absolute_time(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*24000000+(uint64_t)t.tv_nsec*3/125;
}
static inline int pthread_cond_timedwait_relative_np(pthread_cond_t *cv,pthread_mutex_t *mu,const struct timespec *dt) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME,&t);
    t.tv_sec+=dt->tv_sec; t.tv_nsec+=dt->tv_nsec;
    if(t.tv_nsec>=1000000000) {t.tv_nsec-=1000000000; ++t.tv_sec;}
    return pthread_cond_timedwait(cv,mu,&t);
}
