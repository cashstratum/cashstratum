/*
 * Simplified CashAddr codec for Bitcoin Cash
 * Focused on the hash a payout script needs, and on rendering one back
 */

#ifndef CASHADDR_SIMPLE_H
#define CASHADDR_SIMPLE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Largest hash a supported CashAddr carries: 32 bytes, a P2SH32 address.
 * Every buffer passed to cashaddr_decode_checked() must hold this many. */
#define CASHADDR_HASH_MAX 32

/* Length of a bare (prefixless) CashAddr for each supported hash size: the
 * version byte plus hash in 5-bit groups, plus 8 checksum characters.
 * 21 bytes -> 34 + 8, 33 bytes -> 53 + 8. */
#define CASHADDR_BARE_LEN_HASH160 42
#define CASHADDR_BARE_LEN_HASH256 61

/* Decode a CashAddr, verifying its checksum and network prefix, and extract
 * its hash. expected_prefix is e.g. "bitcoincash", "bchtest" or "bchreg".
 *
 * A prefixed address ("foo:payload") is rejected unless "foo" matches
 * expected_prefix (case-insensitively). A prefixless address is checksummed
 * directly against expected_prefix -- since the prefix participates in the
 * CashAddr checksum, an address meant for another network fails to
 * checksum-validate and is rejected.
 *
 * The address (prefix + payload together) must be either all-lowercase or
 * all-uppercase; mixed case is rejected.
 *
 * Exactly three kinds of address are accepted, and the version byte's size
 * bits must agree with the payload length:
 *   P2PKH with a 20-byte hash   (version 0x00)
 *   P2SH  with a 20-byte hash   (version 0x08)
 *   P2SH  with a 32-byte hash   (version 0x0b, "P2SH32")
 * Everything else is rejected, including a 32-byte P2PKH, which no wallet
 * can spend, and any other hash size.
 *
 * hash must hold CASHADDR_HASH_MAX bytes. Returns true and fills hash,
 * *hash_len (20 or 32) and *is_p2sh only on a fully valid address. */
bool cashaddr_decode_checked(const char *addr, const char *expected_prefix,
			     uint8_t *hash, size_t *hash_len, bool *is_p2sh);

/* cashaddr_decode_checked(), also reporting through *unsupported (may be
 * NULL) whether the address was refused only because its type/size pair is
 * not one of the three accepted. The checksum, prefix and case were valid
 * in that case. False for every other failure. */
bool cashaddr_decode_checked_ex(const char *addr, const char *expected_prefix,
				uint8_t *hash, size_t *hash_len, bool *is_p2sh,
				bool *unsupported);

/* cashaddr_decode_checked() against the mainnet "bitcoincash" prefix. */
bool cashaddr_decode_simple(const char *addr, uint8_t *hash, size_t *hash_len,
			    bool *is_p2sh);

/* Encode one of the three accepted kinds of address as "prefix:payload" in
 * lowercase. hash_len must be 20, or 32 with is_p2sh. Returns false, writing
 * nothing usable, on an unsupported kind or if out is too small. */
bool cashaddr_encode(char *out, size_t outlen, const char *prefix, bool is_p2sh,
		     const uint8_t *hash, size_t hash_len);

/* Convert hash160 to P2PKH script (25 bytes) */
int hash160_to_p2pkh_script(uint8_t *script, const uint8_t *hash160);

/* Convert hash160 to P2SH script (23 bytes) */
int hash160_to_p2sh_script(uint8_t *script, const uint8_t *hash160);

/* Convert a 32-byte script hash to a P2SH32 script (35 bytes):
 * OP_HASH256 <32 bytes> OP_EQUAL */
int hash256_to_p2sh32_script(uint8_t *script, const uint8_t *hash256);

/* Direct CashAddr to script conversion against the mainnet prefix. script
 * must hold 35 bytes. Returns the script length, or 0 on an invalid address. */
int cashaddr_to_script(const char *addr, uint8_t *script);

#endif /* CASHADDR_SIMPLE_H */
