#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avtp_crypto_experimental.hpp
/// @brief EXPERIMENTAL security options that are not in IEEE Std 1722-2025 or IEEE Std
/// 1722.1-2021, and that no working group has approved:
///
///   AES-GCM-SIV   for AEF    (Table 51 of IEEE 1722-2025 reserves its value)
///   ED25519       for ESCF   (Table 52 reserves its value)
///   ECC2, ECC3    for EECF   (Table 53 reserves their values)
///   key types 4 to 9         (Table 7-181 of IEEE 1722.1-2021 reserves them)
///
/// The numbers and the formats may change, and another device may give the same number another
/// meaning. Use them for tests between devices you control, not in a product. The headers of
/// what the standards define do not include this one, and their functions refuse these values.
/// See avb/docs/IEEE_1722_CRYPTO_AMENDMENT.md.

#include "statusbar/avtp/avtp_experimental.hpp"
#include "statusbar/avtp_crypto/avtp_aem_frame.hpp"
#include "statusbar/avtp_crypto/avtp_crypto_pdu.hpp"
#include "statusbar/avtp_crypto/avtp_escf_frame.hpp"
#include "statusbar/avtp_crypto/avtp_keychain.hpp"
#include "statusbar/crypto/aes_gcm_siv/aes_gcm_siv.hpp"
#include "statusbar/crypto/hpke/hpke.hpp"
#include "statusbar/crypto/keys.hpp"
#include "statusbar/ieee/ieee_ethernet.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace statusbar::crypto::avtp::experimental {

// Key types

/// AES-SIV itself is in IEEE 1722-2025 Clause 13. These two numbers for its double-length keys
/// are not in IEEE 1722.1.
inline constexpr KeyType key_type_aes128_siv{4};       ///< AES-128-SIV combined key (32 bytes)
inline constexpr KeyType key_type_aes256_siv{5};       ///< AES-256-SIV combined key (64 bytes)
inline constexpr KeyType key_type_ed25519_public{6};   ///< Ed25519 public key (32 bytes)
inline constexpr KeyType key_type_ed25519_private{7};  ///< Ed25519 private key seed (32 bytes)
inline constexpr KeyType key_type_x25519_public{8};    ///< X25519 public key (32 bytes)
inline constexpr KeyType key_type_x25519_private{9};   ///< X25519 private key (32 bytes)

/// The key data size in bytes of one of the key types above, 0 for any other.
auto experimental_key_type_data_size(KeyType type) -> size_t;

// AES-GCM-SIV for AEF

/// AEF enc field value: AES-GCM-SIV (RFC 8452).
/// Wire format: encrypted_payload = nonce(12) || ciphertext || tag(16).
inline constexpr uint8_t aef_enc_aes_gcm_siv = static_cast<uint8_t>(statusbar::avtp::experimental::aef_enc_aes_gcm_siv);

/// Overhead bytes for AES-GCM-SIV encrypted payload: 12 (nonce) + 16 (tag) = 28.
inline constexpr size_t aef_gcm_siv_overhead = aes_gcm_siv_nonce_size + aes_gcm_siv_tag_size;

/// A 12-byte big-endian counter. The caller starts it at a random value, and
/// aef_gcm_siv_encrypt adds one after each use.
using AefNonceCounter = std::array<uint8_t, aes_gcm_siv_nonce_size>;

/// The encrypted_payload size for a plaintext of @p plaintext_size bytes.
constexpr auto aef_gcm_siv_encrypted_size(size_t const plaintext_size) -> size_t
{
    return aef_gcm_siv_overhead + plaintext_size;
}

/// The plaintext size of an encrypted_payload, 0 when it is too small to be one.
constexpr auto aef_gcm_siv_plaintext_size(size_t const encrypted_payload_size) -> size_t
{
    return (encrypted_payload_size >= aef_gcm_siv_overhead) ? (encrypted_payload_size - aef_gcm_siv_overhead) : 0;
}

/// Encrypt @p plaintext into an AEF encrypted_payload under an Aes128KeyEntry or
/// Aes256KeyEntry of @p keychain. The nonce is @p nonce_counter, which is then one higher.
/// @return The encrypted_payload within @p encrypted_payload_out, or nullopt when there is no
///         such key or the buffer is too small.
auto aef_gcm_siv_encrypt(
    SessionKeyChain const& keychain,
    KeyId const& key_id,
    std::span<uint8_t const> plaintext,
    std::span<uint8_t> encrypted_payload_out,
    std::span<uint8_t const> aad,
    AefNonceCounter& nonce_counter) -> std::optional<std::span<uint8_t const>>;

/// Decrypt an encrypted_payload that aef_gcm_siv_encrypt made.
/// @return The plaintext within @p plaintext_out, or nullopt when there is no such key, a size
///         does not fit, or the tag does not verify.
auto aef_gcm_siv_decrypt(
    SessionKeyChain const& keychain,
    KeyId const& key_id,
    std::span<uint8_t const> encrypted_payload,
    std::span<uint8_t> plaintext_out,
    std::span<uint8_t const> aad = {}) -> std::optional<std::span<uint8_t const>>;

// ED25519 for ESCF

/// ESCF sig field value: ED25519 (RFC 8032, no prehash, no context). signature_value is R || S.
inline constexpr uint8_t escf_sig_ed25519 = static_cast<uint8_t>(statusbar::avtp::experimental::escf_sig_ed25519);

/// ED25519 (proposal 16.4.2): RFC 8032 5.1.6 over the signed message, R || S.
auto escf_ed25519_sign(
    Ed25519PrivateKey const& sk,
    statusbar::ieee::Eui64 const& key_id,
    uint64_t signing_timestamp,
    std::span<uint8_t const> encapsulated_avtpdu) -> std::optional<EscfSignature>;

/// ED25519 (proposal 16.4.3): RFC 8032 5.1.7, which rejects a signature whose S is not below L.
auto escf_ed25519_verify(
    Ed25519PublicKey const& pk,
    statusbar::ieee::Eui64 const& key_id,
    uint64_t signing_timestamp,
    std::span<uint8_t const> encapsulated_avtpdu,
    std::span<uint8_t const, escf_signature_size> signature_value) -> bool;

/// Sign with the key_id's Ed25519 key and build the frame.
auto build_signed_escf_frame(
    std::span<uint8_t> out,
    statusbar::ieee::Eui48 const& dest_mac,
    statusbar::ieee::Eui48 const& src_mac,
    Ed25519PrivateKey const& sk,
    statusbar::ieee::Eui64 const& key_id,
    uint64_t signing_timestamp,
    std::span<uint8_t const> encapsulated_avtpdu) -> std::optional<std::span<uint8_t const>>;

/// Validate a parsed frame's signature: sig has to be ED25519 and the signature must verify.
auto escf_verify_frame(ParsedEscfFrame const& frame, Ed25519PublicKey const& pk) -> bool;

/// The Listener's gates of escf_verify_frame_at for an Ed25519 key.
auto escf_verify_frame_at(ParsedEscfFrame const& frame, Ed25519PublicKey const& pk, uint64_t now_ptp_ns, EscfReplayGuard& guard)
    -> EscfVerdict;

// ECC2 and ECC3 encrypted_payload (section 17.4 of the proposal)
//
// Both are RFC 9180 HPKE in base mode with HKDF-SHA256 and AES-256-GCM, one HPKE
// context per PDU (sequence number 0); they differ only in the KEM (Table 53a):
//   ECC2  DHKEM(P-256, HKDF-SHA256) 0x0010, Npk 65 (SEC1 uncompressed 0x04 || x || y)
//   ECC3  DHKEM(X25519, HKDF-SHA256) 0x0020, Npk 32 (the RFC 7748 u-coordinate)
// The encrypted_payload is
//   enc  the sender's ephemeral public key, Npk octets
//   C    the AES-256-GCM ciphertext of the 17.3.3 plaintext, as long as the plaintext
//   T    the AES-256-GCM tag, 16 octets
// The HPKE info is the fixed string for the enc value; the HPKE aad is the frame's
// 12-octet EECF header (subtype through key_id, with the final
// encrypted_payload_length), so the header is authenticated with the payload. A
// receiver discards an encrypted_payload shorter than Npk + 24 (enc, the 8-octet
// encryption_timestamp and the tag; 17.4.3 step 2). The recipient's static key
// pair for the suite is the one key_id identifies (17.2.4).

/// EECF enc field value: ECC2 (from statusbar::avtp).
inline constexpr uint8_t eecf_enc_ecc2 = static_cast<uint8_t>(statusbar::avtp::experimental::eecf_enc_ecc2);

/// EECF enc field value: ECC3 (from statusbar::avtp).
inline constexpr uint8_t eecf_enc_ecc3 = static_cast<uint8_t>(statusbar::avtp::experimental::eecf_enc_ecc3);

/// ECC2 / ECC3 HPKE AEAD: AES-256-GCM (RFC 9180 AEAD id 0x0002).
inline constexpr HpkeAead eecf_hpke_aead = HpkeAead::aes256_gcm;
inline constexpr HpkeAead eecf_ecc2_aead = eecf_hpke_aead;
inline constexpr HpkeAead eecf_ecc3_aead = eecf_hpke_aead;

/// ECC2 / ECC3 HPKE info strings (Table 53a).
inline constexpr std::string_view eecf_ecc2_info = "IEEE 1722 EECF ECC2";
inline constexpr std::string_view eecf_ecc3_info = "IEEE 1722 EECF ECC3";

/// enc sizes (Npk).
inline constexpr size_t eecf_ecc2_enc_size = hpke_p256_public_key_size;    // 65
inline constexpr size_t eecf_ecc3_enc_size = hpke_x25519_public_key_size;  // 32

/// T (AES-256-GCM tag) size.
inline constexpr size_t eecf_ecc2_tag_size = hpke_tag_size;  // 16
inline constexpr size_t eecf_ecc3_tag_size = hpke_tag_size;  // 16

/// Octets besides C (enc ahead of it, T behind it).
inline constexpr size_t eecf_ecc2_overhead = eecf_ecc2_enc_size + eecf_ecc2_tag_size;  // 81
inline constexpr size_t eecf_ecc3_overhead = eecf_ecc3_enc_size + eecf_ecc3_tag_size;  // 48

/// The smallest encrypted_payload that can carry a 17.3.3 plaintext: Npk + 24 (17.4.3 step 2).
inline constexpr size_t eecf_ecc2_min_framed_size = eecf_ecc2_overhead + eecf_timestamp_size;  // 89
inline constexpr size_t eecf_ecc3_min_framed_size = eecf_ecc3_overhead + eecf_timestamp_size;  // 56

/// The largest encapsulated AVTPDU one Ethernet frame carries: EncapMTU = MTU - 36 - Npk (17.4.4).
inline constexpr size_t eecf_ecc2_max_encapsulated_avtpdu_size =
    eecf_max_encrypted_payload_size - eecf_timestamp_size - eecf_ecc2_overhead;  // 1399
inline constexpr size_t eecf_ecc3_max_encapsulated_avtpdu_size =
    eecf_max_encrypted_payload_size - eecf_timestamp_size - eecf_ecc3_overhead;  // 1432
static_assert(eecf_ecc2_max_encapsulated_avtpdu_size == (eecf_mtu - 36 - eecf_ecc2_enc_size));
static_assert(eecf_ecc3_max_encapsulated_avtpdu_size == (eecf_mtu - 36 - eecf_ecc3_enc_size));

/// Size of the ECC2 / ECC3 encrypted_payload for a plaintext of @p plaintext_size octets.
constexpr auto eecf_ecc2_encrypted_size(size_t plaintext_size) -> size_t
{
    return plaintext_size + eecf_ecc2_overhead;
}
constexpr auto eecf_ecc3_encrypted_size(size_t plaintext_size) -> size_t
{
    return plaintext_size + eecf_ecc3_overhead;
}

/// True when @p encrypted_payload_size can be an ECC2 / ECC3 encrypted_payload: enc and T
/// (C may be empty), and at most what one frame carries.
constexpr auto eecf_ecc2_payload_size_is_valid(size_t encrypted_payload_size) -> bool
{
    return (encrypted_payload_size >= eecf_ecc2_overhead) && (encrypted_payload_size <= eecf_max_encrypted_payload_size);
}
constexpr auto eecf_ecc3_payload_size_is_valid(size_t encrypted_payload_size) -> bool
{
    return (encrypted_payload_size >= eecf_ecc3_overhead) && (encrypted_payload_size <= eecf_max_encrypted_payload_size);
}

/// The EECF header an ECC2 / ECC3 encrypted_payload of @p encrypted_payload_size octets
/// under @p key_id is bound to as HPKE aad: exactly what build_eecf_frame writes for that enc.
auto eecf_ecc2_header(statusbar::ieee::Eui64 const& key_id, size_t encrypted_payload_size) -> std::array<uint8_t, eecf_header_size>;
auto eecf_ecc3_header(statusbar::ieee::Eui64 const& key_id, size_t encrypted_payload_size) -> std::array<uint8_t, eecf_header_size>;

/// Encrypt a plaintext into an ECC2 (P-256) or ECC3 (X25519) encrypted_payload enc || C || T.
///
/// @param recipient_pk Recipient's public key for the suite (the key_id's key).
/// @param aad The 12-octet EECF header the payload travels under (eecf_ecc2_header /
///        eecf_ecc3_header), or any octet string for the payload-level tests and tools.
/// @param plaintext The 17.3.3 plaintext (encryption_timestamp || encapsulated_avtpdu),
///        or any octet string.
/// @param out Output buffer, at least eecf_eccN_encrypted_size(plaintext.size()).
/// @param ikm_e 32 octets of fresh randomness for the ephemeral key (HPKE DeriveKeyPair).
/// @return The encrypted_payload within @p out, or nullopt when the buffer is too
///         small, the result would not fit an EECF frame, or HPKE fails.
auto eecf_ecc2_encrypt_payload(
    P256PublicKey const& recipient_pk,
    std::span<uint8_t const> aad,
    std::span<uint8_t const> plaintext,
    std::span<uint8_t> out,
    std::span<uint8_t const, hpke_min_ikm_size> ikm_e) -> std::optional<std::span<uint8_t const>>;
auto eecf_ecc3_encrypt_payload(
    X25519PublicKey const& recipient_pk,
    std::span<uint8_t const> aad,
    std::span<uint8_t const> plaintext,
    std::span<uint8_t> out,
    std::span<uint8_t const, hpke_min_ikm_size> ikm_e) -> std::optional<std::span<uint8_t const>>;

/// Decrypt an ECC2 / ECC3 encrypted_payload (enc || C || T) to its plaintext.
///
/// @param sk Recipient's private key for the suite.
/// @param aad The 12-octet EECF header as received (ParsedEecfFrame::header).
/// @param encrypted_payload The EECF encrypted_payload as parsed from the frame.
/// @param plaintext_out Output buffer, at least encrypted_payload.size() - eecf_eccN_overhead.
/// @return The plaintext within @p plaintext_out, or nullopt when the payload size is
///         not the suite's shape, the buffer is too small, enc is not a usable key, or
///         the tag does not verify (the header or payload was altered).
auto eecf_ecc2_decrypt_payload(
    P256PrivateKey const& sk,
    std::span<uint8_t const> aad,
    std::span<uint8_t const> encrypted_payload,
    std::span<uint8_t> plaintext_out) -> std::optional<std::span<uint8_t const>>;
auto eecf_ecc3_decrypt_payload(
    X25519PrivateKey const& sk,
    std::span<uint8_t const> aad,
    std::span<uint8_t const> encrypted_payload,
    std::span<uint8_t> plaintext_out) -> std::optional<std::span<uint8_t const>>;

/// Encrypt an encapsulated AVTPDU with its encryption_timestamp (17.3.3) into an
/// ECC2 / ECC3 encrypted_payload bound to the EECF header for @p key_id. @p out must
/// hold eecf_eccN_encrypted_size(eecf_timestamp_size + encapsulated_avtpdu.size()); the
/// AVTPDU may be at most eecf_eccN_max_encapsulated_avtpdu_size octets.
auto eecf_ecc2_encrypt(
    P256PublicKey const& recipient_pk,
    statusbar::ieee::Eui64 const& key_id,
    uint64_t encryption_timestamp,
    std::span<uint8_t const> encapsulated_avtpdu,
    std::span<uint8_t> out,
    std::span<uint8_t const, hpke_min_ikm_size> ikm_e) -> std::optional<std::span<uint8_t const>>;
auto eecf_ecc3_encrypt(
    X25519PublicKey const& recipient_pk,
    statusbar::ieee::Eui64 const& key_id,
    uint64_t encryption_timestamp,
    std::span<uint8_t const> encapsulated_avtpdu,
    std::span<uint8_t> out,
    std::span<uint8_t const, hpke_min_ikm_size> ikm_e) -> std::optional<std::span<uint8_t const>>;

/// Decrypt an ECC2 / ECC3 encrypted_payload received under @p eecf_header and split the
/// 17.3.3 plaintext into its encryption_timestamp and encapsulated AVTPDU. A payload
/// shorter than eecf_eccN_min_framed_size is discarded (17.4.3 step 2). @p plaintext_out
/// must hold encrypted_payload.size() octets; the returned AVTPDU span views it.
auto eecf_ecc2_decrypt(
    P256PrivateKey const& sk,
    std::span<uint8_t const, eecf_header_size> eecf_header,
    std::span<uint8_t const> encrypted_payload,
    std::span<uint8_t> plaintext_out) -> std::optional<EecfPlaintext>;
auto eecf_ecc3_decrypt(
    X25519PrivateKey const& sk,
    std::span<uint8_t const, eecf_header_size> eecf_header,
    std::span<uint8_t const> encrypted_payload,
    std::span<uint8_t> plaintext_out) -> std::optional<EecfPlaintext>;

}  // namespace statusbar::crypto::avtp::experimental
