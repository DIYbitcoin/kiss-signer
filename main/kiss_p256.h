// ECDH on P-256 for the FIDO key's key agreement (kiss_fido.h), on the chip's
// PSA crypto. A fresh key pair every call, destroyed before it returns.
#pragma once
#include <stdint.h>

// See kiss_fido_ecdh_fn. Refuses a peer point that is not on the curve.
int kiss_p256_ecdh(const uint8_t peer[64], uint8_t mine[64], uint8_t z[32]);
