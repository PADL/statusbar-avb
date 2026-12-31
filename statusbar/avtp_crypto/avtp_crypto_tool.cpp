// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Command-line interface to statusbar_crypto algorithms.
//
// Usage: statusbar-avtp-crypto-tool <command> [hex_args...]
//
// All binary data is hex-encoded on input and output.
// Empty strings represent zero-length data.
// Output is space-separated hex strings on a single line.

#include "statusbar/avtp_crypto/avtp_aem_frame.hpp"
#include "statusbar/avtp_crypto/avtp_crypto_experimental.hpp"
#include "statusbar/avtp_crypto/avtp_escf_frame.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/crypto/25519/ed25519.hpp"
#include "statusbar/crypto/25519/x25519.hpp"
#include "statusbar/crypto/aes/aes128_hw.hpp"
#include "statusbar/crypto/aes/aes256_hw.hpp"
#include "statusbar/crypto/aes_gcm_siv/aes128_gcm_siv.hpp"
#include "statusbar/crypto/aes_gcm_siv/aes256_gcm_siv.hpp"
#include "statusbar/crypto/aes_siv/aes128_siv.hpp"
#include "statusbar/crypto/aes_siv/aes256_siv.hpp"
#include "statusbar/crypto/ecies/ecies.hpp"
#include "statusbar/crypto/ecies/x25519_ecies.hpp"
#include "statusbar/crypto/hkdf/hkdf.hpp"
#include "statusbar/crypto/p256/p256_ecdh.hpp"
#include "statusbar/crypto/p256/p256_ecdsa.hpp"
#include "statusbar/crypto/pkcs8/pkcs8_ed25519.hpp"
#include "statusbar/crypto/pkcs8/pkcs8_p256.hpp"
#include "statusbar/crypto/polyval/polyval_hw.hpp"
#include "statusbar/crypto/sha/sha256_hw.hpp"
#include "statusbar/crypto/sha/sha512_hw.hpp"
#include "statusbar/crypto/util/crypto_backend.hpp"
#include "statusbar/crypto/util/crypto_util_internal.hpp"
#include "statusbar/text/text_number.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <print>
#include <ranges>
#include <string_view>
#include <vector>

using namespace statusbar::crypto;
using internal::can_span_copy;
using internal::span_copy;
using std::span;

// RAII guard to securely zero heap-allocated key material on scope exit.
// Note: std::exit() bypasses destructors, but that terminates the process
// immediately anyway, so memory is reclaimed by the OS.
struct SecureVectorGuard
{
    std::vector<uint8_t>& v;
    ~SecureVectorGuard() { internal::secure_zero(span<uint8_t>(v)); }
};

//
// Hex encoding / decoding
//

/// Convert a single hex character to its 4-bit value, or -1 on invalid input.
static constexpr auto hex_digit_value(char c) noexcept -> int
{
    if ((c >= '0') && (c <= '9')) {
        return c - '0';
    }
    if ((c >= 'a') && (c <= 'f')) {
        return c - 'a' + 10;
    }
    if ((c >= 'A') && (c <= 'F')) {
        return c - 'A' + 10;
    }
    return -1;
}

static auto hex_decode(char const* s) -> std::vector<uint8_t>
{
    std::vector<uint8_t> out;
    size_t const len = std::strlen(s);
    if ((len % 2) != 0) {
        std::println(stderr, "error: odd-length hex string: {}", s);
        std::exit(1);
    }
    out.reserve(len / 2);
    for (size_t i = 0; i < len; i += 2) {
        int const hi = hex_digit_value(s[i]);
        int const lo = hex_digit_value(s[i + 1]);
        if ((hi < 0) || (lo < 0)) {
            std::println(stderr, "error: invalid hex at position {}: {}", i, s);
            std::exit(1);
        }
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return out;
}

template <std::ranges::range T>
    requires std::same_as<std::ranges::range_value_t<T>, uint8_t>
static void hex_print(T const& container)
{
    for (auto b : container) {
        std::print("{:02x}", b);
    }
}

//
// Argument helpers
//

static void usage()
{
    std::println(
        stderr,
        "Usage: statusbar-avtp-crypto-tool <command> [hex_args...]\n"
        "\n"
        "Commands:\n"
        "  aes128_encrypt       <key> <plaintext>           -> ciphertext\n"
        "  aes128_decrypt       <key> <ciphertext>          -> plaintext\n"
        "  aes128_cmac          <key> <message>             -> tag\n"
        "  aes128_encrypt_hw    <key> <plaintext>           -> ciphertext  (hw accel)\n"
        "  aes128_decrypt_hw    <key> <ciphertext>          -> plaintext   (hw accel)\n"
        "  aes128_cmac_hw       <key> <message>             -> tag         (hw accel)\n"
        "  aes256_encrypt       <key> <plaintext>           -> ciphertext\n"
        "  aes256_decrypt       <key> <ciphertext>          -> plaintext\n"
        "  aes256_cmac          <key> <message>             -> tag\n"
        "  aes256_encrypt_hw    <key> <plaintext>           -> ciphertext  (hw accel)\n"
        "  aes256_decrypt_hw    <key> <ciphertext>          -> plaintext   (hw accel)\n"
        "  aes256_cmac_hw       <key> <message>             -> tag         (hw accel)\n"
        "  aes128_siv_encrypt   <key> <aad> <plaintext>     -> siv ciphertext\n"
        "  aes128_siv_decrypt   <key> <siv> <aad> <ct>      -> ok|fail plaintext\n"
        "  aes256_siv_encrypt   <key> <aad> <plaintext>     -> siv ciphertext\n"
        "  aes256_siv_decrypt   <key> <siv> <aad> <ct>      -> ok|fail plaintext\n"
        "  aes128_gcm_siv_encrypt <key> <nonce> <aad> <pt>  -> tag ciphertext\n"
        "  aes128_gcm_siv_decrypt <key> <nonce> <tag> <aad> <ct> -> ok|fail pt\n"
        "  aes256_gcm_siv_encrypt <key> <nonce> <aad> <pt>  -> tag ciphertext\n"
        "  aes256_gcm_siv_decrypt <key> <nonce> <tag> <aad> <ct> -> ok|fail pt\n"
        "  sha256               <message>                   -> digest\n"
        "  sha256_hw            <message>                   -> digest      (hw accel)\n"
        "  sha512               <message>                   -> digest\n"
        "  sha512_hw            <message>                   -> digest      (hw accel)\n"
        "  sha256_hmac          <key> <message>             -> mac\n"
        "  sha256_hmac_hw       <key> <message>             -> mac         (hw accel)\n"
        "  hkdf_extract         <salt> <ikm>                -> prk\n"
        "  hkdf_expand          <prk> <info> <length>       -> okm\n"
        "  hkdf                 <salt> <ikm> <info> <length> -> okm\n"
        "  ed25519_pubkey       <seed>                      -> public_key\n"
        "  ed25519_sign         <seed> <message>            -> signature\n"
        "  ed25519_verify       <pubkey> <message> <sig>    -> ok|fail\n"
        "  x25519_pubkey        <seed>                      -> public_key\n"
        "  x25519               <private_key> <public_key>  -> shared_secret\n"
        "  ed25519_to_x25519_pk <ed25519_pubkey>            -> x25519_pubkey\n"
        "  ed25519_to_x25519_sk <seed>                      -> x25519_privkey x25519_pubkey\n"
        "  p256_ecdsa_pubkey    <seed>                      -> public_key (64 bytes x||y)\n"
        "  p256_ecdsa_sign      <seed> <message>            -> signature (64 bytes r||s)\n"
        "  p256_ecdsa_verify    <pubkey> <message> <sig>    -> ok|fail\n"
        "  p256_ecdh            <seed> <peer_pubkey>        -> shared_secret (32 bytes)\n"
        "  ecies_encrypt        <pubkey> <entropy> <pt>     -> V||C||T (hex, IEEE 1363a triple order)\n"
        "  ecies_decrypt        <seed> <ciphertext>         -> ok|fail plaintext\n"
        "  eecf_ecc1_encrypt    <pubkey> <entropy> <pt>     -> V||T||C (hex, IEEE 1722-2025 17.3.2 encrypted_payload)\n"
        "  eecf_ecc1_decrypt    <seed> <encrypted_payload>  -> ok|fail plaintext\n"
        "  eecf_ecc2_encrypt    <pubkey> <ikm_e> <aad> <pt> -> enc||C||T (hex, EXPERIMENTAL ECC2 encrypted_payload; aad = EECF "
        "header)\n"
        "  eecf_ecc2_decrypt    <seed> <aad> <encrypted_payload> -> ok|fail plaintext (recipient d = SHA-256(seed) mod n)\n"
        "  eecf_ecc3_encrypt    <x25519_pubkey> <ikm_e> <aad> <pt> -> enc||C||T (hex, EXPERIMENTAL ECC3 encrypted_payload; aad = "
        "EECF header)\n"
        "  eecf_ecc3_decrypt    <ikm_r> <aad> <encrypted_payload> -> ok|fail plaintext (recipient = HPKE DeriveKeyPair(ikm_r))\n"
        "  hpke_x25519_keypair  <ikm>                       -> private_key public_key (RFC 9180 DeriveKeyPair, X25519)\n"
        "  escf_sign            <sig> <seed> <key_id> <timestamp> <avtpdu> -> signature_value (sig 00: P-256 seed, 01: "
        "EXPERIMENTAL Ed25519 "
        "seed)\n"
        "  escf_verify          <sig> <pubkey> <key_id> <timestamp> <avtpdu> <signature_value> -> ok|fail\n"
        "  x25519_ecies_encrypt <pubkey> <entropy> <pt>     -> V||C||T (hex)\n"
        "  x25519_ecies_decrypt <seed> <ciphertext>         -> ok|fail plaintext\n"
        "  backend                                          -> resolved hw/sw backend per primitive\n"
        "\n"
        "All arguments are hex-encoded. Empty string \"\" = zero-length data.");
}

static void require_args(int argc, int needed, char const* cmd)
{
    // argc includes program name and command, so actual args = argc - 2
    if ((argc - 2) < needed) {
        std::println(stderr, "error: {} requires {} argument(s), got {}", cmd, needed, argc - 2);
        std::exit(1);
    }
}

// Validate size and copy a dynamically-sized vector into a fixed-size array.
// Uses can_span_copy for validation and span_copy for the copy.
template <size_t N>
static void require_copy(std::array<uint8_t, N>& dest, span<uint8_t const> src, char const* name)
{
    if (!can_span_copy(dest, src)) {
        std::println(stderr, "error: {} must be {} bytes, got {}", name, N, src.size());
        std::exit(1);
    }
    span_copy(dest, src);
}

//
// Command handlers
//

static void cmd_aes128_encrypt(int argc, char** argv)
{
    require_args(argc, 2, "aes128_encrypt");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto block = hex_decode(argv[3]);

    Aes128Key key;
    require_copy(key.data, key_bytes, "key");
    auto rk = aes128_expand_key_hw(key);

    std::array<uint8_t, aes128_block_size> buf;
    require_copy(buf, block, "plaintext");
    aes128_encrypt_block_hw(rk, buf);
    hex_print(buf);
    std::println("");
}

static void cmd_aes128_decrypt(int argc, char** argv)
{
    require_args(argc, 2, "aes128_decrypt");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto block = hex_decode(argv[3]);

    Aes128Key key;
    require_copy(key.data, key_bytes, "key");
    auto rk = aes128_expand_key_hw(key);

    std::array<uint8_t, aes128_block_size> buf;
    require_copy(buf, block, "ciphertext");
    aes128_decrypt_block_hw(rk, buf);
    hex_print(buf);
    std::println("");
}

static void cmd_aes128_cmac(int argc, char** argv)
{
    require_args(argc, 2, "aes128_cmac");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto message = hex_decode(argv[3]);

    Aes128Key key;
    require_copy(key.data, key_bytes, "key");
    auto rk = aes128_expand_key_hw(key);

    auto tag = aes128_cmac_hw(rk, message);
    hex_print(tag);
    std::println("");
}

static void cmd_aes256_encrypt(int argc, char** argv)
{
    require_args(argc, 2, "aes256_encrypt");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto block = hex_decode(argv[3]);

    Aes256Key key;
    require_copy(key.data, key_bytes, "key");
    auto rk = aes256_expand_key_hw(key);

    std::array<uint8_t, aes256_block_size> buf;
    require_copy(buf, block, "plaintext");
    aes256_encrypt_block_hw(rk, buf);
    hex_print(buf);
    std::println("");
}

static void cmd_aes256_decrypt(int argc, char** argv)
{
    require_args(argc, 2, "aes256_decrypt");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto block = hex_decode(argv[3]);

    Aes256Key key;
    require_copy(key.data, key_bytes, "key");
    auto rk = aes256_expand_key_hw(key);

    std::array<uint8_t, aes256_block_size> buf;
    require_copy(buf, block, "ciphertext");
    aes256_decrypt_block_hw(rk, buf);
    hex_print(buf);
    std::println("");
}

static void cmd_aes256_cmac(int argc, char** argv)
{
    require_args(argc, 2, "aes256_cmac");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto message = hex_decode(argv[3]);

    Aes256Key key;
    require_copy(key.data, key_bytes, "key");
    auto rk = aes256_expand_key_hw(key);

    auto tag = aes256_cmac_hw(rk, message);
    hex_print(tag);
    std::println("");
}

//
// Hardware-accelerated command handlers
//

static void cmd_aes128_encrypt_hw(int argc, char** argv)
{
    require_args(argc, 2, "aes128_encrypt_hw");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto block = hex_decode(argv[3]);

    Aes128Key key;
    require_copy(key.data, key_bytes, "key");
    auto rk = aes128_expand_key_hw(key);

    std::array<uint8_t, aes128_block_size> buf;
    require_copy(buf, block, "plaintext");
    aes128_encrypt_block_hw(rk, buf);
    hex_print(buf);
    std::println("");
}

static void cmd_aes128_decrypt_hw(int argc, char** argv)
{
    require_args(argc, 2, "aes128_decrypt_hw");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto block = hex_decode(argv[3]);

    Aes128Key key;
    require_copy(key.data, key_bytes, "key");
    auto rk = aes128_expand_key_hw(key);

    std::array<uint8_t, aes128_block_size> buf;
    require_copy(buf, block, "ciphertext");
    aes128_decrypt_block_hw(rk, buf);
    hex_print(buf);
    std::println("");
}

static void cmd_aes128_cmac_hw(int argc, char** argv)
{
    require_args(argc, 2, "aes128_cmac_hw");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto message = hex_decode(argv[3]);

    Aes128Key key;
    require_copy(key.data, key_bytes, "key");
    auto rk = aes128_expand_key_hw(key);

    auto tag = aes128_cmac_hw(rk, message);
    hex_print(tag);
    std::println("");
}

static void cmd_aes256_encrypt_hw(int argc, char** argv)
{
    require_args(argc, 2, "aes256_encrypt_hw");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto block = hex_decode(argv[3]);

    Aes256Key key;
    require_copy(key.data, key_bytes, "key");
    auto rk = aes256_expand_key_hw(key);

    std::array<uint8_t, aes256_block_size> buf;
    require_copy(buf, block, "plaintext");
    aes256_encrypt_block_hw(rk, buf);
    hex_print(buf);
    std::println("");
}

static void cmd_aes256_decrypt_hw(int argc, char** argv)
{
    require_args(argc, 2, "aes256_decrypt_hw");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto block = hex_decode(argv[3]);

    Aes256Key key;
    require_copy(key.data, key_bytes, "key");
    auto rk = aes256_expand_key_hw(key);

    std::array<uint8_t, aes256_block_size> buf;
    require_copy(buf, block, "ciphertext");
    aes256_decrypt_block_hw(rk, buf);
    hex_print(buf);
    std::println("");
}

static void cmd_aes256_cmac_hw(int argc, char** argv)
{
    require_args(argc, 2, "aes256_cmac_hw");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto message = hex_decode(argv[3]);

    Aes256Key key;
    require_copy(key.data, key_bytes, "key");
    auto rk = aes256_expand_key_hw(key);

    auto tag = aes256_cmac_hw(rk, message);
    hex_print(tag);
    std::println("");
}

static void cmd_sha256_hw(int argc, char** argv)
{
    require_args(argc, 1, "sha256_hw");
    auto message = hex_decode(argv[2]);
    auto digest = sha256_hw(message);
    hex_print(digest);
    std::println("");
}

static void cmd_sha512_hw(int argc, char** argv)
{
    require_args(argc, 1, "sha512_hw");
    auto message = hex_decode(argv[2]);
    auto digest = sha512_hw(message);
    hex_print(digest);
    std::println("");
}

static void cmd_sha256_hmac_hw(int argc, char** argv)
{
    require_args(argc, 2, "sha256_hmac_hw");
    auto key = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key};
    auto message = hex_decode(argv[3]);
    auto mac = sha256_hmac_hw(key, message);
    hex_print(mac);
    std::println("");
}

//
// SIV / GCM-SIV command handlers
//

static void cmd_aes128_siv_encrypt(int argc, char** argv)
{
    require_args(argc, 3, "aes128_siv_encrypt");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto aad = hex_decode(argv[3]);
    auto pt = hex_decode(argv[4]);

    Aes128SivKey key;
    require_copy(key.data, key_bytes, "key");

    auto siv = aes128_siv_encrypt(key, pt, aad);
    hex_print(siv);
    std::print(" ");
    hex_print(pt);
    std::println("");
}

static void cmd_aes128_siv_decrypt(int argc, char** argv)
{
    require_args(argc, 4, "aes128_siv_decrypt");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto siv_bytes = hex_decode(argv[3]);
    auto aad = hex_decode(argv[4]);
    auto ct = hex_decode(argv[5]);

    Aes128SivKey key;
    require_copy(key.data, key_bytes, "key");

    std::array<uint8_t, aes128_block_size> siv;
    require_copy(siv, siv_bytes, "siv");

    bool const ok = aes128_siv_decrypt(key, ct, siv, aad);
    std::print("{} ", ok ? "ok" : "fail");
    hex_print(ct);
    std::println("");
}

static void cmd_aes256_siv_encrypt(int argc, char** argv)
{
    require_args(argc, 3, "aes256_siv_encrypt");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto aad = hex_decode(argv[3]);
    auto pt = hex_decode(argv[4]);

    Aes256SivKey key;
    require_copy(key.data, key_bytes, "key");

    auto siv = aes256_siv_encrypt(key, pt, aad);
    hex_print(siv);
    std::print(" ");
    hex_print(pt);
    std::println("");
}

static void cmd_aes256_siv_decrypt(int argc, char** argv)
{
    require_args(argc, 4, "aes256_siv_decrypt");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto siv_bytes = hex_decode(argv[3]);
    auto aad = hex_decode(argv[4]);
    auto ct = hex_decode(argv[5]);

    Aes256SivKey key;
    require_copy(key.data, key_bytes, "key");

    std::array<uint8_t, aes256_block_size> siv;
    require_copy(siv, siv_bytes, "siv");

    bool const ok = aes256_siv_decrypt(key, ct, siv, aad);
    std::print("{} ", ok ? "ok" : "fail");
    hex_print(ct);
    std::println("");
}

static void cmd_aes128_gcm_siv_encrypt(int argc, char** argv)
{
    require_args(argc, 4, "aes128_gcm_siv_encrypt");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto nonce_bytes = hex_decode(argv[3]);
    auto aad = hex_decode(argv[4]);
    auto pt = hex_decode(argv[5]);

    Aes128Key key;
    require_copy(key.data, key_bytes, "key");
    std::array<uint8_t, aes_gcm_siv_nonce_size> nonce;
    require_copy(nonce, nonce_bytes, "nonce");

    auto tag = aes128_gcm_siv_encrypt(key, nonce, pt, aad);
    hex_print(tag);
    std::print(" ");
    hex_print(pt);
    std::println("");
}

static void cmd_aes128_gcm_siv_decrypt(int argc, char** argv)
{
    require_args(argc, 5, "aes128_gcm_siv_decrypt");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto nonce_bytes = hex_decode(argv[3]);
    auto tag_bytes = hex_decode(argv[4]);
    auto aad = hex_decode(argv[5]);
    auto ct = hex_decode(argv[6]);

    Aes128Key key;
    require_copy(key.data, key_bytes, "key");
    std::array<uint8_t, aes_gcm_siv_nonce_size> nonce;
    require_copy(nonce, nonce_bytes, "nonce");
    std::array<uint8_t, aes_gcm_siv_tag_size> tag;
    require_copy(tag, tag_bytes, "tag");

    bool const ok = aes128_gcm_siv_decrypt(key, nonce, ct, tag, aad);
    std::print("{} ", ok ? "ok" : "fail");
    hex_print(ct);
    std::println("");
}

static void cmd_aes256_gcm_siv_encrypt(int argc, char** argv)
{
    require_args(argc, 4, "aes256_gcm_siv_encrypt");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto nonce_bytes = hex_decode(argv[3]);
    auto aad = hex_decode(argv[4]);
    auto pt = hex_decode(argv[5]);

    Aes256Key key;
    require_copy(key.data, key_bytes, "key");
    std::array<uint8_t, aes_gcm_siv_nonce_size> nonce;
    require_copy(nonce, nonce_bytes, "nonce");

    auto tag = aes256_gcm_siv_encrypt(key, nonce, pt, aad);
    hex_print(tag);
    std::print(" ");
    hex_print(pt);
    std::println("");
}

static void cmd_aes256_gcm_siv_decrypt(int argc, char** argv)
{
    require_args(argc, 5, "aes256_gcm_siv_decrypt");
    auto key_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key_bytes};
    auto nonce_bytes = hex_decode(argv[3]);
    auto tag_bytes = hex_decode(argv[4]);
    auto aad = hex_decode(argv[5]);
    auto ct = hex_decode(argv[6]);

    Aes256Key key;
    require_copy(key.data, key_bytes, "key");
    std::array<uint8_t, aes_gcm_siv_nonce_size> nonce;
    require_copy(nonce, nonce_bytes, "nonce");
    std::array<uint8_t, aes_gcm_siv_tag_size> tag;
    require_copy(tag, tag_bytes, "tag");

    bool const ok = aes256_gcm_siv_decrypt(key, nonce, ct, tag, aad);
    std::print("{} ", ok ? "ok" : "fail");
    hex_print(ct);
    std::println("");
}

static void cmd_sha256(int argc, char** argv)
{
    require_args(argc, 1, "sha256");
    auto message = hex_decode(argv[2]);
    auto digest = sha256_hw(message);
    hex_print(digest);
    std::println("");
}

static void cmd_sha512(int argc, char** argv)
{
    require_args(argc, 1, "sha512");
    auto message = hex_decode(argv[2]);
    auto digest = sha512_hw(message);
    hex_print(digest);
    std::println("");
}

static void cmd_sha256_hmac(int argc, char** argv)
{
    require_args(argc, 2, "sha256_hmac");
    auto key = hex_decode(argv[2]);
    SecureVectorGuard const guard_key{key};
    auto message = hex_decode(argv[3]);
    auto mac = sha256_hmac_hw(key, message);
    hex_print(mac);
    std::println("");
}

static void cmd_hkdf_extract(int argc, char** argv)
{
    require_args(argc, 2, "hkdf_extract");
    auto salt = hex_decode(argv[2]);
    auto ikm = hex_decode(argv[3]);
    SecureVectorGuard const guard_ikm{ikm};
    auto prk = hkdf_sha256_extract(salt, ikm);
    hex_print(prk);
    std::println("");
}

/// The most octets HKDF-SHA256 gives: 255 blocks of the hash.
static constexpr size_t MOST_HKDF_OCTETS = size_t{255} * 32;

/// The HKDF output length that `text` gives. A length that cannot be used
/// ends the tool with an error that names `command`.
static auto hkdf_length_arg(char const* text, char const* command) -> size_t
{
    // A text that is not a whole number is refused as a length of zero is.
    size_t const length = statusbar::text::whole_number<size_t>(text).value_or(0);
    if ((length < 1) || (length > MOST_HKDF_OCTETS)) {
        std::println(stderr, "error: {} length must be 1..{}", command, MOST_HKDF_OCTETS);
        std::exit(1);
    }
    return length;
}

/// Print the output keying material in hex, or end the tool with an error
/// that names `command` when the derivation did not succeed.
static void print_okm_or_exit(bool ok, span<uint8_t const> okm, char const* command)
{
    if (!ok) {
        std::println(stderr, "error: {} failed", command);
        std::exit(1);
    }
    hex_print(okm);
    std::println("");
}

/// Expand `prk_bytes`, which must be one PRK long, into `length` octets of
/// output keying material and print them.
static void hkdf_expand_and_print(span<uint8_t const> prk_bytes, span<uint8_t const> info, size_t length)
{
    std::array<uint8_t, hkdf_sha256_prk_size> prk;
    require_copy(prk, prk_bytes, "prk");

    std::vector<uint8_t> okm(length);
    print_okm_or_exit(hkdf_sha256_expand(prk, info, okm), okm, "hkdf_expand");
}

/// Derive `length` octets of output keying material with HKDF-SHA256 and
/// print them.
static void hkdf_and_print(span<uint8_t const> salt, span<uint8_t const> ikm, span<uint8_t const> info, size_t length)
{
    std::vector<uint8_t> okm(length);
    print_okm_or_exit(hkdf_sha256(salt, ikm, info, okm), okm, "hkdf");
}

static void cmd_hkdf_expand(int argc, char** argv)
{
    require_args(argc, 3, "hkdf_expand");
    auto prk_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_prk{prk_bytes};
    auto info = hex_decode(argv[3]);
    auto const length = hkdf_length_arg(argv[4], "hkdf_expand");
    hkdf_expand_and_print(prk_bytes, info, length);
}

static void cmd_hkdf(int argc, char** argv)
{
    require_args(argc, 4, "hkdf");
    auto salt = hex_decode(argv[2]);
    auto ikm = hex_decode(argv[3]);
    SecureVectorGuard const guard_ikm{ikm};
    auto info = hex_decode(argv[4]);
    hkdf_and_print(salt, ikm, info, hkdf_length_arg(argv[5], "hkdf"));
}

static void cmd_ed25519_pubkey(int argc, char** argv)
{
    require_args(argc, 1, "ed25519_pubkey");
    auto seed = hex_decode(argv[2]);
    SecureVectorGuard const guard_seed{seed};

    std::array<uint8_t, ed25519_seed_size> seed_arr;
    require_copy(seed_arr, seed, "seed");

    auto sk = ed25519_keypair_from_seed(seed_arr);
    auto pk = ed25519_public_key(sk);
    hex_print(pk.data);
    std::println("");
}

static void cmd_ed25519_sign(int argc, char** argv)
{
    require_args(argc, 2, "ed25519_sign");
    auto seed = hex_decode(argv[2]);
    SecureVectorGuard const guard_seed{seed};
    auto message = hex_decode(argv[3]);

    std::array<uint8_t, ed25519_seed_size> seed_arr;
    require_copy(seed_arr, seed, "seed");

    auto sk = ed25519_keypair_from_seed(seed_arr);
    auto sig = ed25519_sign(sk, message);
    hex_print(sig.data);
    std::println("");
}

static void cmd_ed25519_verify(int argc, char** argv)
{
    require_args(argc, 3, "ed25519_verify");
    auto pk_bytes = hex_decode(argv[2]);
    auto message = hex_decode(argv[3]);
    auto sig_bytes = hex_decode(argv[4]);

    Ed25519PublicKey pk;
    require_copy(pk.data, pk_bytes, "public_key");
    Ed25519Signature sig;
    require_copy(sig.data, sig_bytes, "signature");

    bool const ok = ed25519_verify(pk, message, sig);
    std::println("{}", ok ? "ok" : "fail");
}

static void cmd_x25519_pubkey(int argc, char** argv)
{
    require_args(argc, 1, "x25519_pubkey");
    auto seed = hex_decode(argv[2]);
    SecureVectorGuard const guard_seed{seed};

    std::array<uint8_t, X25519PrivateKey::LENGTH> seed_arr;
    require_copy(seed_arr, seed, "seed");

    auto sk = x25519_keypair_from_seed(seed_arr);
    hex_print(sk.public_key.data);
    std::println("");
}

static void cmd_x25519(int argc, char** argv)
{
    require_args(argc, 2, "x25519");
    auto sk_bytes = hex_decode(argv[2]);
    SecureVectorGuard const guard_sk{sk_bytes};
    auto pk_bytes = hex_decode(argv[3]);

    X25519PrivateKey sk;
    require_copy(sk.data, sk_bytes, "private_key");
    X25519PublicKey pk;
    require_copy(pk.data, pk_bytes, "public_key");

    auto shared = x25519(sk, pk);
    hex_print(shared);
    std::println("");
}

static void cmd_ed25519_to_x25519_pk(int argc, char** argv)
{
    require_args(argc, 1, "ed25519_to_x25519_pk");
    auto pk_bytes = hex_decode(argv[2]);

    Ed25519PublicKey ed_pk;
    require_copy(ed_pk.data, pk_bytes, "ed25519_public_key");

    auto x_pk = ed25519_pk_to_x25519_pk(ed_pk);
    if (!x_pk) {
        std::println(stderr, "Error: Ed25519 key is the identity point (y=1), cannot convert to X25519");
        std::exit(1);
    }
    hex_print(x_pk->data);
    std::println("");
}

static void cmd_ed25519_to_x25519_sk(int argc, char** argv)
{
    require_args(argc, 1, "ed25519_to_x25519_sk");
    auto seed = hex_decode(argv[2]);
    SecureVectorGuard const guard_seed{seed};

    std::array<uint8_t, ed25519_seed_size> seed_arr;
    require_copy(seed_arr, seed, "seed");

    auto ed_sk = ed25519_keypair_from_seed(seed_arr);
    auto x_sk = ed25519_sk_to_x25519_sk(ed_sk);
    hex_print(x_sk.data);
    std::print(" ");
    hex_print(x_sk.public_key.data);
    std::println("");
}

//
// P-256 ECDSA command handlers
//

static void cmd_p256_ecdsa_pubkey(int argc, char** argv)
{
    require_args(argc, 1, "p256_ecdsa_pubkey");
    auto seed = hex_decode(argv[2]);
    SecureVectorGuard const guard_seed{seed};

    std::array<uint8_t, p256_scalar_size> seed_arr;
    require_copy(seed_arr, seed, "seed");

    auto sk = p256_ecdsa_keypair_from_seed(seed_arr);
    hex_print(sk.public_key.data);
    std::println("");
}

static void cmd_p256_ecdsa_sign(int argc, char** argv)
{
    require_args(argc, 2, "p256_ecdsa_sign");
    auto seed = hex_decode(argv[2]);
    SecureVectorGuard const guard_seed{seed};
    auto message = hex_decode(argv[3]);

    std::array<uint8_t, p256_scalar_size> seed_arr;
    require_copy(seed_arr, seed, "seed");

    auto sk = p256_ecdsa_keypair_from_seed(seed_arr);
    auto sig = p256_ecdsa_sign(sk, message);
    hex_print(sig.data);
    std::println("");
}

static void cmd_p256_ecdsa_verify(int argc, char** argv)
{
    require_args(argc, 3, "p256_ecdsa_verify");
    auto pk_bytes = hex_decode(argv[2]);
    auto message = hex_decode(argv[3]);
    auto sig_bytes = hex_decode(argv[4]);

    P256PublicKey pk;
    require_copy(pk.data, pk_bytes, "public_key");
    P256EcdsaSignature sig;
    require_copy(sig.data, sig_bytes, "signature");

    bool const ok = p256_ecdsa_verify(pk, message, sig);
    std::println("{}", ok ? "ok" : "fail");
}

static void cmd_p256_ecdh(int argc, char** argv)
{
    require_args(argc, 2, "p256_ecdh");
    auto seed = hex_decode(argv[2]);
    SecureVectorGuard const guard_seed{seed};
    auto peer_pk_bytes = hex_decode(argv[3]);

    std::array<uint8_t, p256_scalar_size> seed_arr;
    require_copy(seed_arr, seed, "seed");

    P256PublicKey peer_pk;
    require_copy(peer_pk.data, peer_pk_bytes, "peer_public_key");

    auto sk = p256_ecdsa_keypair_from_seed(seed_arr);
    auto shared = p256_ecdh(sk, peer_pk);
    hex_print(shared);
    std::println("");
}

//
// ECIES command handlers
//

static void cmd_ecies_encrypt(int argc, char** argv)
{
    require_args(argc, 3, "ecies_encrypt");
    auto pk_bytes = hex_decode(argv[2]);
    auto entropy_bytes = hex_decode(argv[3]);
    SecureVectorGuard const guard_entropy{entropy_bytes};
    auto pt = hex_decode(argv[4]);

    P256PublicKey pk;
    require_copy(pk.data, pk_bytes, "public_key");
    std::array<uint8_t, p256_scalar_size> entropy;
    require_copy(entropy, entropy_bytes, "entropy");

    size_t const out_size = ecies_output_size(pt.size());
    std::vector<uint8_t> output(out_size);

    auto result = ecies_encrypt(pk, pt, output, entropy);
    if (result.empty()) {
        std::println(stderr, "error: ecies_encrypt failed");
        std::exit(1);
    }
    hex_print(result);
    std::println("");
}

static void cmd_ecies_decrypt(int argc, char** argv)
{
    require_args(argc, 2, "ecies_decrypt");
    auto seed = hex_decode(argv[2]);
    SecureVectorGuard const guard_seed{seed};
    auto ct = hex_decode(argv[3]);

    std::array<uint8_t, p256_scalar_size> seed_arr;
    require_copy(seed_arr, seed, "seed");

    auto sk = p256_ecdsa_keypair_from_seed(seed_arr);
    std::vector<uint8_t> plaintext(ct.size());

    auto result = ecies_decrypt(sk, ct, plaintext);
    if (result.data() == nullptr) {
        std::println("fail");
    } else {
        std::print("ok ");
        hex_print(result);
        std::println("");
    }
}

//
// EECF ECC1 encrypted_payload command handlers (IEEE 1722-2025 17.3.2: V || T || C)
//

static void cmd_eecf_ecc1_encrypt(int argc, char** argv)
{  // NOLINT(statusbar-block-statements) CLI handler: decode arguments, run, print, like its siblings
    require_args(argc, 3, "eecf_ecc1_encrypt");
    auto pk_bytes = hex_decode(argv[2]);
    auto entropy_bytes = hex_decode(argv[3]);
    SecureVectorGuard const guard_entropy{entropy_bytes};
    auto pt = hex_decode(argv[4]);

    P256PublicKey pk;
    require_copy(pk.data, pk_bytes, "public_key");
    std::array<uint8_t, p256_scalar_size> entropy;
    require_copy(entropy, entropy_bytes, "entropy");

    std::vector<uint8_t> output(statusbar::crypto::avtp::eecf_ecc1_encrypted_size(pt.size()));

    auto result = statusbar::crypto::avtp::eecf_ecc1_encrypt_payload(pk, pt, output, entropy);
    if (!result) {
        std::println(stderr, "error: eecf_ecc1_encrypt failed");
        std::exit(1);
    }
    hex_print(*result);
    std::println("");
}

static void cmd_eecf_ecc1_decrypt(int argc, char** argv)
{  // NOLINT(statusbar-block-statements) CLI handler: decode arguments, run, print, like its siblings
    require_args(argc, 2, "eecf_ecc1_decrypt");
    auto seed = hex_decode(argv[2]);
    SecureVectorGuard const guard_seed{seed};
    auto payload = hex_decode(argv[3]);

    std::array<uint8_t, p256_scalar_size> seed_arr;
    require_copy(seed_arr, seed, "seed");

    auto sk = p256_ecdsa_keypair_from_seed(seed_arr);
    std::vector<uint8_t> plaintext(payload.size());

    auto result = statusbar::crypto::avtp::eecf_ecc1_decrypt_payload(sk, payload, plaintext);
    if (!result) {
        std::println("fail");
    } else {
        std::print("ok ");
        hex_print(*result);
        std::println("");
    }
}

//
// EECF ECC2 encrypted_payload command handlers (RFC 9180 HPKE base mode: enc || C || T)
//

static void cmd_eecf_ecc2_encrypt(int argc, char** argv)
{  // NOLINT(statusbar-block-statements) CLI handler: decode arguments, run, print, like its siblings
    require_args(argc, 4, "eecf_ecc2_encrypt");
    auto pk_bytes = hex_decode(argv[2]);
    auto ikm_bytes = hex_decode(argv[3]);
    SecureVectorGuard const guard_ikm{ikm_bytes};
    auto aad = hex_decode(argv[4]);
    auto pt = hex_decode(argv[5]);

    P256PublicKey pk;
    require_copy(pk.data, pk_bytes, "public_key");
    std::array<uint8_t, hpke_min_ikm_size> ikm_e;
    require_copy(ikm_e, ikm_bytes, "ikm_e");

    std::vector<uint8_t> output(statusbar::crypto::avtp::experimental::eecf_ecc2_encrypted_size(pt.size()));
    auto result = statusbar::crypto::avtp::experimental::eecf_ecc2_encrypt_payload(pk, aad, pt, output, ikm_e);
    if (!result) {
        std::println(stderr, "error: eecf_ecc2_encrypt failed");
        std::exit(1);
    }
    hex_print(*result);
    std::println("");
}

static void cmd_eecf_ecc2_decrypt(int argc, char** argv)
{  // NOLINT(statusbar-block-statements) CLI handler: decode arguments, run, print, like its siblings
    require_args(argc, 3, "eecf_ecc2_decrypt");
    auto seed = hex_decode(argv[2]);
    SecureVectorGuard const guard_seed{seed};
    auto aad = hex_decode(argv[3]);
    auto payload = hex_decode(argv[4]);

    std::array<uint8_t, p256_scalar_size> seed_arr;
    require_copy(seed_arr, seed, "seed");

    auto sk = p256_ecdsa_keypair_from_seed(seed_arr);
    std::vector<uint8_t> plaintext(payload.size());
    auto result = statusbar::crypto::avtp::experimental::eecf_ecc2_decrypt_payload(sk, aad, payload, plaintext);
    if (!result) {
        std::println("fail");
    } else {
        std::print("ok ");
        hex_print(*result);
        std::println("");
    }
}

//
// EECF ECC3 (RFC 9180 HPKE over X25519) and ESCF (IEEE 1722-2025 Clause 16) command handlers
//

static void cmd_eecf_ecc3_encrypt(int argc, char** argv)
{  // NOLINT(statusbar-block-statements) CLI handler: decode arguments, run, print, like its siblings
    require_args(argc, 4, "eecf_ecc3_encrypt");
    auto pk_bytes = hex_decode(argv[2]);
    auto ikm_bytes = hex_decode(argv[3]);
    SecureVectorGuard const guard_ikm{ikm_bytes};
    auto aad = hex_decode(argv[4]);
    auto pt = hex_decode(argv[5]);

    X25519PublicKey pk;
    require_copy(pk.data, pk_bytes, "x25519_pubkey");
    std::array<uint8_t, hpke_min_ikm_size> ikm_e;
    require_copy(ikm_e, ikm_bytes, "ikm_e");

    std::vector<uint8_t> output(statusbar::crypto::avtp::experimental::eecf_ecc3_encrypted_size(pt.size()));
    auto result = statusbar::crypto::avtp::experimental::eecf_ecc3_encrypt_payload(pk, aad, pt, output, ikm_e);
    if (!result) {
        std::println(stderr, "error: eecf_ecc3_encrypt failed");
        std::exit(1);
    }
    hex_print(*result);
    std::println("");
}

static void cmd_eecf_ecc3_decrypt(int argc, char** argv)
{  // NOLINT(statusbar-block-statements) CLI handler: decode arguments, run, print, like its siblings
    require_args(argc, 3, "eecf_ecc3_decrypt");
    auto ikm = hex_decode(argv[2]);
    SecureVectorGuard const guard_ikm{ikm};
    auto aad = hex_decode(argv[3]);
    auto payload = hex_decode(argv[4]);

    auto sk = hpke_x25519_derive_key_pair(ikm);
    if (!sk) {
        std::println(stderr, "error: ikm_r must be at least {} bytes", hpke_min_ikm_size);
        std::exit(1);
    }
    std::vector<uint8_t> plaintext(payload.size());
    auto result = statusbar::crypto::avtp::experimental::eecf_ecc3_decrypt_payload(*sk, aad, payload, plaintext);
    if (!result) {
        std::println("fail");
    } else {
        std::print("ok ");
        hex_print(*result);
        std::println("");
    }
}

static void cmd_hpke_x25519_keypair(int argc, char** argv)
{  // NOLINT(statusbar-block-statements) CLI handler: decode arguments, run, print, like its siblings
    require_args(argc, 1, "hpke_x25519_keypair");
    auto ikm = hex_decode(argv[2]);
    SecureVectorGuard const guard_ikm{ikm};
    auto sk = hpke_x25519_derive_key_pair(ikm);
    if (!sk) {
        std::println(stderr, "error: ikm must be at least {} bytes", hpke_min_ikm_size);
        std::exit(1);
    }
    hex_print(sk->data);
    std::print(" ");
    hex_print(sk->public_key.data);
    std::println("");
}

// The ESCF signed-message inputs shared by escf_sign and escf_verify: sig, key_id, timestamp, avtpdu.
struct EscfArgs
{
    uint8_t sig{};
    statusbar::ieee::Eui64 key_id{};
    uint64_t timestamp{};
    std::vector<uint8_t> avtpdu;
};

static auto parse_escf_args(char const* sig_hex, char const* key_id_hex, char const* timestamp_hex, char const* avtpdu_hex)
    -> EscfArgs
{  // NOLINT(statusbar-block-statements) CLI argument decoding: one fixed-size field per step
    EscfArgs args{};
    std::array<uint8_t, 1> sig{};
    require_copy(sig, hex_decode(sig_hex), "sig");
    args.sig = sig[0];
    std::array<uint8_t, 8> key_id{};
    require_copy(key_id, hex_decode(key_id_hex), "key_id");
    statusbar::span_load(args.key_id, std::span<uint8_t const>(key_id));
    std::array<uint8_t, 8> timestamp{};
    require_copy(timestamp, hex_decode(timestamp_hex), "timestamp");
    statusbar::ieee::octlet_t ts{};
    statusbar::span_load(ts, std::span<uint8_t const>(timestamp));
    args.timestamp = ts.get();
    args.avtpdu = hex_decode(avtpdu_hex);
    return args;
}

static void cmd_escf_sign(int argc, char** argv)
{  // NOLINT(statusbar-block-statements) CLI handler: decode arguments, run, print, like its siblings
    require_args(argc, 5, "escf_sign");
    auto const args = parse_escf_args(argv[2], argv[4], argv[5], argv[6]);
    auto seed = hex_decode(argv[3]);
    SecureVectorGuard const guard_seed{seed};
    std::array<uint8_t, 32> seed_arr{};
    require_copy(seed_arr, seed, "seed");

    std::optional<statusbar::crypto::avtp::EscfSignature> signature;
    if (args.sig == statusbar::crypto::avtp::escf_sig_ecssa) {
        signature = statusbar::crypto::avtp::escf_ecssa_sign(
            p256_ecdsa_keypair_from_seed(seed_arr), args.key_id, args.timestamp, args.avtpdu);
    } else if (args.sig == statusbar::crypto::avtp::experimental::escf_sig_ed25519) {
        signature = statusbar::crypto::avtp::experimental::escf_ed25519_sign(
            ed25519_keypair_from_seed(seed_arr), args.key_id, args.timestamp, args.avtpdu);
    } else {
        std::println(stderr, "error: sig must be 00 (ECSSA_DSA_EMSA1_SHA256) or 01 (ED25519)");
        std::exit(1);
    }
    if (!signature) {
        std::println(stderr, "error: escf_sign failed (AVTPDU over 1416 octets?)");
        std::exit(1);
    }
    hex_print(*signature);
    std::println("");
}

static void cmd_escf_verify(int argc, char** argv)
{  // NOLINT(statusbar-block-statements) CLI handler: decode arguments, run, print, like its siblings
    require_args(argc, 6, "escf_verify");
    auto const args = parse_escf_args(argv[2], argv[4], argv[5], argv[6]);
    auto pk_bytes = hex_decode(argv[3]);
    std::array<uint8_t, 64> signature{};
    require_copy(signature, hex_decode(argv[7]), "signature_value");

    bool ok = false;
    if (args.sig == statusbar::crypto::avtp::escf_sig_ecssa) {
        P256PublicKey pk;
        require_copy(pk.data, pk_bytes, "pubkey");
        ok = statusbar::crypto::avtp::escf_ecssa_verify(pk, args.key_id, args.timestamp, args.avtpdu, signature);
    } else if (args.sig == statusbar::crypto::avtp::experimental::escf_sig_ed25519) {
        Ed25519PublicKey pk;
        require_copy(pk.data, pk_bytes, "pubkey");
        ok = statusbar::crypto::avtp::experimental::escf_ed25519_verify(pk, args.key_id, args.timestamp, args.avtpdu, signature);
    } else {
        std::println(stderr, "error: sig must be 00 (ECSSA_DSA_EMSA1_SHA256) or 01 (ED25519)");
        std::exit(1);
    }
    std::println("{}", ok ? "ok" : "fail");
}

//
// X25519 ECIES command handlers
//

static void cmd_x25519_ecies_encrypt(int argc, char** argv)
{
    require_args(argc, 3, "x25519_ecies_encrypt");
    auto pk_bytes = hex_decode(argv[2]);
    auto entropy_bytes = hex_decode(argv[3]);
    SecureVectorGuard const guard_entropy{entropy_bytes};
    auto pt = hex_decode(argv[4]);

    X25519PublicKey pk;
    require_copy(pk.data, pk_bytes, "public_key");
    std::array<uint8_t, X25519PrivateKey::LENGTH> entropy;
    require_copy(entropy, entropy_bytes, "entropy");

    size_t const out_size = x25519_ecies_output_size(pt.size());
    std::vector<uint8_t> output(out_size);

    auto result = x25519_ecies_encrypt(pk, pt, output, entropy);
    if (result.empty()) {
        std::println(stderr, "error: x25519_ecies_encrypt failed");
        std::exit(1);
    }
    hex_print(result);
    std::println("");
}

static void cmd_x25519_ecies_decrypt(int argc, char** argv)
{
    require_args(argc, 2, "x25519_ecies_decrypt");
    auto seed = hex_decode(argv[2]);
    SecureVectorGuard const guard_seed{seed};
    auto ct = hex_decode(argv[3]);

    std::array<uint8_t, X25519PrivateKey::LENGTH> seed_arr;
    require_copy(seed_arr, seed, "seed");

    auto sk = x25519_keypair_from_seed(seed_arr);
    std::vector<uint8_t> plaintext(ct.size());

    auto result = x25519_ecies_decrypt(sk, ct, plaintext);
    if (result.data() == nullptr) {
        std::println("fail");
    } else {
        std::print("ok ");
        hex_print(result);
        std::println("");
    }
}

//
// PKCS#8 / SPKI command handlers
//

static void cmd_spki_export_p256(int argc, char** argv)
{
    require_args(argc, 1, "spki_export_p256");
    auto pk_bytes = hex_decode(argv[2]);

    P256PublicKey pk;
    require_copy(pk.data, pk_bytes, "public_key");

    auto der = spki_export_p256(pk);
    hex_print(der);
    std::println("");
}

static void cmd_spki_import_p256(int argc, char** argv)
{
    require_args(argc, 1, "spki_import_p256");
    auto der = hex_decode(argv[2]);

    auto pk = spki_import_p256(der);
    if (!pk) {
        std::println("fail");
    } else {
        std::print("ok ");
        hex_print(pk->data);
        std::println("");
    }
}

static void cmd_pkcs8_export_p256(int argc, char** argv)
{
    require_args(argc, 1, "pkcs8_export_p256");
    auto scalar = hex_decode(argv[2]);
    SecureVectorGuard const guard_scalar{scalar};

    std::array<uint8_t, p256_scalar_size> scalar_arr;
    require_copy(scalar_arr, scalar, "scalar");

    auto sk = p256_keypair_from_scalar(scalar_arr);
    if (!sk) {
        std::println(stderr, "error: invalid scalar");
        std::exit(1);
    }

    auto der = pkcs8_export_p256(*sk);
    hex_print(der);
    std::println("");
}

static void cmd_pkcs8_import_p256(int argc, char** argv)
{
    require_args(argc, 1, "pkcs8_import_p256");
    auto der = hex_decode(argv[2]);

    auto sk = pkcs8_import_p256(der);
    if (!sk) {
        std::println("fail");
    } else {
        std::print("ok ");
        hex_print(span<uint8_t const>(sk->data).first<P256PrivateKey::LENGTH>());
        std::print(" ");
        hex_print(sk->public_key.data);
        std::println("");
    }
}

static void cmd_spki_export_ed25519(int argc, char** argv)
{
    require_args(argc, 1, "spki_export_ed25519");
    auto pk_bytes = hex_decode(argv[2]);

    Ed25519PublicKey pk;
    require_copy(pk.data, pk_bytes, "public_key");

    auto der = spki_export_ed25519(pk);
    hex_print(der);
    std::println("");
}

static void cmd_spki_import_ed25519(int argc, char** argv)
{
    require_args(argc, 1, "spki_import_ed25519");
    auto der = hex_decode(argv[2]);

    auto pk = spki_import_ed25519(der);
    if (!pk) {
        std::println("fail");
    } else {
        std::print("ok ");
        hex_print(pk->data);
        std::println("");
    }
}

static void cmd_pkcs8_export_ed25519(int argc, char** argv)
{
    require_args(argc, 1, "pkcs8_export_ed25519");
    auto seed = hex_decode(argv[2]);
    SecureVectorGuard const guard_seed{seed};

    std::array<uint8_t, ed25519_seed_size> seed_arr;
    require_copy(seed_arr, seed, "seed");

    auto der = pkcs8_export_ed25519(seed_arr);
    hex_print(der);
    std::println("");
}

static void cmd_pkcs8_import_ed25519(int argc, char** argv)
{
    require_args(argc, 1, "pkcs8_import_ed25519");
    auto der = hex_decode(argv[2]);

    auto sk = pkcs8_import_ed25519(der);
    if (!sk) {
        std::println("fail");
    } else {
        std::print("ok ");
        hex_print(sk->public_key.data);
        std::println("");
    }
}

//
// Main dispatch
//

int main(int argc, char** argv)
{
    if (argc < 2) {
        usage();
        return 1;
    }

    std::string_view const cmd(argv[1]);

    if (cmd == "aes128_encrypt") {
        cmd_aes128_encrypt(argc, argv);
    } else if (cmd == "aes128_decrypt") {
        cmd_aes128_decrypt(argc, argv);
    } else if (cmd == "aes128_cmac") {
        cmd_aes128_cmac(argc, argv);
    } else if (cmd == "aes128_encrypt_hw") {
        cmd_aes128_encrypt_hw(argc, argv);
    } else if (cmd == "aes128_decrypt_hw") {
        cmd_aes128_decrypt_hw(argc, argv);
    } else if (cmd == "aes128_cmac_hw") {
        cmd_aes128_cmac_hw(argc, argv);
    } else if (cmd == "aes256_encrypt") {
        cmd_aes256_encrypt(argc, argv);
    } else if (cmd == "aes256_decrypt") {
        cmd_aes256_decrypt(argc, argv);
    } else if (cmd == "aes256_cmac") {
        cmd_aes256_cmac(argc, argv);
    } else if (cmd == "aes256_encrypt_hw") {
        cmd_aes256_encrypt_hw(argc, argv);
    } else if (cmd == "aes256_decrypt_hw") {
        cmd_aes256_decrypt_hw(argc, argv);
    } else if (cmd == "aes256_cmac_hw") {
        cmd_aes256_cmac_hw(argc, argv);
    } else if (cmd == "aes128_siv_encrypt") {
        cmd_aes128_siv_encrypt(argc, argv);
    } else if (cmd == "aes128_siv_decrypt") {
        cmd_aes128_siv_decrypt(argc, argv);
    } else if (cmd == "aes256_siv_encrypt") {
        cmd_aes256_siv_encrypt(argc, argv);
    } else if (cmd == "aes256_siv_decrypt") {
        cmd_aes256_siv_decrypt(argc, argv);
    } else if (cmd == "aes128_gcm_siv_encrypt") {
        cmd_aes128_gcm_siv_encrypt(argc, argv);
    } else if (cmd == "aes128_gcm_siv_decrypt") {
        cmd_aes128_gcm_siv_decrypt(argc, argv);
    } else if (cmd == "aes256_gcm_siv_encrypt") {
        cmd_aes256_gcm_siv_encrypt(argc, argv);
    } else if (cmd == "aes256_gcm_siv_decrypt") {
        cmd_aes256_gcm_siv_decrypt(argc, argv);
    } else if (cmd == "sha256") {
        cmd_sha256(argc, argv);
    } else if (cmd == "sha256_hw") {
        cmd_sha256_hw(argc, argv);
    } else if (cmd == "sha512") {
        cmd_sha512(argc, argv);
    } else if (cmd == "sha512_hw") {
        cmd_sha512_hw(argc, argv);
    } else if (cmd == "sha256_hmac") {
        cmd_sha256_hmac(argc, argv);
    } else if (cmd == "sha256_hmac_hw") {
        cmd_sha256_hmac_hw(argc, argv);
    } else if (cmd == "hkdf_extract") {
        cmd_hkdf_extract(argc, argv);
    } else if (cmd == "hkdf_expand") {
        cmd_hkdf_expand(argc, argv);
    } else if (cmd == "hkdf") {
        cmd_hkdf(argc, argv);
    } else if (cmd == "ed25519_pubkey") {
        cmd_ed25519_pubkey(argc, argv);
    } else if (cmd == "ed25519_sign") {
        cmd_ed25519_sign(argc, argv);
    } else if (cmd == "ed25519_verify") {
        cmd_ed25519_verify(argc, argv);
    } else if (cmd == "x25519_pubkey") {
        cmd_x25519_pubkey(argc, argv);
    } else if (cmd == "x25519") {
        cmd_x25519(argc, argv);
    } else if (cmd == "ed25519_to_x25519_pk") {
        cmd_ed25519_to_x25519_pk(argc, argv);
    } else if (cmd == "ed25519_to_x25519_sk") {
        cmd_ed25519_to_x25519_sk(argc, argv);
    } else if (cmd == "p256_ecdsa_pubkey") {
        cmd_p256_ecdsa_pubkey(argc, argv);
    } else if (cmd == "p256_ecdsa_sign") {
        cmd_p256_ecdsa_sign(argc, argv);
    } else if (cmd == "p256_ecdsa_verify") {
        cmd_p256_ecdsa_verify(argc, argv);
    } else if (cmd == "p256_ecdh") {
        cmd_p256_ecdh(argc, argv);
    } else if (cmd == "ecies_encrypt") {
        cmd_ecies_encrypt(argc, argv);
    } else if (cmd == "ecies_decrypt") {
        cmd_ecies_decrypt(argc, argv);
    } else if (cmd == "eecf_ecc1_encrypt") {
        cmd_eecf_ecc1_encrypt(argc, argv);
    } else if (cmd == "eecf_ecc1_decrypt") {
        cmd_eecf_ecc1_decrypt(argc, argv);
    } else if (cmd == "eecf_ecc2_encrypt") {
        cmd_eecf_ecc2_encrypt(argc, argv);
    } else if (cmd == "eecf_ecc2_decrypt") {
        cmd_eecf_ecc2_decrypt(argc, argv);
    } else if (cmd == "eecf_ecc3_encrypt") {
        cmd_eecf_ecc3_encrypt(argc, argv);
    } else if (cmd == "eecf_ecc3_decrypt") {
        cmd_eecf_ecc3_decrypt(argc, argv);
    } else if (cmd == "hpke_x25519_keypair") {
        cmd_hpke_x25519_keypair(argc, argv);
    } else if (cmd == "escf_sign") {
        cmd_escf_sign(argc, argv);
    } else if (cmd == "escf_verify") {
        cmd_escf_verify(argc, argv);
    } else if (cmd == "x25519_ecies_encrypt") {
        cmd_x25519_ecies_encrypt(argc, argv);
    } else if (cmd == "x25519_ecies_decrypt") {
        cmd_x25519_ecies_decrypt(argc, argv);
    } else if (cmd == "spki_export_p256") {
        cmd_spki_export_p256(argc, argv);
    } else if (cmd == "spki_import_p256") {
        cmd_spki_import_p256(argc, argv);
    } else if (cmd == "pkcs8_export_p256") {
        cmd_pkcs8_export_p256(argc, argv);
    } else if (cmd == "pkcs8_import_p256") {
        cmd_pkcs8_import_p256(argc, argv);
    } else if (cmd == "spki_export_ed25519") {
        cmd_spki_export_ed25519(argc, argv);
    } else if (cmd == "spki_import_ed25519") {
        cmd_spki_import_ed25519(argc, argv);
    } else if (cmd == "pkcs8_export_ed25519") {
        cmd_pkcs8_export_ed25519(argc, argv);
    } else if (cmd == "pkcs8_import_ed25519") {
        cmd_pkcs8_import_ed25519(argc, argv);
    } else if (cmd == "backend") {
        std::println("{}", statusbar::crypto::crypto_backend_summary());
    } else if ((cmd == "--help") || (cmd == "-h")) {
        usage();
    } else {
        std::println(stderr, "error: unknown command: {}", argv[1]);
        usage();
        return 1;
    }

    return 0;
}
