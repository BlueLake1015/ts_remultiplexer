#include "scramble.h"
#include "../../include/tsremux/cipher_module.h"
#include "csa2.h"
#include "mbedtls/aes.h"
#include <stdlib.h>
#include <string.h>

struct cipher_mod { volatile int refs; void *lib; const tsr_cipher_module *m; };

cipher_mod *cipher_mod_load(const char *path, char *err, size_t cap)
{
    char e[256] = "";
    void *l = dl_open(path, e, sizeof e);
    if (!l) { snprintf(err, cap, "cannot load %s: %s", path, e); return NULL; }
    tsr_cipher_module_get_fn get = (tsr_cipher_module_get_fn)(uintptr_t)dl_sym(l, "tsr_cipher_module_get");
    const tsr_cipher_module *m = get ? get() : NULL;
    if (!m || m->abi != TSR_CIPHER_ABI || !m->key_new || !m->key_free || !m->encrypt || !m->decrypt || m->key_size < 1 || m->key_size > 32) {
        snprintf(err, cap, "%s is not a cipher module for this version", path);
        dl_close(l);
        return NULL;
    }
    cipher_mod *c = x_calloc(1, sizeof *c);
    c->refs = 1; c->lib = l; c->m = m;
    return c;
}
cipher_mod *cipher_mod_ref(cipher_mod *m) { if (m) at_add(&m->refs, 1); return m; }
void cipher_mod_unref(cipher_mod *m) { if (m && !at_add(&m->refs, -1)) { dl_close(m->lib); free(m); } }
const char *cipher_mod_name(const cipher_mod *m) { return m ? m->m->name : NULL; }

struct scr_key {
    volatile int refs;
    int alg, residue;
    csa2_key csa2;
    mbedtls_aes_context enc, dec;
    uint8_t iv[16];
    cipher_mod *mod; void *mk;
};

/* The fixed initialisation vector of DVB-CISSA version 1, "DVBTMCPTAESCISSA". */
static const uint8_t cissa_iv[16] = { 0x44,0x56,0x42,0x54,0x4D,0x43,0x50,0x54,0x41,0x45,0x53,0x43,0x49,0x53,0x53,0x41 };

scr_key *scr_key_new(int alg, const uint8_t *cw, int len, const uint8_t iv[16], int residue, cipher_mod *mod, char *err, size_t cap)
{
    int want = alg == ALG_CSA2 ? 8 : alg == ALG_CISSA ? 16 : alg == ALG_CSA3 ? (mod ? mod->m->key_size : 0) : len == 32 ? 32 : 16;
    if (alg == ALG_CSA3 && !mod) {
        snprintf(err, cap, "DVB-CSA3 needs a cipher module: its specification is confidential and licensed, see \"csa3_module\" in the system settings");
        return NULL;
    }
    if (len != want) { snprintf(err, cap, "the key must have %d hexadecimal digits, it has %d", want * 2, len * 2); return NULL; }
    scr_key *k = x_calloc(1, sizeof *k);
    k->refs = 1; k->alg = alg; k->residue = alg == ALG_CISSA ? RES_CLEAR : residue;
    if (alg == ALG_CSA2) csa2_key_set(&k->csa2, cw);
    else if (alg == ALG_CSA3) {
        k->mk = mod->m->key_new(cw);
        if (!k->mk) { snprintf(err, cap, "the cipher module refused the key"); free(k); return NULL; }
        k->mod = cipher_mod_ref(mod);
    } else {
        mbedtls_aes_init(&k->enc); mbedtls_aes_init(&k->dec);
        mbedtls_aes_setkey_enc(&k->enc, cw, (unsigned)len * 8);
        mbedtls_aes_setkey_dec(&k->dec, cw, (unsigned)len * 8);
        memcpy(k->iv, alg == ALG_CISSA ? cissa_iv : iv, 16);
    }
    return k;
}
scr_key *scr_key_ref(scr_key *k) { if (k) at_add(&k->refs, 1); return k; }
void scr_key_unref(scr_key *k)
{
    if (!k || at_add(&k->refs, -1)) return;
    if (k->mk) k->mod->m->key_free(k->mk);
    cipher_mod_unref(k->mod);
    if (k->alg == ALG_CISSA || k->alg == ALG_AES_CBC) { mbedtls_aes_free(&k->enc); mbedtls_aes_free(&k->dec); }
    free(k);
}

static void aes_run(scr_key *k, uint8_t *d, int n, bool enc)
{
    uint8_t iv[16], last[16], ks[16];
    int full = n & ~15, rest = n - full;
    memcpy(iv, k->iv, 16);
    memcpy(last, k->iv, 16);
    if (k->residue == RES_CTS && rest && full && !enc) memcpy(last, d + full - 16, 16);
    if (full) mbedtls_aes_crypt_cbc(enc ? &k->enc : &k->dec, enc ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT, (size_t)full, iv, d, d);
    if (k->residue != RES_CTS || !rest) return;
    /* residual block termination: the last ciphertext block, or the IV, encrypted once more */
    if (full && enc) memcpy(last, d + full - 16, 16);
    mbedtls_aes_crypt_ecb(&k->enc, MBEDTLS_AES_ENCRYPT, last, ks);
    for (int i = 0; i < rest; i++) d[full + i] ^= ks[i];
}

static void run(scr_job *j, int n, bool enc)
{
    csa2_job cj[CSA2_LANES];
    tsr_cipher_job mj[64];
    int nc = 0, nm = 0;
    const cipher_mod *mod = NULL;
    for (int i = 0; i <= n; i++) {
        bool end = i == n;
        scr_key *k = end ? NULL : j[i].key;
        if (nc == CSA2_LANES || (end && nc)) { (enc ? csa2_encrypt : csa2_decrypt)(cj, nc); nc = 0; }
        if (nm && (nm == 64 || end || (k && k->alg == ALG_CSA3 && k->mod != mod))) { (enc ? mod->m->encrypt : mod->m->decrypt)(mj, nm); nm = 0; }
        if (end || !k) continue;
        uint8_t *p = j[i].pkt;
        int o = ts_payload_off(p), len = TS_SIZE - o;
        if (enc) { if (len <= 0) continue; p[3] = (uint8_t)((p[3] & 0x3f) | (j[i].odd ? 0xC0 : 0x80)); }
        else { p[3] &= 0x3f; if (len <= 0) continue; }
        if (k->alg == ALG_CSA2) cj[nc++] = (csa2_job){ p + o, len, &k->csa2 };
        else if (k->alg == ALG_CSA3) { mod = k->mod; mj[nm++] = (tsr_cipher_job){ p + o, len, k->mk }; }
        else aes_run(k, p + o, len, enc);
    }
}

void scr_encrypt(scr_job *j, int n) { run(j, n, true); }
void scr_decrypt(scr_job *j, int n) { run(j, n, false); }

int biss_key(int mode, const char *sw, const char *id, uint8_t cw[16], char *err, size_t cap)
{
    uint8_t b[17], i[17];
    int n = hex_decode(sw, b, 16);
    if (mode == 1) {
        if (n == 6) { /* a session word of 12 digits: the checksums complete the control word */
            cw[0] = b[0]; cw[1] = b[1]; cw[2] = b[2]; cw[3] = (uint8_t)(b[0] + b[1] + b[2]);
            cw[4] = b[3]; cw[5] = b[4]; cw[6] = b[5]; cw[7] = (uint8_t)(b[3] + b[4] + b[5]);
            return 8;
        }
        if (n == 8) {
            if (b[3] != (uint8_t)(b[0] + b[1] + b[2]) || b[7] != (uint8_t)(b[4] + b[5] + b[6])) { snprintf(err, cap, "the checksums within the BISS key are wrong"); return -1; }
            memcpy(cw, b, 8);
            return 8;
        }
        snprintf(err, cap, "a BISS 1 session word has 12 hexadecimal digits (or 16 with checksums)");
        return -1;
    }
    if (n != 16) { snprintf(err, cap, "a BISS 2 session word has 32 hexadecimal digits"); return -1; }
    if (mode == 2) { memcpy(cw, b, 16); return 16; }
    if (hex_decode(id, i, 16) != 16) { snprintf(err, cap, "BISS 2 mode E needs the injected ID with 32 hexadecimal digits"); return -1; }
    mbedtls_aes_context a;
    mbedtls_aes_init(&a);
    mbedtls_aes_setkey_dec(&a, i, 128);
    mbedtls_aes_crypt_ecb(&a, MBEDTLS_AES_DECRYPT, b, cw);
    mbedtls_aes_free(&a);
    return 16;
}
