/*
 * Simplified CashAddr decoder for Bitcoin Cash
 * Based on asicseer-pool implementation approach
 * Decodes the hash a payout script needs from a CashAddr, and encodes one back
 */

#define _GNU_SOURCE  /* For asprintf */
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <ctype.h>
#include <stdio.h>
#include "libckpool.h"
#include "cashaddr_simple.h"

static const int8_t CHARSET_REV[128] = {
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    15, -1, 10, 17, 21, 20, 26, 30,  7,  5, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, 29, -1, 24, 13, 25,  9,  8, 23, -1, 18, 22, 31, 27, 19, -1,
     1,  0,  3, 16, 11, 28, 12, 14,  6,  4,  2, -1, -1, -1, -1, -1
};

/* Longest string these log lines ever need to show. The longest accepted
 * CashAddr, a P2SH32, is 61 chars without a prefix and 73 with
 * "bitcoincash:"; anything longer is already malformed, so truncating is not
 * losing information a reader wants. */
#define ADDR_LOG_MAX 80

/* Copy addr into out, replacing every byte that is not printable ASCII with
 * '?', and truncating past ADDR_LOG_MAX.
 *
 * cashaddr_decode_checked() runs on the pre-authorisation path, so addr is an
 * unauthenticated client-supplied username. Passing it straight to LOGDEBUG
 * lets a client write raw control bytes into the operator's logfile: CR to
 * overwrite the line just written, LF to forge whole entries, or a terminal
 * escape to act on the operator's terminal when the log is cat'd. Length is
 * bounded here too, so a megabyte username costs one truncated line.
 *
 * out must be at least ADDR_LOG_MAX + 1 bytes. */
static void sanitise_addr(char *out, const char *addr)
{
    size_t i = 0;

    if (!addr) {
        strcpy(out, "(null)");
        return;
    }
    for (; addr[i] && i < ADDR_LOG_MAX; i++) {
        unsigned char c = (unsigned char)addr[i];

        out[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
    }
    out[i] = '\0';
}

/* Polymod checksum calculation */
static uint64_t polymod(const uint8_t *values, size_t len)
{
    uint64_t c = 1;
    for (size_t i = 0; i < len; ++i) {
        uint8_t c0 = c >> 35;
        c = ((c & 0x07ffffffffULL) << 5) ^ values[i];
        
        if (c0 & 0x01) c ^= 0x98f2bc8e61ULL;
        if (c0 & 0x02) c ^= 0x79b76d99e2ULL;
        if (c0 & 0x04) c ^= 0xf33e5fb3c4ULL;
        if (c0 & 0x08) c ^= 0xae2eabe2a8ULL;
        if (c0 & 0x10) c ^= 0x1e4f43e470ULL;
    }
    return c;
}

/* Convert from 5-bit groups to 8-bit bytes */
static bool convert_bits_5to8(uint8_t *out, size_t *outlen, const uint8_t *in, size_t inlen)
{
    uint32_t acc = 0;
    int bits = 0;
    *outlen = 0;

    for (size_t i = 0; i < inlen; ++i) {
        uint8_t value = in[i];

        /* Each input value should be 0-31 (5 bits) */
        if (value >= 32) {
            return false;
        }

        acc = (acc << 5) | value;
        bits += 5;

        while (bits >= 8) {
            bits -= 8;
            out[(*outlen)++] = (acc >> bits) & 0xff;
        }
    }

    /* Check that any remaining bits are zero (proper padding) */
    if (bits >= 5 || (bits > 0 && ((acc << (8 - bits)) & 0xff) != 0)) {
        return false;
    }

    return true;
}

/* Return false if the string mixes upper and lower case letters. Digits,
 * ':' and other non-alphabetic characters are case-neutral and ignored. */
static bool case_is_consistent(const char *s)
{
    bool has_lower = false, has_upper = false;

    for (const char *p = s; *p; ++p) {
        if (*p >= 'a' && *p <= 'z')
            has_lower = true;
        else if (*p >= 'A' && *p <= 'Z')
            has_upper = true;
    }
    return !(has_lower && has_upper);
}

/* Extract the hash from a CashAddr, verifying the checksum and the network
 * prefix against expected_prefix (e.g. "bitcoincash", "bchtest", "bchreg").
 *
 * A prefixed address (foo:payload) must have a prefix that matches
 * expected_prefix (case-insensitively). A prefixless address is checksummed
 * directly against expected_prefix, which naturally rejects addresses meant
 * for a different network since the prefix participates in the checksum.
 *
 * The whole address (prefix and payload) must be either all-lowercase or
 * all-uppercase -- mixed case is rejected. Uppercase input is lowercased
 * for decoding after the case check passes.
 *
 * Only (P2PKH, 20 bytes), (P2SH, 20 bytes) and (P2SH, 32 bytes) are
 * accepted, and the version byte's size bits must match the payload length.
 */
bool cashaddr_decode_checked_ex(const char *addr, const char *expected_prefix,
				uint8_t *hash, size_t *hash_len, bool *is_p2sh,
				bool *unsupported)
{
    if (unsupported) *unsupported = false;
    if (!addr || !expected_prefix || !hash || !hash_len || !is_p2sh) return false;

    /* Reject mixed-case input before doing anything else */
    if (!case_is_consistent(addr)) {
        char safe[ADDR_LOG_MAX + 1];

        sanitise_addr(safe, addr);
        LOGDEBUG("Mixed-case CashAddr rejected: %s", safe);
        return false;
    }

    /* Find the separator */
    const char *sep = strchr(addr, ':');
    const char *payload;

    if (sep) {
        size_t prefix_len = sep - addr;
        size_t expected_len = strlen(expected_prefix);

        if (prefix_len != expected_len ||
            strncasecmp(addr, expected_prefix, prefix_len) != 0) {
            char safe[ADDR_LOG_MAX + 1];

            sanitise_addr(safe, addr);
            LOGDEBUG("CashAddr prefix mismatch: %s (expected %s)", safe, expected_prefix);
            return false;
        }
        payload = sep + 1;
    } else {
        /* No prefix; checksum against expected_prefix below */
        payload = addr;
    }

    /* Decode the payload */
    size_t payload_len = strlen(payload);
    if (payload_len < 14 || payload_len > 112) {
        LOGDEBUG("Invalid payload length: %zu", payload_len);
        return false;
    }

    uint8_t data[112];
    size_t data_len = 0;

    /* Convert charset to values */
    for (size_t i = 0; i < payload_len; ++i) {
        uint8_t c = (uint8_t)payload[i];
        int8_t value;

        /* CHARSET_REV has 128 entries, and tolower() returns bytes >= 0x80
         * unchanged in the C locale, so indexing it with tolower(c) reads up
         * to 128 bytes past the end of the table for any non-ASCII byte.
         * This is reachable PRE-AUTH: the address being decoded is the
         * miner-supplied username from mining.authorize. Upstream's
         * bech32_decode(), which this decoder replaced, carried exactly this
         * guard; it was lost in the replacement.
         *
         * Log the byte as hex, not %c -- the payload is unauthenticated
         * client input and a raw control character here would inject into
         * the log line. */
        if (c & 0x80) {
            LOGDEBUG("Non-ASCII byte in payload: %02x", c);
            return false;
        }
        value = CHARSET_REV[(uint8_t)tolower(c)];
        if (value < 0) {
            LOGDEBUG("Invalid character in payload: %02x", c);
            return false;
        }
        data[data_len++] = value;
    }

    /* The last 8 characters are checksum (40 bits) */
    if (data_len < 9) {  /* At least version + 1 byte payload + 8 checksum */
        LOGDEBUG("Payload too short for checksum");
        return false;
    }

    /* Verify the checksum: PolyMod(expand_prefix(expected_prefix) ++ [0] ++
     * data) must equal 0 per spec. This file's polymod() omits the spec's
     * final XOR 1, so with polymod() as implemented here validity is
     * polymod(...) == 1. */
    {
        size_t prefix_len = strlen(expected_prefix);
        uint8_t checksum_input[1 + 20 + 112]; /* generous upper bound */
        size_t idx = 0;

        if (prefix_len + 1 + data_len > sizeof(checksum_input)) {
            LOGDEBUG("Prefix + payload too long for checksum buffer");
            return false;
        }

        for (size_t i = 0; i < prefix_len; ++i)
            checksum_input[idx++] = ((uint8_t)expected_prefix[i]) & 0x1f;
        checksum_input[idx++] = 0;
        for (size_t i = 0; i < data_len; ++i)
            checksum_input[idx++] = data[i];

        if (polymod(checksum_input, idx) != 1) {
            char safe[ADDR_LOG_MAX + 1];

            sanitise_addr(safe, addr);
            LOGDEBUG("CashAddr checksum verification failed: %s", safe);
            return false;
        }
    }

    /* Remove checksum from the end */
    size_t data_without_checksum_len = data_len - 8;

    /* Convert from 5-bit to 8-bit */
    uint8_t decoded[65];
    size_t decoded_len;

    if (!convert_bits_5to8(decoded, &decoded_len, data, data_without_checksum_len)) {
        LOGDEBUG("Failed to convert from 5-bit to 8-bit");
        return false;
    }

    /* Version byte format for CashAddr:
     * Bit 7: reserved, must be zero
     * Bits 3-6: type (0 = P2PKH, 1 = P2SH)
     * Bits 0-2: size encoding (0 = 160 bits, 3 = 256 bits, ...)
     *
     * Only three (type, size) pairs pay a script this pool can build and a
     * wallet can spend: P2PKH/160, P2SH/160 and P2SH/256. The size bits are
     * checked against the payload actually carried, so a payload whose
     * version claims a different size than it has is rejected rather than
     * read at whatever length it happens to be. */
    if (decoded_len < 1) {
        LOGDEBUG("Decoded payload is empty");
        return false;
    }

    uint8_t version = decoded[0];
    size_t payload_hash_len = decoded_len - 1;

    if (version & 0x80) {
        LOGDEBUG("CashAddr version byte reserved bit set: 0x%02x", version);
        return false;
    }

    uint8_t type = (version >> 3) & 0x0f;
    uint8_t size_bits = version & 0x07;

    if (type == 0 && size_bits == 0 && payload_hash_len == 20) {
        *is_p2sh = false;
    } else if (type == 1 && size_bits == 0 && payload_hash_len == 20) {
        *is_p2sh = true;
    } else if (type == 1 && size_bits == 3 && payload_hash_len == 32) {
        *is_p2sh = true;
    } else {
        LOGDEBUG("Unsupported CashAddr: type %u, size bits %u, %zu byte hash",
                 type, size_bits, payload_hash_len);
        if (unsupported) *unsupported = true;
        return false;
    }

    memcpy(hash, decoded + 1, payload_hash_len);
    *hash_len = payload_hash_len;

    char hash_hex[CASHADDR_HASH_MAX * 2 + 1];
    __bin2hex(hash_hex, hash, payload_hash_len);
    LOGDEBUG("Extracted %zu byte hash: %s (P2SH: %s)", payload_hash_len, hash_hex,
             *is_p2sh ? "true" : "false");

    return true;
}

bool cashaddr_decode_checked(const char *addr, const char *expected_prefix,
			     uint8_t *hash, size_t *hash_len, bool *is_p2sh)
{
    return cashaddr_decode_checked_ex(addr, expected_prefix, hash, hash_len, is_p2sh, NULL);
}

/* cashaddr_decode_checked() against the mainnet "bitcoincash" prefix. */
bool cashaddr_decode_simple(const char *addr, uint8_t *hash, size_t *hash_len,
                            bool *is_p2sh)
{
    return cashaddr_decode_checked(addr, "bitcoincash", hash, hash_len, is_p2sh);
}

static const char CHARSET[] = "qpzry9x8gf2tvdw0s3jn54khce6mua7l";

bool cashaddr_encode(char *out, size_t outlen, const char *prefix, bool is_p2sh,
                     const uint8_t *hash, size_t hash_len)
{
    uint8_t payload8[1 + CASHADDR_HASH_MAX];
    uint8_t values[24 + 1 + 53 + 8]; /* prefix, separator, data, checksum */
    size_t prefix_len, payload_len, nvals = 0, ndata = 0, need, i;
    uint32_t acc = 0;
    uint64_t mod;
    int bits = 0;
    char *p;

    if (!out || !prefix || !hash)
        return false;
    if (hash_len == 20)
        payload8[0] = is_p2sh ? 0x08 : 0x00;
    else if (hash_len == 32 && is_p2sh)
        payload8[0] = 0x0b;
    else
        return false;
    prefix_len = strlen(prefix);
    if (!prefix_len || prefix_len > 24)
        return false;
    memcpy(payload8 + 1, hash, hash_len);
    payload_len = 1 + hash_len;

    for (i = 0; i < prefix_len; i++) {
        char c = (char)tolower((unsigned char)prefix[i]);

        if (c < 'a' || c > 'z')
            return false;
        values[nvals++] = (uint8_t)c & 0x1f;
    }
    values[nvals++] = 0;
    for (i = 0; i < payload_len; i++) {
        acc = (acc << 8) | payload8[i];
        bits += 8;
        while (bits >= 5) {
            bits -= 5;
            values[nvals++] = (acc >> bits) & 0x1f;
            ndata++;
        }
    }
    if (bits > 0) {
        values[nvals++] = (acc << (5 - bits)) & 0x1f;
        ndata++;
    }
    for (i = 0; i < 8; i++)
        values[nvals + i] = 0;
    /* polymod() here omits the spec's final XOR 1, so apply it */
    mod = polymod(values, nvals + 8) ^ 1;

    need = prefix_len + 1 + ndata + 8 + 1;
    if (outlen < need)
        return false;
    p = out;
    for (i = 0; i < prefix_len; i++)
        *p++ = (char)tolower((unsigned char)prefix[i]);
    *p++ = ':';
    for (i = 0; i < ndata; i++)
        *p++ = CHARSET[values[prefix_len + 1 + i]];
    for (i = 0; i < 8; i++)
        *p++ = CHARSET[(mod >> (5 * (7 - i))) & 0x1f];
    *p = '\0';
    return true;
}

/* Build P2PKH script from hash160 */
int hash160_to_p2pkh_script(uint8_t *script, const uint8_t *hash160)
{
    script[0] = 0x76;  /* OP_DUP */
    script[1] = 0xa9;  /* OP_HASH160 */
    script[2] = 0x14;  /* Push 20 bytes */
    memcpy(&script[3], hash160, 20);
    script[23] = 0x88; /* OP_EQUALVERIFY */
    script[24] = 0xac; /* OP_CHECKSIG */
    return 25;
}

/* Build P2SH script from hash160 */
int hash160_to_p2sh_script(uint8_t *script, const uint8_t *hash160)
{
    script[0] = 0xa9;  /* OP_HASH160 */
    script[1] = 0x14;  /* Push 20 bytes */
    memcpy(&script[2], hash160, 20);
    script[22] = 0x87; /* OP_EQUAL */
    return 23;
}

/* Build P2SH32 script from a 32-byte script hash */
int hash256_to_p2sh32_script(uint8_t *script, const uint8_t *hash256)
{
    script[0] = 0xaa;  /* OP_HASH256 */
    script[1] = 0x20;  /* Push 32 bytes */
    memcpy(&script[2], hash256, 32);
    script[34] = 0x87; /* OP_EQUAL */
    return 35;
}

/* Simple CashAddr to script converter */
int cashaddr_to_script(const char *addr, uint8_t *script)
{
    uint8_t hash[CASHADDR_HASH_MAX];
    size_t hash_len = 0;
    bool is_p2sh;

    if (!cashaddr_decode_simple(addr, hash, &hash_len, &is_p2sh)) {
        LOGWARNING("Failed to decode CashAddr");
        return 0;
    }

    if (is_p2sh && hash_len == 32)
        return hash256_to_p2sh32_script(script, hash);
    if (hash_len != 20)
        return 0;
    if (is_p2sh)
        return hash160_to_p2sh_script(script, hash);
    return hash160_to_p2pkh_script(script, hash);
}
