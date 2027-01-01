// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_SECRETS_KEYRING_EXCHANGE_H_
#define CUTEFISH_SHELL_SECRETS_KEYRING_EXCHANGE_H_

#include <memory>
#include <optional>
#include <string>

namespace cutefish::shell {

// The "sx-aes-1" exchange that keeps a typed password off the session bus:
// both sides send a public key, and the secret goes encrypted with the key
// they derive from them.
class KeyringExchange
{
public:
    KeyringExchange();
    ~KeyringExchange();

    KeyringExchange(const KeyringExchange &) = delete;
    KeyringExchange &operator=(const KeyringExchange &) = delete;

    // A message without a key, for the side that waits for the peer's before
    // it picks its own.
    static std::string withoutKey();
    // The public key alone, or with a secret once the peer's key is known.
    // Empty when it cannot be made.
    std::string send(const std::optional<std::string> &secret = std::nullopt);
    // False for anything but a well-formed message of the peer. Only the
    // first one sets the key.
    bool receive(const std::string &message);
    // The secret the last received message carried.
    const std::optional<std::string> &secret() const { return m_secret; }

private:
    struct Keys;

    std::unique_ptr<Keys> m_keys;
    std::optional<std::string> m_secret;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_SECRETS_KEYRING_EXCHANGE_H_
