// P-256 ECDH on PSA crypto. See kiss_p256.h.
#include "kiss_p256.h"

#include <string.h>

#include "psa/crypto.h"

#include "kiss_wipe.h"

int kiss_p256_ecdh(const uint8_t peer[64], uint8_t mine[64], uint8_t z[32])
{
    if (psa_crypto_init() != PSA_SUCCESS)
        return -1;
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&a, 256);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_DERIVE);
    psa_set_key_algorithm(&a, PSA_ALG_ECDH);
    psa_key_id_t k = 0;
    if (psa_generate_key(&a, &k) != PSA_SUCCESS)
        return -1;

    uint8_t pub[65], their[65];
    size_t n = 0, zn = 0;
    int rc = -1;
    their[0] = 0x04;                           // uncompressed point
    memcpy(their + 1, peer, 64);
    // The key agreement checks the peer point is on the curve.
    if (psa_export_public_key(k, pub, sizeof pub, &n) == PSA_SUCCESS &&
        n == sizeof pub && pub[0] == 0x04 &&
        psa_raw_key_agreement(PSA_ALG_ECDH, k, their, sizeof their, z, 32,
                              &zn) == PSA_SUCCESS && zn == 32) {
        memcpy(mine, pub + 1, 64);
        rc = 0;
    }
    psa_destroy_key(k);
    kiss_wipe(pub, sizeof pub);
    if (rc) kiss_wipe(z, 32);
    return rc;
}
