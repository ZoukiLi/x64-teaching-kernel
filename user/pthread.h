#pragma once
#include "lib.h"

typedef struct os_thread* pthread_t;
typedef struct { size_t stack_size; } pthread_attr_t;
int pthread_create(pthread_t* out, const pthread_attr_t* attr, void* (*fn)(void*), void* arg);
int pthread_join(pthread_t thread, void** result);
_Noreturn void pthread_exit(void* result);
int os_thread_tid(pthread_t thread);

struct os_start { void* (*fn)(void*); void* arg; };
long os_clone_start(unsigned flags, void* stack_top, int* ptid, int* ctid, void* tls, const struct os_start* start);
