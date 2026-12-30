/* DVB Common Scrambling Algorithm version 2 (same cipher as CSA 1, full key).
 * Up to 64 payloads are processed side by side; each may have its own key. */
#ifndef TSR_CSA2_H
#define TSR_CSA2_H
#include <stdint.h>
#define CSA2_LANES 64
typedef struct { uint8_t cw[8]; uint8_t kk[56]; } csa2_key;
void csa2_key_set(csa2_key *k, const uint8_t cw[8]);
typedef struct { uint8_t *d; int len; const csa2_key *k; } csa2_job;
void csa2_encrypt(csa2_job *j, int n);   /* any n; payloads up to 184 bytes */
void csa2_decrypt(csa2_job *j, int n);
#endif
