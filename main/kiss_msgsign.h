// Sign a text message at one of this signer's own addresses.
//
// The coordinator shows one QR code of text:
//
//     signmessage m/84h/0h/0h/0/5 ascii:the message
//
// and nothing else is taken: no address, no fingerprint, no hash. The signer
// derives the address itself, shows it with the whole message, and signs
//
//     sha256d("\x18Bitcoin Signed Message:\n" + varint(len) + message)
//
// with the key at that path. The answer is 65 bytes in base64: a first byte
// of 31 to 34, then r and s, which Sparrow lists as "Standard (Electrum)" and
// accepts for legacy, nested segwit and native segwit addresses alike.
//
// Whoever made the QR code is assumed hostile. Each field and what forging it
// does is listed above kiss_msg_parse in kiss_msgsign.c.
#pragma once
#include <stddef.h>
#include <stdint.h>

// The longest message taken, in characters. Every one of them is shown before
// the slide that signs exists.
#define KISS_MSG_MAX 2000
// The longest text that can be a request: the keyword, "m", five parts of at
// most ten digits and a mark, the tag and the longest message. A scanned text
// longer than this is refused before anything is copied.
#define KISS_MSG_TEXT_MAX (12 + 1 + 5 * 12 + 7 + KISS_MSG_MAX)

enum {
    KISS_MSG_OK = 0,
    KISS_MSG_E_FORMAT,     // not "signmessage <path> ascii:<message>"
    KISS_MSG_E_PATH,       // no address of this signer is at that path
    KISS_MSG_E_NETWORK,    // an address path of ours, on the other network
    KISS_MSG_E_EMPTY,      // nothing after "ascii:"
    KISS_MSG_E_LONG,       // more than KISS_MSG_MAX characters
    KISS_MSG_E_CHARS,      // a character the screen cannot show as it is
    KISS_MSG_E_LOCKED,     // no keys in RAM: locked, or they are on a card
    KISS_MSG_E_CHANGED,    // not the request that was reviewed
    KISS_MSG_E_INTERNAL,
};

// The text taken apart, nothing checked against any key. msg points INTO the
// caller's text and is not NUL terminated.
typedef struct {
    uint32_t path[5];
    const char *msg;
    size_t msg_len;
} kiss_msg_req_t;

// Syntax only: the keyword, a path of exactly five parts, the tag, and a
// message this signer can show whole. No libwally, so the simulator runs the
// same parser the device does. KISS_MSG_OK or the first rule broken.
int kiss_msg_parse(const char *txt, size_t len, kiss_msg_req_t *req);

// What the owner is shown before signing. Every field here is the signer's
// own: the address is derived from the session's keys at the request's path,
// never read from the request.
typedef struct {
    uint32_t purpose;      // 44, 49 or 84: which kind of address it is
    int change;            // 0 a receive address, 1 a change address
    uint32_t index;
    char address[91];
    const char *msg;       // into the caller's text, not NUL terminated
    size_t msg_len;
    uint8_t digest[32];    // what a signature would be made over
    uint32_t generation;   // the session these keys belong to
} kiss_msg_review_t;

// Parse, apply the transaction signer's own path rule, derive the address.
// KISS_MSG_OK with *rv filled, or the reason and *rv zeroed.
int kiss_msg_review(const char *txt, size_t len, kiss_msg_review_t *rv);

// 88 base64 characters and the NUL.
#define KISS_MSG_SIG_LEN 89

// THE ONE CALL THAT MAKES A SIGNATURE. It does not trust the review it is
// handed: it reviews the same text again with the keys open now and signs
// only if that agrees with `shown` in the session, the kind of address, the
// chain, the number, the address and the 32 bytes to sign, so another key,
// address or message cannot take the reviewed one's place, and a session or
// seed cannot change, between the screen and the signature. The 32 bytes
// stand for the message: shown->msg and msg_len are not read, and a path
// written with another hardening mark is the same request. Mainnet against
// the test networks changes the path rule and the address and so refuses;
// testnet and signet are one network to a signer with no node
// (kiss_crypto.h) and a switch between those two changes nothing that is
// shown or signed. On every refusal sig is "" when there is a buffer to
// write that to (sig not NULL and cap not 0).
int kiss_msg_sign(const char *txt, size_t len, const kiss_msg_review_t *shown,
                  char *sig, size_t cap);
