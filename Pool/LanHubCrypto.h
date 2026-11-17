// lanhub crypto primitives: NIP-19 bech32 (npub/nsec), secp256k1 ECDH,
// AES-256-GCM and the two lanhub envelopes (v1 ECIES auth, v2 static channel).
//
// This mirrors, byte for byte, the Python reference implementation used by the
// hub (backend/app/{nostr,envelope}.py) and by refs/vanity_worker.py:
//
//   shared = x( ECDH(secret, even-lift(peer x-only)) )        (32 bytes)
//   key    = SHA-256(shared)
//   AES-256-GCM, 12 byte nonce, 16 byte tag appended, aad = sender pubkey (32B)
//
// The only exotic part is the arbitrary-point scalar multiplication: the repo's
// Secp256K1 class exposes G-table multiplication (ComputePublicKey) but not
// d*P for an arbitrary P.  A plain double-and-add over Secp256K1::Double/Add is
// enough here (ECDH happens a handful of times per connection, not per key).
//
// Windows uses the OS primitives (BCrypt) so the client keeps building with
// nothing but MSVC + CUDA; POSIX builds fall back to OpenSSL, which the
// Makefile already links.

#ifndef LANHUB_CRYPTO_H
#define LANHUB_CRYPTO_H

#include <cstddef>
#include <cstdint>
#include <string>

class Secp256K1;

class LanHubCrypto {
public:
	explicit LanHubCrypto(Secp256K1* secp);

	// ---- hex / hash / random helpers ----
	static std::string toHex(const unsigned char* data, std::size_t len);
	static std::string toHex(const std::string& bytes);
	static bool fromHex(const std::string& hex, std::string& out, std::string& err);
	static bool isHex(const std::string& s, std::size_t exactBytes = 0);
	static std::string sha256Hex(const std::string& bytes);
	static bool sha256Raw(const std::string& bytes, std::string& out32);
	static bool randomBytes(std::size_t n, std::string& out);

	// ---- NIP-19 / pubkeys ----
	// Accepts 64-hex or npub1...; outputs lowercase 64-hex x-only pubkey.
	static bool normalizePubkey(const std::string& in, std::string& outHex, std::string& err);
	// Accepts 64-hex or nsec1...; outputs lowercase 64-hex secret key.
	static bool decodeSecret(const std::string& in, std::string& outHex, std::string& err);
	static std::string npubEncode(const std::string& pubHex);
	// x-only pubkey (64-hex) derived from a 32-byte secret via the repo secp256k1.
	static std::string pubkeyFromSecret(Secp256K1* secp, const std::string& secretHex);

	// ---- ECDH / AEAD ----
	static bool ecdhSharedX(Secp256K1* secp, const std::string& secretHex,
		const std::string& peerXHex, std::string& sharedX, std::string& err);
	static bool staticKey(Secp256K1* secp, const std::string& secretHex,
		const std::string& peerXHex, std::string& key32, std::string& err);
	static bool aesGcmEncrypt(const std::string& key32, const std::string& nonce12,
		const std::string& aad, const std::string& plaintext,
		std::string& ciphertextWithTag, std::string& err);
	static bool aesGcmDecrypt(const std::string& key32, const std::string& nonce12,
		const std::string& aad, const std::string& ciphertextWithTag,
		std::string& plaintext, std::string& err);

	// ---- envelopes ----
	// v1 ECIES: decrypt the hub -> client auth response.  aad = client pubkey.
	bool decryptAuth(const std::string& secretHex, const std::string& clientPubHex,
		const std::string& ephemeralXHex, const std::string& nonceHex,
		const std::string& ciphertextHex, std::string& plaintext, std::string& err);

	// v2 static channel.  aadPubHex is the *sender* x-only pubkey (client for
	// requests, hub for responses).
	static bool encryptStatic(const std::string& pairKey32, const std::string& aadPubHex,
		const std::string& plaintext, std::string& nonceHex,
		std::string& ciphertextHex, std::string& err);
	static bool decryptStatic(const std::string& pairKey32, const std::string& aadPubHex,
		const std::string& nonceHex, const std::string& ciphertextHex,
		std::string& plaintext, std::string& err);

	// ---- bitcoin address helpers ----
	// hash160 (40-hex) -> legacy P2PKH base58check address.  Used to feed the
	// existing VanitySearch address engine with the pow proof_hash160s it gets
	// from the hub (the engine compares hash160 values internally).
	static std::string p2pkhFromHash160(const std::string& hash160Hex);
	// Decode a P2PKH ('1...') or P2WPKH ('bc1q...', 20-byte program) target into
	// its 20-byte hash160.  P2SH/taproot are rejected (not pubkey-hash targets).
	static bool hash160FromAddress(const std::string& address, std::string& hash160Hex,
		std::string& error);

private:
	Secp256K1* secp_;
};

#endif // LANHUB_CRYPTO_H
