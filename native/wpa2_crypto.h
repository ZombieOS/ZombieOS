#ifndef ZOS_WPA2_CRYPTO_H
#define ZOS_WPA2_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* WPA2-Personal with AES-CCMP and EAPOL-Key descriptor version 2. */
bool zos_wpa2_psk(uint8_t pmk[32], const uint8_t *pass, size_t pass_len,
                  const uint8_t *ssid, size_t ssid_len);
void zos_wpa2_ptk(uint8_t ptk[64], const uint8_t pmk[32], const uint8_t aa[6],
                  const uint8_t spa[6], const uint8_t anonce[32], const uint8_t snonce[32]);
/* Supply the full EAPOL frame, starting at its version, with its MIC zeroed. */
void zos_wpa2_mic(uint8_t out[16], const uint8_t kck[16], const uint8_t *eapol, size_t len);
/* out must have room for len - 8 bytes; in-place unwrapping is supported. */
bool zos_wpa2_unwrap(uint8_t *out, const uint8_t kek[16], const uint8_t *data, size_t len);
/* Callers provide the CCMP nonce, masked AAD, and enforce packet-number freshness. */
bool zos_wpa2_seal(uint8_t *data, size_t len, uint8_t tag[8], const uint8_t tk[16],
                   const uint8_t nonce[13], const uint8_t *aad, size_t aad_len);
bool zos_wpa2_unseal(uint8_t *data, size_t len, const uint8_t tag[8], const uint8_t tk[16],
                     const uint8_t nonce[13], const uint8_t *aad, size_t aad_len);
#endif
