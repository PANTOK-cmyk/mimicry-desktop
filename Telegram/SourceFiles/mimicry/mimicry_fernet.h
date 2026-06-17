/*
This file is part of Mimicry,
a Telegram Desktop modification.

Fernet symmetric encryption (spec: https://github.com/fernet/spec).
Uses OpenSSL for AES-128-CBC and HMAC-SHA256.
*/
#pragma once

#include <QByteArray>

namespace Mimicry {

namespace Fernet {

// key: 44-byte url-safe base64 Fernet key (decodes to 32 bytes: 16 signing + 16 encryption)
// Returns the Fernet token (version + timestamp + IV + ciphertext + HMAC).
[[nodiscard]] QByteArray Encrypt(const QByteArray &key, const QByteArray &data);

// token: Fernet token as produced by Encrypt.
// Returns decrypted plaintext. Empty QByteArray on failure.
[[nodiscard]] QByteArray Decrypt(const QByteArray &key, const QByteArray &token);

} // namespace Fernet

} // namespace Mimicry
