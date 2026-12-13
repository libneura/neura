#pragma once

// The TLS policy of the server host's listeners, in one place so that every
// TLS context the host builds applies the same one: TLS 1.2 and 1.3 only;
// for TLS 1.2, ECDHE key exchange with AEAD ciphers only (no static RSA key
// exchange, no CBC, no SHA-1 MACs); no renegotiation. TLS 1.3 suites are
// OpenSSL's defaults, all of which are ECDHE/DHE+AEAD.

#include <openssl/ssl.h>

namespace neura::server::tls_policy {

inline constexpr const char* tls12_ciphers = "ECDHE+AESGCM:ECDHE+CHACHA20";

// Applies the policy to a server context; false when OpenSSL refuses it.
inline bool apply(SSL_CTX* context) {
    if (!SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION) ||
        !SSL_CTX_set_max_proto_version(context, TLS1_3_VERSION)) return false;
    if (SSL_CTX_set_cipher_list(context, tls12_ciphers) != 1) return false;
    SSL_CTX_set_options(context, SSL_OP_NO_RENEGOTIATION | SSL_OP_CIPHER_SERVER_PREFERENCE);
    return true;
}

} // namespace neura::server::tls_policy
