#include "LanHubCrypto.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../Base58.h"
#include "../Bech32.h"
#include "../SECP256k1.h"
#include "../hash/sha256.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include <openssl/evp.h>
#include <openssl/rand.h>
#endif

namespace {

const char kBech32Charset[] = "qpzry9x8gf2tvdw0s3jn54khce6mua7l";
const unsigned int kBech32Generators[5] = {
	0x3B6A57B2u, 0x26508E6Du, 0x1EA119FAu, 0x3D4233DDu, 0x2A1462B3u
};

unsigned int bech32Polymod(const std::vector<int>& values) {
	unsigned int chk = 1;
	for (std::size_t i = 0; i < values.size(); ++i) {
		unsigned int top = chk >> 25;
		chk = ((chk & 0x1FFFFFFu) << 5) ^ (unsigned int)values[i];
		for (int j = 0; j < 5; ++j) {
			if ((top >> j) & 1u) chk ^= kBech32Generators[j];
		}
	}
	return chk;
}

std::vector<int> bech32HrpExpand(const std::string& hrp) {
	std::vector<int> ret;
	ret.reserve(hrp.size() * 2 + 1);
	for (std::size_t i = 0; i < hrp.size(); ++i) ret.push_back(((unsigned char)hrp[i]) >> 5);
	ret.push_back(0);
	for (std::size_t i = 0; i < hrp.size(); ++i) ret.push_back(((unsigned char)hrp[i]) & 31);
	return ret;
}

std::vector<int> bech32Checksum(const std::string& hrp, const std::vector<int>& data) {
	std::vector<int> values = bech32HrpExpand(hrp);
	values.insert(values.end(), data.begin(), data.end());
	for (int i = 0; i < 6; ++i) values.push_back(0);
	unsigned int polymod = bech32Polymod(values) ^ 1u;
	std::vector<int> ret;
	for (int i = 0; i < 6; ++i) ret.push_back((int)((polymod >> (5 * (5 - i))) & 31u));
	return ret;
}

bool convertBits(const std::vector<int>& data, int fromBits, int toBits, bool pad,
	std::vector<int>& out) {
	int acc = 0;
	int bits = 0;
	int maxv = (1 << toBits) - 1;
	int maxAcc = (1 << (fromBits + toBits - 1)) - 1;
	out.clear();
	for (std::size_t i = 0; i < data.size(); ++i) {
		int value = data[i];
		if (value < 0 || (value >> fromBits) != 0) return false;
		acc = ((acc << fromBits) | value) & maxAcc;
		bits += fromBits;
		while (bits >= toBits) {
			bits -= toBits;
			out.push_back((acc >> bits) & maxv);
		}
	}
	if (pad) {
		if (bits) out.push_back((acc << (toBits - bits)) & maxv);
	} else if (bits >= fromBits || ((acc << (toBits - bits)) & maxv)) {
		return false;
	}
	return true;
}

std::string bech32Encode(const std::string& hrp, const std::string& payload) {
	std::vector<int> data8;
	for (std::size_t i = 0; i < payload.size(); ++i) data8.push_back((unsigned char)payload[i]);
	std::vector<int> data5;
	if (!convertBits(data8, 8, 5, true, data5)) return std::string();
	std::vector<int> checksum = bech32Checksum(hrp, data5);
	std::string out = hrp + "1";
	for (std::size_t i = 0; i < data5.size(); ++i) out.push_back(kBech32Charset[data5[i]]);
	for (std::size_t i = 0; i < checksum.size(); ++i) out.push_back(kBech32Charset[checksum[i]]);
	return out;
}

bool bech32Decode(const std::string& input, std::string& hrpOut, std::string& payloadOut) {
	if (input.size() < 8) return false;
	bool hasLower = false;
	bool hasUpper = false;
	std::string s;
	s.reserve(input.size());
	for (std::size_t i = 0; i < input.size(); ++i) {
		unsigned char c = (unsigned char)input[i];
		if (c < 33 || c > 126) return false;
		if (c >= 'a' && c <= 'z') hasLower = true;
		if (c >= 'A' && c <= 'Z') hasUpper = true;
		s.push_back((char)((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
	}
	if (hasLower && hasUpper) return false;

	std::size_t sep = s.rfind('1');
	if (sep == std::string::npos || sep < 1 || sep + 7 > s.size()) return false;

	std::string hrp = s.substr(0, sep);
	std::vector<int> data;
	for (std::size_t i = sep + 1; i < s.size(); ++i) {
		const char* p = std::strchr(kBech32Charset, s[i]);
		if (p == NULL) return false;
		data.push_back((int)(p - kBech32Charset));
	}

	std::vector<int> values = bech32HrpExpand(hrp);
	values.insert(values.end(), data.begin(), data.end());
	if (bech32Polymod(values) != 1u) return false;

	std::vector<int> payload5(data.begin(), data.end() - 6);
	std::vector<int> payload8;
	if (!convertBits(payload5, 5, 8, false, payload8)) return false;

	payloadOut.clear();
	for (std::size_t i = 0; i < payload8.size(); ++i) payloadOut.push_back((char)payload8[i]);
	hrpOut = hrp;
	return true;
}

std::string toLowerAscii(const std::string& s) {
	std::string out = s;
	for (std::size_t i = 0; i < out.size(); ++i) {
		if (out[i] >= 'A' && out[i] <= 'Z') out[i] = (char)(out[i] - 'A' + 'a');
	}
	return out;
}

std::string bytesFromHexUnchecked(const std::string& hex) {
	std::string out;
	out.resize(hex.size() / 2);
	for (std::size_t i = 0; i < out.size(); ++i) {
		int hi = 0;
		int lo = 0;
		char a = hex[2 * i];
		char b = hex[2 * i + 1];
		hi = (a >= '0' && a <= '9') ? a - '0' : (a | 32) - 'a' + 10;
		lo = (b >= '0' && b <= '9') ? b - '0' : (b | 32) - 'a' + 10;
		out[i] = (char)((hi << 4) | lo);
	}
	return out;
}

#ifdef _WIN32
bool aesGcm(bool encrypt, const std::string& key32, const std::string& nonce12,
	const std::string& aad, const std::string& input, std::string& output, std::string& err) {
	if (key32.size() != 32) { err = "AES key must be 32 bytes"; return false; }
	if (nonce12.size() != 12) { err = "AES-GCM nonce must be 12 bytes"; return false; }

	BCRYPT_ALG_HANDLE alg = NULL;
	BCRYPT_KEY_HANDLE key = NULL;
	bool ok = false;
	unsigned char tag[16];
	std::string cipher;
	std::string plain;

	NTSTATUS st = BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, NULL, 0);
	if (st < 0) { err = "BCryptOpenAlgorithmProvider failed"; goto done; }
	st = BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_GCM,
		sizeof(BCRYPT_CHAIN_MODE_GCM), 0);
	if (st < 0) { err = "BCryptSetProperty(GCM) failed"; goto done; }
	st = BCryptGenerateSymmetricKey(alg, &key, NULL, 0, (PUCHAR)key32.data(), (ULONG)key32.size(), 0);
	if (st < 0) { err = "BCryptGenerateSymmetricKey failed"; goto done; }

	if (encrypt) {
		BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
		BCRYPT_INIT_AUTH_MODE_INFO(info);
		info.pbNonce = (PUCHAR)nonce12.data();
		info.cbNonce = (ULONG)nonce12.size();
		info.pbAuthData = aad.empty() ? NULL : (PUCHAR)aad.data();
		info.cbAuthData = (ULONG)aad.size();
		info.pbTag = tag;
		info.cbTag = sizeof(tag);
		info.pbMacContext = NULL;
		info.cbMacContext = 0;

		cipher.resize(input.size());
		ULONG outLen = 0;
		st = BCryptEncrypt(key, (PUCHAR)(input.empty() ? NULL : input.data()), (ULONG)input.size(),
			&info, NULL, 0, cipher.empty() ? NULL : (PUCHAR)&cipher[0], (ULONG)cipher.size(),
			&outLen, 0);
		if (st < 0) { err = "BCryptEncrypt(GCM) failed"; goto done; }
		cipher.resize(outLen);
		cipher.append((const char*)tag, sizeof(tag));
		output = cipher;
		ok = true;
	} else {
		if (input.size() < 16) { err = "ciphertext too short (missing GCM tag)"; goto done; }
		const std::size_t ctLen = input.size() - 16;
		std::memcpy(tag, input.data() + ctLen, 16);

		BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
		BCRYPT_INIT_AUTH_MODE_INFO(info);
		info.pbNonce = (PUCHAR)nonce12.data();
		info.cbNonce = (ULONG)nonce12.size();
		info.pbAuthData = aad.empty() ? NULL : (PUCHAR)aad.data();
		info.cbAuthData = (ULONG)aad.size();
		info.pbTag = tag;
		info.cbTag = sizeof(tag);
		info.pbMacContext = NULL;
		info.cbMacContext = 0;

		plain.resize(ctLen);
		ULONG outLen = 0;
		st = BCryptDecrypt(key, (PUCHAR)(ctLen == 0 ? NULL : input.data()), (ULONG)ctLen,
			&info, NULL, 0, plain.empty() ? NULL : (PUCHAR)&plain[0], (ULONG)plain.size(),
			&outLen, 0);
		if (st < 0) { err = "AES-GCM tag check failed (wrong key / tampered / not for this key)"; goto done; }
		plain.resize(outLen);
		output = plain;
		ok = true;
	}

done:
	if (key) BCryptDestroyKey(key);
	if (alg) BCryptCloseAlgorithmProvider(alg, 0);
	return ok;
}
#else
bool aesGcm(bool encrypt, const std::string& key32, const std::string& nonce12,
	const std::string& aad, const std::string& input, std::string& output, std::string& err) {
	if (key32.size() != 32) { err = "AES key must be 32 bytes"; return false; }
	if (nonce12.size() != 12) { err = "AES-GCM nonce must be 12 bytes"; return false; }

	EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
	if (!ctx) { err = "EVP_CIPHER_CTX_new failed"; return false; }
	bool ok = false;
	std::string out;
	out.resize(input.size() + 16);
	int len = 0;
	int total = 0;

	if (encrypt) {
		if (EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) != 1) goto done;
		if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, (int)nonce12.size(), NULL) != 1) goto done;
		if (EVP_EncryptInit_ex(ctx, NULL, NULL, (const unsigned char*)key32.data(),
			(const unsigned char*)nonce12.data()) != 1) goto done;
		if (!aad.empty() &&
			EVP_EncryptUpdate(ctx, NULL, &len, (const unsigned char*)aad.data(), (int)aad.size()) != 1) goto done;
		if (!input.empty() &&
			EVP_EncryptUpdate(ctx, (unsigned char*)&out[0], &len,
				(const unsigned char*)input.data(), (int)input.size()) != 1) goto done;
		total = len;
		if (EVP_EncryptFinal_ex(ctx, (unsigned char*)&out[0] + total, &len) != 1) goto done;
		total += len;
		out.resize(total + 16);
		if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, &out[total]) != 1) goto done;
		out.resize(total + 16);
		output = out;
		ok = true;
	} else {
		if (input.size() < 16) { err = "ciphertext too short (missing GCM tag)"; goto done; }
		const std::size_t ctLen = input.size() - 16;
		if (EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) != 1) goto done;
		if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, (int)nonce12.size(), NULL) != 1) goto done;
		if (EVP_DecryptInit_ex(ctx, NULL, NULL, (const unsigned char*)key32.data(),
			(const unsigned char*)nonce12.data()) != 1) goto done;
		if (!aad.empty() &&
			EVP_DecryptUpdate(ctx, NULL, &len, (const unsigned char*)aad.data(), (int)aad.size()) != 1) goto done;
		if (ctLen > 0 &&
			EVP_DecryptUpdate(ctx, (unsigned char*)&out[0], &len,
				(const unsigned char*)input.data(), (int)ctLen) != 1) goto done;
		total = len;
		if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16,
			(void*)(input.data() + ctLen)) != 1) goto done;
		if (EVP_DecryptFinal_ex(ctx, (unsigned char*)&out[0] + total, &len) != 1) {
			err = "AES-GCM tag check failed (wrong key / tampered / not for this key)";
			goto done;
		}
		total += len;
		out.resize(total);
		output = out;
		ok = true;
	}

done:
	EVP_CIPHER_CTX_free(ctx);
	return ok;
}
#endif

bool validScalar(Secp256K1* secp, Int& k) {
	return !k.IsZero() && !k.IsGreaterOrEqual(&secp->order);
}

// Returns true and fills `peer` with the even-Y lift (0x02 || x) of an x-only key.
bool parsePeerX(Secp256K1* secp, const std::string& xHex, Point& peer, std::string& err) {
	if (!LanHubCrypto::isHex(xHex, 32)) {
		err = "peer public key must be 32-byte hex";
		return false;
	}
	std::string bytes = bytesFromHexUnchecked(xHex);

	Int P;
	P.SetBase16((char*)"FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEFFFFFC2F");
	Int x;
	x.Set32Bytes((unsigned char*)bytes.data());
	if (x.IsZero() || x.IsGreaterOrEqual(&P)) {
		err = "peer public key x is not a valid field element";
		return false;
	}

	Int x2;
	Int x3;
	Int y2;
	x2.ModSquareK1(&x);
	x3.ModMulK1(&x2, &x);
	y2.Set(&x3);
	y2.ModAdd(7);
	if (!y2.HasSqrt()) {
		err = "peer public key is not on secp256k1";
		return false;
	}

	bool compressed = false;
	std::string compressedHex = "02" + toLowerAscii(xHex);
	peer = secp->ParsePublicKeyHex(compressedHex, compressed);
	if (peer.y.IsZero()) {
		err = "peer public key is degenerate (y=0)";
		return false;
	}
	return true;
}

} // namespace

LanHubCrypto::LanHubCrypto(Secp256K1* secp) : secp_(secp) {}

std::string LanHubCrypto::toHex(const unsigned char* data, std::size_t len) {
	static const char* digits = "0123456789abcdef";
	std::string out;
	out.resize(len * 2);
	for (std::size_t i = 0; i < len; ++i) {
		out[2 * i] = digits[(data[i] >> 4) & 0x0F];
		out[2 * i + 1] = digits[data[i] & 0x0F];
	}
	return out;
}

std::string LanHubCrypto::toHex(const std::string& bytes) {
	return toHex((const unsigned char*)bytes.data(), bytes.size());
}

bool LanHubCrypto::isHex(const std::string& s, std::size_t exactBytes) {
	if (s.size() % 2 != 0) return false;
	if (exactBytes != 0 && s.size() != exactBytes * 2) return false;
	for (std::size_t i = 0; i < s.size(); ++i) {
		char c = s[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
	}
	return true;
}

bool LanHubCrypto::fromHex(const std::string& hex, std::string& out, std::string& err) {
	if (!isHex(hex)) {
		err = "invalid hex string";
		return false;
	}
	out = bytesFromHexUnchecked(hex);
	return true;
}

std::string LanHubCrypto::sha256Hex(const std::string& bytes) {
	std::string digest(32, '\0');
	const void* p = bytes.empty() ? (const void*)"" : (const void*)bytes.data();
	sha256((uint8_t*)p, (int)bytes.size(), (uint8_t*)&digest[0]);
	return toHex(digest);
}

bool LanHubCrypto::sha256Raw(const std::string& bytes, std::string& out32) {
	out32.assign(32, '\0');
	const void* p = bytes.empty() ? (const void*)"" : (const void*)bytes.data();
	sha256((uint8_t*)p, (int)bytes.size(), (uint8_t*)&out32[0]);
	return true;
}

bool LanHubCrypto::randomBytes(std::size_t n, std::string& out) {
	out.assign(n, '\0');
#ifdef _WIN32
	NTSTATUS st = BCryptGenRandom(NULL, (PUCHAR)(out.empty() ? NULL : &out[0]), (ULONG)n,
		BCRYPT_USE_SYSTEM_PREFERRED_RNG);
	return st >= 0;
#else
	return RAND_bytes((unsigned char*)(out.empty() ? NULL : &out[0]), (int)n) == 1;
#endif
}

bool LanHubCrypto::normalizePubkey(const std::string& in, std::string& outHex, std::string& err) {
	std::string s = in;
	while (!s.empty() && (s[0] == ' ' || s[0] == '\t' || s[0] == '\r' || s[0] == '\n')) s.erase(0, 1);
	while (!s.empty() && (s[s.size() - 1] == ' ' || s[s.size() - 1] == '\t' ||
		s[s.size() - 1] == '\r' || s[s.size() - 1] == '\n')) s.erase(s.size() - 1);
	if (s.empty()) {
		err = "pubkey is empty";
		return false;
	}
	if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s = s.substr(2);
	if (s.size() == 64 && isHex(s)) {
		outHex = toLowerAscii(s);
		return true;
	}
	if (s.size() > 4 && toLowerAscii(s.substr(0, 5)) == "npub1") {
		std::string hrp;
		std::string payload;
		if (!bech32Decode(s, hrp, payload) || hrp != "npub") {
			err = "npub checksum/hrp is invalid";
			return false;
		}
		if (payload.size() != 32) {
			err = "npub payload must be 32 bytes";
			return false;
		}
		outHex = toHex(payload);
		return true;
	}
	err = "pubkey must be 64-hex or npub1...";
	return false;
}

bool LanHubCrypto::decodeSecret(const std::string& in, std::string& outHex, std::string& err) {
	std::string s = in;
	while (!s.empty() && (s[0] == ' ' || s[0] == '\t' || s[0] == '\r' || s[0] == '\n')) s.erase(0, 1);
	while (!s.empty() && (s[s.size() - 1] == ' ' || s[s.size() - 1] == '\t' ||
		s[s.size() - 1] == '\r' || s[s.size() - 1] == '\n')) s.erase(s.size() - 1);
	if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s = s.substr(2);
	if (s.size() == 64 && isHex(s)) {
		outHex = toLowerAscii(s);
		return true;
	}
	if (s.size() > 4 && toLowerAscii(s.substr(0, 5)) == "nsec1") {
		std::string hrp;
		std::string payload;
		if (!bech32Decode(s, hrp, payload) || hrp != "nsec") {
			err = "nsec checksum/hrp is invalid";
			return false;
		}
		if (payload.size() != 32) {
			err = "nsec payload must be 32 bytes";
			return false;
		}
		outHex = toHex(payload);
		return true;
	}
	err = "client private key must be 64-hex or nsec1...";
	return false;
}

std::string LanHubCrypto::npubEncode(const std::string& pubHex) {
	if (!isHex(pubHex, 32)) return std::string();
	return bech32Encode("npub", bytesFromHexUnchecked(pubHex));
}

std::string LanHubCrypto::pubkeyFromSecret(Secp256K1* secp, const std::string& secretHex) {
	if (secp == NULL || !isHex(secretHex, 32)) return std::string();
	std::string bytes = bytesFromHexUnchecked(secretHex);
	Int secret;
	secret.Set32Bytes((unsigned char*)bytes.data());
	if (!validScalar(secp, secret)) return std::string();
	Point p = secp->ComputePublicKey(&secret);
	p.Reduce();
	std::string hex = toLowerAscii(p.x.GetBase16());
	while (hex.size() < 64) hex = "0" + hex;
	return hex;
}

bool LanHubCrypto::ecdhSharedX(Secp256K1* secp, const std::string& secretHex,
	const std::string& peerXHex, std::string& sharedX, std::string& err) {
	if (secp == NULL) { err = "secp256k1 not initialized"; return false; }
	if (!isHex(secretHex, 32)) { err = "secret key must be 32-byte hex"; return false; }

	std::string secretBytes = bytesFromHexUnchecked(secretHex);
	Int k;
	k.Set32Bytes((unsigned char*)secretBytes.data());
	if (!validScalar(secp, k)) { err = "secret key is out of range"; return false; }

	Point peer;
	if (!parsePeerX(secp, peerXHex, peer, err)) return false;

	// Double-and-add over the repo's Jacobian point arithmetic.  Starting with
	// R = P (the most significant set bit) keeps R away from the point at
	// infinity: for k in [1, n-1] every processed prefix is < n and >= 1.
	int topByte = -1;
	int topBit = -1;
	for (int i = 31; i >= 0; --i) {
		unsigned char b = k.GetByte(i);
		if (b != 0) {
			topByte = i;
			for (int bit = 7; bit >= 0; --bit) {
				if (b & (1u << bit)) { topBit = bit; break; }
			}
			break;
		}
	}
	if (topByte < 0) { err = "secret key is zero"; return false; }

	Point R = peer;
	for (int i = topByte; i >= 0; --i) {
		int startBit = (i == topByte) ? topBit - 1 : 7;
		unsigned char b = k.GetByte(i);
		for (int bit = startBit; bit >= 0; --bit) {
			R = secp->Double(R);
			if (b & (1u << bit)) R = secp->Add(R, peer);
		}
	}
	R.Reduce();

	if (R.x.IsZero() && R.y.IsZero()) { err = "ECDH produced the point at infinity"; return false; }
	unsigned char x[32];
	R.x.Get32Bytes(x);
	sharedX.assign((const char*)x, 32);
	return true;
}

bool LanHubCrypto::staticKey(Secp256K1* secp, const std::string& secretHex,
	const std::string& peerXHex, std::string& key32, std::string& err) {
	std::string shared;
	if (!ecdhSharedX(secp, secretHex, peerXHex, shared, err)) return false;
	sha256Raw(shared, key32);
	return true;
}

bool LanHubCrypto::aesGcmEncrypt(const std::string& key32, const std::string& nonce12,
	const std::string& aad, const std::string& plaintext,
	std::string& ciphertextWithTag, std::string& err) {
	return aesGcm(true, key32, nonce12, aad, plaintext, ciphertextWithTag, err);
}

bool LanHubCrypto::aesGcmDecrypt(const std::string& key32, const std::string& nonce12,
	const std::string& aad, const std::string& ciphertextWithTag,
	std::string& plaintext, std::string& err) {
	return aesGcm(false, key32, nonce12, aad, ciphertextWithTag, plaintext, err);
}

bool LanHubCrypto::decryptAuth(const std::string& secretHex, const std::string& clientPubHex,
	const std::string& ephemeralXHex, const std::string& nonceHex,
	const std::string& ciphertextHex, std::string& plaintext, std::string& err) {
	std::string shared;
	if (!ecdhSharedX(secp_, secretHex, ephemeralXHex, shared, err)) return false;

	std::string key;
	sha256Raw(shared, key);

	std::string nonce;
	std::string ct;
	std::string aad;
	if (!fromHex(nonceHex, nonce, err) || nonce.size() != 12) {
		err = "envelope nonce must be 12 bytes";
		return false;
	}
	if (!fromHex(ciphertextHex, ct, err)) return false;
	if (!fromHex(clientPubHex, aad, err) || aad.size() != 32) {
		err = "client pubkey must be 32 bytes";
		return false;
	}
	return aesGcm(false, key, nonce, aad, ct, plaintext, err);
}

bool LanHubCrypto::encryptStatic(const std::string& pairKey32, const std::string& aadPubHex,
	const std::string& plaintext, std::string& nonceHex,
	std::string& ciphertextHex, std::string& err) {
	std::string aad;
	if (!fromHex(aadPubHex, aad, err) || aad.size() != 32) {
		err = "aad pubkey must be 32 bytes";
		return false;
	}
	std::string nonce;
	if (!randomBytes(12, nonce)) { err = "failed to generate random nonce"; return false; }
	std::string ct;
	if (!aesGcm(true, pairKey32, nonce, aad, plaintext, ct, err)) return false;
	nonceHex = toHex(nonce);
	ciphertextHex = toHex(ct);
	return true;
}

bool LanHubCrypto::decryptStatic(const std::string& pairKey32, const std::string& aadPubHex,
	const std::string& nonceHex, const std::string& ciphertextHex,
	std::string& plaintext, std::string& err) {
	std::string nonce;
	std::string ct;
	std::string aad;
	if (!fromHex(nonceHex, nonce, err) || nonce.size() != 12) {
		err = "envelope nonce must be 12 bytes";
		return false;
	}
	if (!fromHex(ciphertextHex, ct, err)) return false;
	if (!fromHex(aadPubHex, aad, err) || aad.size() != 32) {
		err = "aad pubkey must be 32 bytes";
		return false;
	}
	return aesGcm(false, pairKey32, nonce, aad, ct, plaintext, err);
}

std::string LanHubCrypto::p2pkhFromHash160(const std::string& hash160Hex) {
	if (!isHex(hash160Hex, 20)) return std::string();
	std::vector<unsigned char> payload;
	payload.push_back(0x00);
	std::string raw = bytesFromHexUnchecked(hash160Hex);
	for (std::size_t i = 0; i < raw.size(); ++i) payload.push_back((unsigned char)raw[i]);

	unsigned char h1[32];
	unsigned char h2[32];
	sha256((uint8_t*)payload.data(), (int)payload.size(), h1);
	sha256(h1, 32, h2);
	for (int i = 0; i < 4; ++i) payload.push_back(h2[i]);
	return EncodeBase58(payload);
}

bool LanHubCrypto::hash160FromAddress(const std::string& address, std::string& hash160Hex,
	std::string& error) {
	hash160Hex.clear();
	error.clear();
	if (address.empty()) {
		error = "empty address";
		return false;
	}

	if (address[0] == '1' || address[0] == '3') {
		std::vector<unsigned char> raw;
		if (!DecodeBase58(address, raw) || raw.size() != 25) {
			error = "invalid base58 address";
			return false;
		}
		unsigned char h1[32];
		unsigned char h2[32];
		sha256((uint8_t*)raw.data(), 21, h1);
		sha256(h1, 32, h2);
		for (int i = 0; i < 4; ++i) {
			if (raw[21 + i] != h2[i]) {
				error = "bad base58 checksum";
				return false;
			}
		}
		if (address[0] == '3') {
			error = "P2SH targets are not pubkey-hash targets";
			return false;
		}
		hash160Hex = toHex(&raw[1], 20);
		return true;
	}

	std::string lower = toLowerAscii(address);
	if (lower.size() > 3 && lower.compare(0, 3, "bc1") == 0) {
		int witver = -1;
		uint8_t prog[40];
		std::size_t progLen = 0;
		if (!segwit_addr_decode(&witver, prog, &progLen, "bc", lower.c_str())) {
			error = "invalid bech32 address";
			return false;
		}
		if (witver == 0 && progLen == 20) {
			hash160Hex = toHex(prog, progLen);
			return true;
		}
		error = "unsupported bech32 type (need P2WPKH bc1q...)";
		return false;
	}

	error = "unsupported address format";
	return false;
}
