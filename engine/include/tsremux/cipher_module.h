/* Interface for a scrambling algorithm supplied as a shared library.
 *
 * The specification of DVB-CSA3 is confidential and given out under licence only,
 * so tsremux cannot contain it. A licensee builds the cipher into a library with
 * this interface and names the library in the system settings ("csa3_module").
 * tsremux does everything else: keys, crypto periods, control bits, signalling.
 *
 * The library exports one function:
 *     const tsr_cipher_module *tsr_cipher_module_get(void);
 * All functions may be called from several threads at once with different keys.
 */
#ifndef TSREMUX_CIPHER_MODULE_H
#define TSREMUX_CIPHER_MODULE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TSR_CIPHER_ABI 1

typedef struct {
    uint8_t *payload;      /* after the header and adaptation field of a TS packet */
    int len;               /* 1 to 184 bytes */
    void *key;             /* from key_new */
} tsr_cipher_job;

typedef struct {
    uint32_t abi;          /* TSR_CIPHER_ABI */
    const char *name;      /* shown to the user */
    int key_size;          /* bytes of a control word: 16 for DVB-CSA3 */
    void *(*key_new)(const uint8_t *cw);
    void (*key_free)(void *key);
    void (*encrypt)(tsr_cipher_job *jobs, int count);
    void (*decrypt)(tsr_cipher_job *jobs, int count);
} tsr_cipher_module;

typedef const tsr_cipher_module *(*tsr_cipher_module_get_fn)(void);

#ifdef __cplusplus
}
#endif
#endif
