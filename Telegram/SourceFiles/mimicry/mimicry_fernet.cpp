/*
This file is part of Mimicry,
a Telegram Desktop modification.

Fernet symmetric encryption using OpenSSL.
Spec: https://github.com/fernet/spec/blob/master/Spec.md

Token format (binary):
  Version (1 byte, 0x80) || Timestamp (8 bytes, big-endian) ||
  IV (16 bytes) || Ciphertext (AES-128-CBC, PKCS7 padded) ||
  HMAC-SHA256 (32 bytes, over Version||Timestamp||IV||Ciphertext)

Key: url-safe base64 of 32 bytes. First 16 = signing key, last 16 = encryption key.
*/
#include "mimicry/mimicry_fernet.h"

#include "base/openssl_help.h"
#include <QtCore/QDateTime>
#include <QtCore/QRandomGenerator>

namespace Mimicry {
namespace Fernet {
namespace {

constexpr int kSignKeyLen = 16;
constexpr int kEncKeyLen = 16;
constexpr int kIVLen = 16;
constexpr int kHMACLen = 32;
constexpr int kHeaderLen = 1 + 8 + kIVLen; // version + timestamp + IV
constexpr uint8_t kVersion = 0x80;

struct Keys {
	QByteArray sign; // 16 bytes
	QByteArray enc;  // 16 bytes
	bool valid = false;
};

Keys ParseKey(const QByteArray &key) {
	auto raw = QByteArray::fromBase64(key, QByteArray::Base64UrlEncoding);
	if (raw.size() != 32) {
		return {};
	}
	Keys k;
	k.sign = raw.left(kSignKeyLen);
	k.enc = raw.right(kEncKeyLen);
	k.valid = true;
	return k;
}

QByteArray PKCS7Pad(const QByteArray &data) {
	const int blockSize = 16;
	const int padLen = blockSize - (data.size() % blockSize);
	return data + QByteArray(padLen, static_cast<char>(padLen));
}

QByteArray PKCS7Unpad(const QByteArray &data) {
	if (data.isEmpty()) return {};
	const int padLen = static_cast<uint8_t>(data.back());
	if (padLen < 1 || padLen > 16 || padLen > data.size()) return {};
	for (int i = data.size() - padLen; i < data.size(); ++i) {
		if (static_cast<uint8_t>(data[i]) != padLen) return {};
	}
	return data.left(data.size() - padLen);
}

QByteArray AES128CBC_Encrypt(const QByteArray &key, const QByteArray &iv, const QByteArray &plaintext) {
	auto *ctx = EVP_CIPHER_CTX_new();
	if (!ctx) return {};

	const auto padded = PKCS7Pad(plaintext);
	QByteArray out(padded.size() + 16, Qt::Uninitialized);
	int outLen = 0, finalLen = 0;

	EVP_EncryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr,
		reinterpret_cast<const unsigned char*>(key.constData()),
		reinterpret_cast<const unsigned char*>(iv.constData()));
	EVP_CIPHER_CTX_set_padding(ctx, 0); // we handle PKCS7 ourselves

	EVP_EncryptUpdate(ctx,
		reinterpret_cast<unsigned char*>(out.data()), &outLen,
		reinterpret_cast<const unsigned char*>(padded.constData()), padded.size());
	EVP_EncryptFinal_ex(ctx,
		reinterpret_cast<unsigned char*>(out.data()) + outLen, &finalLen);

	EVP_CIPHER_CTX_free(ctx);
	out.resize(outLen + finalLen);
	return out;
}

QByteArray AES128CBC_Decrypt(const QByteArray &key, const QByteArray &iv, const QByteArray &ciphertext) {
	auto *ctx = EVP_CIPHER_CTX_new();
	if (!ctx) return {};

	QByteArray out(ciphertext.size() + 16, Qt::Uninitialized);
	int outLen = 0, finalLen = 0;

	EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr,
		reinterpret_cast<const unsigned char*>(key.constData()),
		reinterpret_cast<const unsigned char*>(iv.constData()));
	EVP_CIPHER_CTX_set_padding(ctx, 0);

	EVP_DecryptUpdate(ctx,
		reinterpret_cast<unsigned char*>(out.data()), &outLen,
		reinterpret_cast<const unsigned char*>(ciphertext.constData()), ciphertext.size());
	EVP_DecryptFinal_ex(ctx,
		reinterpret_cast<unsigned char*>(out.data()) + outLen, &finalLen);

	EVP_CIPHER_CTX_free(ctx);
	out.resize(outLen + finalLen);
	return PKCS7Unpad(out);
}

QByteArray ComputeHMAC(const QByteArray &key, const QByteArray &data) {
	unsigned int hmacLen = 0;
	unsigned char hmacBuf[EVP_MAX_MD_SIZE];
	HMAC(EVP_sha256(),
		key.constData(), key.size(),
		reinterpret_cast<const unsigned char*>(data.constData()), data.size(),
		hmacBuf, &hmacLen);
	return QByteArray(reinterpret_cast<const char*>(hmacBuf), static_cast<int>(hmacLen));
}

} // namespace

QByteArray Encrypt(const QByteArray &key, const QByteArray &data) {
	const auto keys = ParseKey(key);
	if (!keys.valid) return {};

	// IV: 16 random bytes
	QByteArray iv(kIVLen, Qt::Uninitialized);
	for (int i = 0; i < kIVLen; ++i) {
		iv[i] = static_cast<char>(QRandomGenerator::global()->bounded(256));
	}

	// Timestamp: seconds since epoch, big-endian 8 bytes
	const quint64 ts = static_cast<quint64>(QDateTime::currentSecsSinceEpoch());
	QByteArray tsBytes(8, Qt::Uninitialized);
	for (int i = 7; i >= 0; --i) {
		tsBytes[i] = static_cast<char>(ts >> ((7 - i) * 8));
	}

	// Ciphertext
	const auto ciphertext = AES128CBC_Encrypt(keys.enc, iv, data);
	if (ciphertext.isEmpty() && !data.isEmpty()) return {};

	// Build token body (version + timestamp + IV + ciphertext)
	QByteArray body;
	body.reserve(kHeaderLen + ciphertext.size());
	body.append(static_cast<char>(kVersion));
	body.append(tsBytes);
	body.append(iv);
	body.append(ciphertext);

	// HMAC over the body
	const auto hmac = ComputeHMAC(keys.sign, body);

	return body + hmac;
}

QByteArray Decrypt(const QByteArray &key, const QByteArray &token) {
	const auto keys = ParseKey(key);
	if (!keys.valid) return {};

	if (token.size() < kHeaderLen + kHMACLen) return {};
	if (static_cast<uint8_t>(token[0]) != kVersion) return {};

	const int bodyLen = token.size() - kHMACLen;
	const auto body = token.left(bodyLen);
	const auto receivedHmac = token.mid(bodyLen, kHMACLen);

	// Verify HMAC
	const auto computedHmac = ComputeHMAC(keys.sign, body);
	if (computedHmac != receivedHmac) return {};

	// Extract IV and ciphertext
	const auto iv = body.mid(1 + 8, kIVLen);
	const auto ciphertext = body.mid(kHeaderLen);

	return AES128CBC_Decrypt(keys.enc, iv, ciphertext);
}

} // namespace Fernet
} // namespace Mimicry
