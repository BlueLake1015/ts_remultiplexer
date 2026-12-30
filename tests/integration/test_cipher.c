/* A cipher module for the tests. It is NOT DVB-CSA3 and protects nothing: the
 * payload is combined with the key, to see that the interface works. */
#include "tsremux/cipher_module.h"
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif
static void *key_new(const uint8_t *cw) { void *k = malloc(16); if (k) memcpy(k, cw, 16); return k; }
static void run(tsr_cipher_job *j, int n) { for (int i = 0; i < n; i++) for (int k = 0; k < j[i].len; k++) j[i].payload[k] ^= (uint8_t)(((uint8_t *)j[i].key)[k & 15] + k); }
static const tsr_cipher_module m = { TSR_CIPHER_ABI, "test cipher (not CSA3)", 16, key_new, free, run, run };
EXPORT const tsr_cipher_module *tsr_cipher_module_get(void) { return &m; }
