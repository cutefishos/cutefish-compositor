// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/secrets/keyring_exchange.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <sstream>
#include <vector>

#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

namespace cutefish::shell {

using Bytes = std::vector<uint8_t>;

static constexpr const char *kHeader = "[sx-aes-1]";
static constexpr size_t kKeyLength = 16;
static constexpr size_t kBlockLength = 16;

struct NumberDeleter {
    void operator()(BIGNUM *number) const { BN_clear_free(number); }
};
struct NumberContextDeleter {
    void operator()(BN_CTX *context) const { BN_CTX_free(context); }
};
struct CipherDeleter {
    void operator()(EVP_CIPHER_CTX *context) const { EVP_CIPHER_CTX_free(context); }
};
using Number = std::unique_ptr<BIGNUM, NumberDeleter>;
using NumberContext = std::unique_ptr<BN_CTX, NumberContextDeleter>;
using Cipher = std::unique_ptr<EVP_CIPHER_CTX, CipherDeleter>;

static std::string encode(const Bytes &data)
{
    std::string text(4 * ((data.size() + 2) / 3) + 1, '\0');
    const int length = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(text.data()), data.data(), int(data.size()));
    text.resize(size_t(length));
    return text;
}

static std::optional<Bytes> decode(const std::string &text)
{
    if (text.empty() || text.size() % 4 != 0)
        return std::nullopt;
    Bytes data(text.size() / 4 * 3);
    if (EVP_DecodeBlock(data.data(), reinterpret_cast<const unsigned char *>(text.data()), int(text.size())) < 0)
        return std::nullopt;
    // The padding decodes as zeros.
    const size_t padding = text.ends_with("==") ? 2 : text.ends_with('=') ? 1 : 0;
    data.resize(data.size() - padding);
    return data;
}

static Bytes toBytes(const BIGNUM *number)
{
    Bytes data(size_t(BN_num_bytes(number)));
    BN_bn2bin(number, data.data());
    return data;
}

// HKDF with SHA-256, no salt and no info, for a key of one hash block or less.
static bool deriveKey(const Bytes &shared, std::array<uint8_t, kKeyLength> &key)
{
    const std::array<uint8_t, 32> salt {};
    const uint8_t counter = 1;
    std::array<uint8_t, EVP_MAX_MD_SIZE> extracted;
    std::array<uint8_t, EVP_MAX_MD_SIZE> expanded;
    unsigned int length = 0;
    const bool derived = HMAC(EVP_sha256(), salt.data(), int(salt.size()), shared.data(), shared.size(),
                              extracted.data(), &length)
            && HMAC(EVP_sha256(), extracted.data(), int(length), &counter, 1, expanded.data(), &length);
    if (derived)
        std::copy_n(expanded.begin(), key.size(), key.begin());
    OPENSSL_cleanse(extracted.data(), extracted.size());
    OPENSSL_cleanse(expanded.data(), expanded.size());
    return derived;
}

struct KeyringExchange::Keys {
    Number prime;
    Number privateKey;
    Number publicKey;
    std::array<uint8_t, kKeyLength> key {};
    bool derived = false;

    ~Keys() { OPENSSL_cleanse(key.data(), key.size()); }

    bool generate()
    {
        if (publicKey)
            return true;
        NumberContext context(BN_CTX_new());
        Number base(BN_new());
        prime.reset(BN_get_rfc3526_prime_1536(nullptr));
        privateKey.reset(BN_secure_new());
        Number made(BN_new());
        if (!context || !base || !prime || !privateKey || !made || !BN_set_word(base.get(), 2))
            return false;
        do {
            if (!BN_priv_rand_range(privateKey.get(), prime.get()))
                return false;
        } while (BN_is_zero(privateKey.get()));
        BN_set_flags(privateKey.get(), BN_FLG_CONSTTIME);
        if (!BN_mod_exp(made.get(), base.get(), privateKey.get(), prime.get(), context.get()))
            return false;
        publicKey = std::move(made);
        return true;
    }

    bool derive(const Bytes &peerKey)
    {
        // A key the peer has seen stays.
        const bool fixed = publicKey != nullptr;
        if (!generate())
            return false;
        NumberContext context(BN_CTX_new());
        Number peer(BN_bin2bn(peerKey.data(), int(peerKey.size()), nullptr));
        Number shared(BN_secure_new());
        Number last(BN_dup(prime.get()));
        // 0, 1 and p - 1 would give a key anyone can guess.
        if (!context || !peer || !shared || !last || !BN_sub_word(last.get(), 1)
            || BN_cmp(peer.get(), BN_value_one()) <= 0 || BN_cmp(peer.get(), last.get()) >= 0
            || !BN_mod_exp(shared.get(), peer.get(), privateKey.get(), prime.get(), context.get()))
            return false;
        // Some peers hash the number's leading zero bytes and some do not, so
        // a number that has any is not used.
        while (!fixed && BN_num_bytes(shared.get()) < BN_num_bytes(prime.get())) {
            publicKey.reset();
            if (!generate() || !BN_mod_exp(shared.get(), peer.get(), privateKey.get(), prime.get(), context.get()))
                return false;
        }
        Bytes secret = toBytes(shared.get());
        derived = deriveKey(secret, key);
        OPENSSL_cleanse(secret.data(), secret.size());
        return derived;
    }
};

KeyringExchange::KeyringExchange()
    : m_keys(std::make_unique<Keys>())
{
}

KeyringExchange::~KeyringExchange()
{
    if (m_secret)
        OPENSSL_cleanse(m_secret->data(), m_secret->size());
}

std::string KeyringExchange::withoutKey()
{
    return std::string(kHeader) + "\n";
}

std::string KeyringExchange::send(const std::optional<std::string> &secret)
{
    if ((secret && !m_keys->derived) || !m_keys->generate())
        return {};
    std::string message = std::string(kHeader) + "\npublic=" + encode(toBytes(m_keys->publicKey.get())) + "\n";
    if (!secret)
        return message;

    Bytes iv(kBlockLength);
    Bytes encrypted(secret->size() + kBlockLength);
    int length = 0;
    int last = 0;
    Cipher cipher(EVP_CIPHER_CTX_new());
    if (!cipher || RAND_bytes(iv.data(), int(iv.size())) != 1
        || !EVP_EncryptInit_ex2(cipher.get(), EVP_aes_128_cbc(), m_keys->key.data(), iv.data(), nullptr)
        || !EVP_EncryptUpdate(cipher.get(), encrypted.data(), &length,
                              reinterpret_cast<const unsigned char *>(secret->data()), int(secret->size()))
        || !EVP_EncryptFinal_ex(cipher.get(), encrypted.data() + length, &last))
        return {};
    encrypted.resize(size_t(length + last));
    return message + "secret=" + encode(encrypted) + "\niv=" + encode(iv) + "\n";
}

bool KeyringExchange::receive(const std::string &message)
{
    std::istringstream lines(message);
    std::string line;
    if (!std::getline(lines, line) || line != kHeader)
        return false;
    std::optional<Bytes> peer;
    std::optional<Bytes> encrypted;
    std::optional<Bytes> iv;
    while (std::getline(lines, line)) {
        const size_t separator = line.find('=');
        if (separator == std::string::npos)
            continue;
        const std::string name = line.substr(0, separator);
        const std::string value = line.substr(separator + 1);
        std::optional<Bytes> *field = name == "public" ? &peer : name == "secret" ? &encrypted : name == "iv" ? &iv : nullptr;
        if (!field)
            continue;
        *field = decode(value);
        if (!*field)
            return false;
    }
    if (!m_keys->derived && (!peer || !m_keys->derive(*peer)))
        return false;

    std::optional<std::string> secret;
    if (encrypted) {
        if (!iv || iv->size() != kBlockLength)
            return false;
        secret.emplace(encrypted->size() + kBlockLength, '\0');
        auto *out = reinterpret_cast<unsigned char *>(secret->data());
        int length = 0;
        int last = 0;
        Cipher cipher(EVP_CIPHER_CTX_new());
        if (!cipher || !EVP_DecryptInit_ex2(cipher.get(), EVP_aes_128_cbc(), m_keys->key.data(), iv->data(), nullptr)
            || !EVP_DecryptUpdate(cipher.get(), out, &length, encrypted->data(), int(encrypted->size()))
            || !EVP_DecryptFinal_ex(cipher.get(), out + length, &last))
            return false;
        secret->resize(size_t(length + last));
    }
    if (m_secret)
        OPENSSL_cleanse(m_secret->data(), m_secret->size());
    m_secret = std::move(secret);
    return true;
}

} // namespace cutefish::shell
