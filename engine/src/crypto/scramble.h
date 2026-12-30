/* Scrambling of transport packets with any of the supported algorithms. */
#ifndef TSR_SCRAMBLE_H
#define TSR_SCRAMBLE_H
#include "../ts/ts.h"

enum { ALG_NONE, ALG_CSA2, ALG_CSA3, ALG_CISSA, ALG_AES_CBC };
enum { RES_CLEAR, RES_CTS };   /* the rest of a payload that does not fill a block, for ALG_AES_CBC */

typedef struct cipher_mod cipher_mod;
cipher_mod *cipher_mod_load(const char *path, char *err, size_t cap);  /* reference counted */
cipher_mod *cipher_mod_ref(cipher_mod *m);
void cipher_mod_unref(cipher_mod *m);
const char *cipher_mod_name(const cipher_mod *m);

typedef struct scr_key scr_key;
/* cw: 8 bytes for CSA2, 16 for CISSA, 16 or 32 for AES-CBC, 16 for CSA3. */
scr_key *scr_key_new(int alg, const uint8_t *cw, int len, const uint8_t iv[16], int residue, cipher_mod *mod, char *err, size_t cap);
scr_key *scr_key_ref(scr_key *k);
void scr_key_unref(scr_key *k);

typedef struct { uint8_t *pkt; scr_key *key; bool odd; } scr_job;
/* Encrypts the payloads and sets the control bits. Packets without payload are left alone. */
void scr_encrypt(scr_job *j, int n);
/* Decrypts the payloads and clears the control bits; the caller chose the key by parity. */
void scr_decrypt(scr_job *j, int n);

/* BISS: session words as people type them to control words. Returns the length
 * of the control word, or -1 with a message. mode 1: 12 or 16 digits (BISS 1),
 * mode 2: 32 digits (BISS 2 mode 1), mode 3: BISS 2 mode E, encrypted under id. */
int biss_key(int mode, const char *sw, const char *id, uint8_t cw[16], char *err, size_t cap);
#endif
