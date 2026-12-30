/* Mutexes of mbedTLS on Windows. */
#ifndef THREADING_ALT_H
#define THREADING_ALT_H
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef struct mbedtls_threading_mutex_t { SRWLOCK lock; int valid; } mbedtls_threading_mutex_t;
#endif
