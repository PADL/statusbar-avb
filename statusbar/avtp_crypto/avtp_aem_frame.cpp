// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// IEEE 1722.1 AECP AEM frame builder/parser implementation.

#include "statusbar/avtp_crypto/avtp_aem_frame.hpp"

#include "statusbar/avtp_crypto/avtp_crypto_experimental.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/crypto/util/crypto_util_internal.hpp"
#include "statusbar/crypto/util/secure_array.hpp"

#include <algorithm>
#include <array>
#include <string_view>

namespace statusbar::crypto::avtp {

using internal::span_copy;
using statusbar::span_load;
using statusbar::span_store;
using std::span;

// Generic AEM frame builder

auto build_aem_frame(
    span<uint8_t> out,
    statusbar::ieee::Eui48 const& dest_mac,
    statusbar::ieee::Eui48 const& src_mac,
    uint8_t message_type,
    uint8_t status,
    statusbar::ieee::Eui64 const& target_entity_id,
    statusbar::ieee::Eui64 const& controller_entity_id,
    uint16_t sequence_id,
    uint16_t command_code,
    span<uint8_t const> payload) -> std::optional<span<uint8_t const>>
{
    size_t const frame_size = aem_payload_offset + payload.size();
    if (out.size() < frame_size) {
        return std::nullopt;
    }

    auto const cdl = static_cast<uint16_t>(aem_data_length + payload.size());

    // Ethernet header (14 bytes)
    span_store(out.subspan(0, 6), dest_mac);
    span_store(out.subspan(6, 6), src_mac);
    span_store(out.subspan(12, 2), statusbar::ieee::doublet_t{avtp_ethertype});

    // AemDu header (24 bytes)
    out[14] = aecp_subtype;
    out[15] = static_cast<uint8_t>(message_type & 0x0F);
    out[16] = static_cast<uint8_t>(((status & 0x1F) << 3) | ((cdl >> 8) & 0x07));
    out[17] = static_cast<uint8_t>(cdl & 0xFF);
    span_store(out.subspan(18, 8), target_entity_id);
    span_store(out.subspan(26, 8), controller_entity_id);
    span_store(out.subspan(34, 2), statusbar::ieee::doublet_t{sequence_id});
    span_store(out.subspan(36, 2), statusbar::ieee::doublet_t{static_cast<uint16_t>(command_code & 0x7FFF)});

    // Payload
    if (!payload.empty()) {
        span_copy(out.subspan(aem_payload_offset, payload.size()), payload);
    }

    return span<uint8_t const>(out.data(), frame_size);
}

// AUTH_GET_NONCE frame builders

auto build_auth_get_nonce_frame(
    span<uint8_t> out,
    statusbar::ieee::Eui48 const& dest_mac,
    statusbar::ieee::Eui48 const& src_mac,
    statusbar::ieee::Eui64 const& target_entity_id,
    statusbar::ieee::Eui64 const& controller_entity_id,
    uint16_t sequence_id,
    Nonce const& controller_nonce) -> std::optional<span<uint8_t const>>
{
    return build_aem_frame(
        out,
        dest_mac,
        src_mac,
        aecp_message_type_aem_command,
        aem_status_success,
        target_entity_id,
        controller_entity_id,
        sequence_id,
        aem_cmd_auth_get_nonce,
        controller_nonce.data);
}

auto build_auth_get_nonce_response_frame(
    span<uint8_t> out,
    statusbar::ieee::Eui48 const& dest_mac,
    statusbar::ieee::Eui48 const& src_mac,
    statusbar::ieee::Eui64 const& target_entity_id,
    statusbar::ieee::Eui64 const& controller_entity_id,
    uint16_t sequence_id,
    uint8_t status,
    Nonce const& controller_nonce,
    Nonce const& target_nonce) -> std::optional<span<uint8_t const>>
{
    // Assemble 16-byte payload: controller_nonce(8) + target_nonce(8)
    std::array<uint8_t, 2 * nonce_size> payload{};
    span_copy(span<uint8_t>(payload).subspan(0, nonce_size), controller_nonce.data);
    span_copy(span<uint8_t>(payload).subspan(nonce_size, nonce_size), target_nonce.data);

    return build_aem_frame(
        out,
        dest_mac,
        src_mac,
        aecp_message_type_aem_response,
        status,
        target_entity_id,
        controller_entity_id,
        sequence_id,
        aem_cmd_auth_get_nonce,
        payload);
}

// AUTH_ADD_KEY_NONCE frame builders

auto build_auth_add_key_nonce_frame(
    span<uint8_t> out,
    statusbar::ieee::Eui48 const& dest_mac,
    statusbar::ieee::Eui48 const& src_mac,
    statusbar::ieee::Eui64 const& target_entity_id,
    statusbar::ieee::Eui64 const& controller_entity_id,
    uint16_t sequence_id,
    span<uint8_t const> ecies_ciphertext) -> std::optional<span<uint8_t const>>
{
    return build_aem_frame(
        out,
        dest_mac,
        src_mac,
        aecp_message_type_aem_command,
        aem_status_success,
        target_entity_id,
        controller_entity_id,
        sequence_id,
        aem_cmd_auth_add_key_nonce,
        ecies_ciphertext);
}

auto build_auth_add_key_nonce_response_frame(
    span<uint8_t> out,
    statusbar::ieee::Eui48 const& dest_mac,
    statusbar::ieee::Eui48 const& src_mac,
    statusbar::ieee::Eui64 const& target_entity_id,
    statusbar::ieee::Eui64 const& controller_entity_id,
    uint16_t sequence_id,
    uint8_t status,
    Nonce const& controller_nonce,
    Nonce const& target_nonce,
    KeyId const& key_id) -> std::optional<span<uint8_t const>>
{
    // Assemble 24-byte payload: controller_nonce(8) + target_nonce(8) + key_id(8)
    std::array<uint8_t, (2 * nonce_size) + key_id_size> payload{};
    span_copy(span<uint8_t>(payload).subspan(0, nonce_size), controller_nonce.data);
    span_copy(span<uint8_t>(payload).subspan(nonce_size, nonce_size), target_nonce.data);
    span_copy(span<uint8_t>(payload).subspan((2 * nonce_size), key_id_size), key_id.data);

    return build_aem_frame(
        out,
        dest_mac,
        src_mac,
        aecp_message_type_aem_response,
        status,
        target_entity_id,
        controller_entity_id,
        sequence_id,
        aem_cmd_auth_add_key_nonce,
        payload);
}

// Frame parser

namespace {

/// The big-endian 16-bit field at `offset` of `frame`.
[[nodiscard]] auto doublet_at(span<uint8_t const> frame, size_t offset) -> statusbar::ieee::doublet_t
{
    statusbar::ieee::doublet_t field{};
    span_load(field, frame.subspan(offset, 2));
    return field;
}

/// Whether `frame` is long enough to hold an AEM common header and carries
/// the AVTP ethertype and the AECP subtype.
[[nodiscard]] auto carries_aecp(span<uint8_t const> frame) -> bool
{
    if (frame.size() < aem_payload_offset) {
        return false;
    }
    if (doublet_at(frame, 12) != avtp_ethertype) {
        return false;
    }
    return frame[14] == aecp_subtype;
}

/// Load the Ethernet header and the subtype octet that follows it.
void load_ethernet_header(ParsedAemFrame& result, span<uint8_t const> frame)
{
    span_load(result.dest_mac, frame.subspan(0, 6));
    span_load(result.src_mac, frame.subspan(6, 6));
    result.ethertype = doublet_at(frame, 12);
    result.subtype = frame[14];
}

/// Load the AECP common header: the message type, the status, the
/// control_data_length and the two entity IDs.
void load_aecp_header(ParsedAemFrame& result, span<uint8_t const> frame)
{
    result.message_type = static_cast<uint8_t>(frame[15] & 0x0F);
    // Bytes 16-17: status[15:11] | control_data_length[10:0]
    auto status_cdl = doublet_at(frame, 16);
    result.status = status_cdl.get_bits<uint8_t>(0xF800, 11);
    result.control_data_length = status_cdl.get_bits<uint16_t>(0x07FF);
    span_load(result.target_entity_id, frame.subspan(18, 8));
    span_load(result.controller_entity_id, frame.subspan(26, 8));
}

/// Load the AEM sequence_id and the command code without its U bit.
void load_aem_command(ParsedAemFrame& result, span<uint8_t const> frame)
{
    result.sequence_id = doublet_at(frame, 34);
    result.command_code = static_cast<uint16_t>(doublet_at(frame, 36).get() & 0x7FFF);
}

/// `parsed` with its payload bounded by the declared control_data_length,
/// not the frame extent (which may include Ethernet padding or trailing
/// bytes). control_data_length counts the octets after target_entity_id,
/// i.e. aem_data_length + payload; the inverse recovers the payload length.
/// Nothing is returned for a CDL that under-runs the AEM common header or
/// over-runs the received frame, so a consumer trusting the declared length
/// can never read past the buffer.
[[nodiscard]] auto with_declared_payload(ParsedAemFrame parsed, span<uint8_t const> frame) -> std::optional<ParsedAemFrame>
{
    if (parsed.control_data_length < aem_data_length) {
        return std::nullopt;
    }
    size_t const payload_len = parsed.control_data_length - aem_data_length;
    if ((aem_payload_offset + payload_len) > frame.size()) {
        return std::nullopt;
    }
    parsed.payload = frame.subspan(aem_payload_offset, payload_len);
    return parsed;
}

}  // namespace

auto parse_aem_frame(span<uint8_t const> frame) -> std::optional<ParsedAemFrame>
{
    if (!carries_aecp(frame)) {
        return std::nullopt;
    }

    ParsedAemFrame result{};
    load_ethernet_header(result, frame);
    load_aecp_header(result, frame);
    load_aem_command(result, frame);
    return with_declared_payload(result, frame);
}

// Payload extraction helpers

auto extract_auth_get_nonce(ParsedAemFrame const& frame) -> std::optional<Nonce>
{
    if (frame.payload.size() < nonce_size) {
        return std::nullopt;
    }
    Nonce nonce{};
    span_copy(nonce.data, frame.payload.subspan(0, nonce_size));
    return nonce;
}

auto extract_auth_get_nonce_response(ParsedAemFrame const& frame) -> std::optional<AuthGetNonceResponsePayload>
{
    if (frame.payload.size() < (2 * nonce_size)) {
        return std::nullopt;
    }
    AuthGetNonceResponsePayload result{};
    span_copy(result.controller_nonce.data, frame.payload.subspan(0, nonce_size));
    span_copy(result.target_nonce.data, frame.payload.subspan(nonce_size, nonce_size));
    return result;
}

auto extract_auth_add_key_nonce_ciphertext(ParsedAemFrame const& frame) -> span<uint8_t const>
{
    return frame.payload;
}

auto extract_auth_add_key_nonce_response(ParsedAemFrame const& frame) -> std::optional<AuthAddKeyNonceResponsePayload>
{
    if (frame.payload.size() < ((2 * nonce_size) + key_id_size)) {
        return std::nullopt;
    }
    AuthAddKeyNonceResponsePayload result{};
    span_copy(result.controller_nonce.data, frame.payload.subspan(0, nonce_size));
    span_copy(result.target_nonce.data, frame.payload.subspan(nonce_size, nonce_size));
    span_copy(result.key_id.data, frame.payload.subspan((2 * nonce_size), key_id_size));
    return result;
}

// EECF frame builder (IEEE 1722-2025 Clause 17)

auto build_eecf_frame(
    span<uint8_t> out,
    statusbar::ieee::Eui48 const& dest_mac,
    statusbar::ieee::Eui48 const& src_mac,
    uint8_t enc,
    statusbar::ieee::Eui64 const& key_id,
    span<uint8_t const> encrypted_payload) -> std::optional<span<uint8_t const>>
{
    size_t const frame_size = eecf_payload_offset + encrypted_payload.size();
    if (out.size() < frame_size) {
        return std::nullopt;
    }

    // Ethernet header (14 bytes)
    span_store(out.subspan(0, 6), dest_mac);
    span_store(out.subspan(6, 6), src_mac);
    span_store(out.subspan(12, 2), statusbar::ieee::doublet_t{avtp_ethertype});

    // EECF header (12 bytes) - use avtp::EecfPdu struct
    statusbar::avtp::EecfPdu eecf_hdr{};
    eecf_hdr.init(enc, key_id);
    eecf_hdr.set_encrypted_payload_length(static_cast<uint16_t>(encrypted_payload.size()));
    span_store(out.subspan(ethernet_header_size, statusbar::avtp::EecfPdu::HEADER_LENGTH), eecf_hdr);

    // Encrypted payload
    if (!encrypted_payload.empty()) {
        span_copy(out.subspan(eecf_payload_offset, encrypted_payload.size()), encrypted_payload);
    }

    return span<uint8_t const>(out.data(), frame_size);
}

// EECF frame parser

auto parse_eecf_frame(span<uint8_t const> frame) -> std::optional<ParsedEecfFrame>
{  // NOLINT(statusbar-block-statements) frame parse: Ethernet check, EECF header, one copy per field, bounds
    if (frame.size() < eecf_payload_offset) {
        return std::nullopt;
    }

    // Ethernet header
    statusbar::ieee::doublet_t ethertype{};
    span_load(ethertype, frame.subspan(12, 2));
    if (ethertype != avtp_ethertype) {
        return std::nullopt;
    }

    // Parse EECF header using avtp::EecfPdu
    auto eecf_opt = statusbar::avtp::eecf_parse_header(frame.subspan(ethernet_header_size));
    if (!eecf_opt) {
        return std::nullopt;
    }

    ParsedEecfFrame result{};
    span_load(result.dest_mac, frame.subspan(0, 6));
    span_load(result.src_mac, frame.subspan(6, 6));
    result.ethertype = ethertype;
    result.subtype = eecf_subtype;
    result.enc = eecf_opt->enc();
    result.encrypted_payload_length = eecf_opt->encrypted_payload_length();
    result.key_id = eecf_opt->key_id();
    result.header = frame.subspan(ethernet_header_size, eecf_header_size);

    // Bound the ciphertext by the declared encrypted_payload_length, not the frame
    // extent, and reject a length that over-runs the frame -- otherwise padding is
    // decrypted as ciphertext, or a consumer trusting the declared length reads
    // past the buffer.
    if ((eecf_payload_offset + result.encrypted_payload_length) > frame.size()) {
        return std::nullopt;
    }
    result.encrypted_payload = frame.subspan(eecf_payload_offset, result.encrypted_payload_length);

    return result;
}

// ECC1 encrypted_payload codec (IEEE 1722-2025 17.3.2 over IEEE 1363a-2004 11.3)

namespace {

/// In place: the 1363a triple V || C || T becomes the 17.3.2 payload V || T || C
/// (the trailing tag moves ahead of the ciphertext).
auto ecc1_triple_to_payload(span<uint8_t> buffer) -> void
{
    auto const tag_then_cipher = buffer.subspan(eecf_ecc1_v_size);
    std::rotate(tag_then_cipher.begin(), tag_then_cipher.end() - eecf_ecc1_tag_size, tag_then_cipher.end());
}

/// The 1363a triple V || C || T reassembled from a 17.3.2 payload V || T || C.
auto ecc1_payload_to_triple(span<uint8_t const> encrypted_payload, span<uint8_t> triple) -> void
{
    size_t const cipher_size = encrypted_payload.size() - eecf_ecc1_overhead;
    span_copy(triple.first(eecf_ecc1_v_size), encrypted_payload.first(eecf_ecc1_v_size));
    span_copy(triple.subspan(eecf_ecc1_v_size, cipher_size), encrypted_payload.subspan(eecf_ecc1_overhead, cipher_size));
    span_copy(triple.last(eecf_ecc1_tag_size), encrypted_payload.subspan(eecf_ecc1_v_size, eecf_ecc1_tag_size));
}

/// The 17.3.3 plaintext: encryption_timestamp (8 octets) then the encapsulated AVTPDU.
auto framed_plaintext(span<uint8_t> storage, uint64_t encryption_timestamp, span<uint8_t const> encapsulated_avtpdu)
    -> span<uint8_t const>
{
    auto const plaintext = storage.first(eecf_timestamp_size + encapsulated_avtpdu.size());
    span_store(plaintext.first(eecf_timestamp_size), statusbar::ieee::octlet_t{encryption_timestamp});
    span_copy(plaintext.subspan(eecf_timestamp_size), encapsulated_avtpdu);
    return plaintext;
}

/// A decrypted 17.3.3 plaintext split into encryption_timestamp and encapsulated AVTPDU.
auto split_plaintext(std::optional<span<uint8_t const>> const& plaintext) -> std::optional<EecfPlaintext>
{
    if ((!plaintext) || (plaintext->size() < eecf_timestamp_size)) {
        return std::nullopt;
    }
    statusbar::ieee::octlet_t timestamp{};
    span_load(timestamp, plaintext->first(eecf_timestamp_size));
    return EecfPlaintext{timestamp.get(), plaintext->subspan(eecf_timestamp_size)};
}

}  // namespace

auto eecf_ecc1_encrypt_payload(
    P256PublicKey const& recipient_pk,
    span<uint8_t const> plaintext,
    span<uint8_t> out,
    span<uint8_t const, p256_scalar_size> entropy) -> std::optional<span<uint8_t const>>
{
    size_t const size = eecf_ecc1_encrypted_size(plaintext.size());
    if ((size > eecf_max_encrypted_payload_size) || (out.size() < size)) {
        return std::nullopt;
    }

    // The library writes the 1363a triple V || C || T; 17.3.2 wants V, T, C.
    auto const triple = ecies_encrypt(recipient_pk, plaintext, out.first(size), entropy);
    if (triple.size() != size) {
        return std::nullopt;
    }
    ecc1_triple_to_payload(out.first(size));
    return out.first(size);
}

auto eecf_ecc1_decrypt_payload(P256PrivateKey const& sk, span<uint8_t const> encrypted_payload, span<uint8_t> plaintext_out)
    -> std::optional<span<uint8_t const>>
{
    if ((!eecf_ecc1_payload_size_is_valid(encrypted_payload.size())) || (plaintext_out.size() < encrypted_payload.size())) {
        return std::nullopt;
    }

    // Everything in the payload is public (it was on the wire), so a plain
    // stack buffer holds the reordered copy the library expects.
    std::array<uint8_t, eecf_max_encrypted_payload_size> triple_storage{};
    span<uint8_t> const triple(triple_storage.data(), encrypted_payload.size());
    ecc1_payload_to_triple(encrypted_payload, triple);

    auto const plaintext = ecies_decrypt(sk, triple, plaintext_out);
    return plaintext.data() == nullptr ? std::nullopt : std::optional{plaintext};
}

auto eecf_ecc1_encrypt(
    P256PublicKey const& recipient_pk,
    uint64_t encryption_timestamp,
    span<uint8_t const> encapsulated_avtpdu,
    span<uint8_t> out,
    span<uint8_t const, p256_scalar_size> entropy) -> std::optional<span<uint8_t const>>
{
    if (eecf_ecc1_encrypted_size(eecf_timestamp_size + encapsulated_avtpdu.size()) > eecf_max_encrypted_payload_size) {
        return std::nullopt;
    }

    SecureArray<eecf_max_encrypted_payload_size> plaintext_storage{};
    auto const plaintext = framed_plaintext(plaintext_storage, encryption_timestamp, encapsulated_avtpdu);
    return eecf_ecc1_encrypt_payload(recipient_pk, plaintext, out, entropy);
}

auto eecf_ecc1_decrypt(P256PrivateKey const& sk, span<uint8_t const> encrypted_payload, span<uint8_t> plaintext_out)
    -> std::optional<EecfPlaintext>
{
    return split_plaintext(eecf_ecc1_decrypt_payload(sk, encrypted_payload, plaintext_out));
}

namespace experimental {

// ECC2 and ECC3 encrypted_payload codecs (RFC 9180 HPKE base mode). Not in the standard: see
// avb/docs/IEEE_1722_CRYPTO_AMENDMENT.md, 17.4. One template over the
// suite; the KEM is selected by the key type the HPKE overloads see.

namespace {

auto as_bytes(std::string_view const text) -> span<uint8_t const>
{
    return {reinterpret_cast<uint8_t const*>(text.data()), text.size()};
}

struct Ecc2
{
    static constexpr uint8_t enc = eecf_enc_ecc2;
    static constexpr size_t enc_size = eecf_ecc2_enc_size;
    static constexpr size_t overhead = eecf_ecc2_overhead;
    static constexpr size_t min_framed_size = eecf_ecc2_min_framed_size;
    static constexpr std::string_view info = eecf_ecc2_info;
    using Pk = P256PublicKey;
    using Sk = P256PrivateKey;
};

struct Ecc3
{
    static constexpr uint8_t enc = eecf_enc_ecc3;
    static constexpr size_t enc_size = eecf_ecc3_enc_size;
    static constexpr size_t overhead = eecf_ecc3_overhead;
    static constexpr size_t min_framed_size = eecf_ecc3_min_framed_size;
    static constexpr std::string_view info = eecf_ecc3_info;
    using Pk = X25519PublicKey;
    using Sk = X25519PrivateKey;
};

template <class S>
auto hpke_header(statusbar::ieee::Eui64 const& key_id, size_t const encrypted_payload_size) -> std::array<uint8_t, eecf_header_size>
{
    statusbar::avtp::EecfPdu header{};
    header.init(S::enc, key_id);
    header.set_encrypted_payload_length(static_cast<uint16_t>(encrypted_payload_size));
    std::array<uint8_t, eecf_header_size> out{};
    span_store(out, header);
    return out;
}

/// Seal the plaintext behind enc in @p out (enc || C || T): C is sealed in place, T appended.
template <class S>
auto hpke_seal_payload(HpkeContext& context, span<uint8_t const> aad, span<uint8_t const> plaintext, span<uint8_t> out) -> bool
{
    auto const ciphertext = out.subspan(S::enc_size, plaintext.size());
    span_copy(ciphertext, plaintext);
    auto const tag = hpke_seal(context, aad, ciphertext);
    if (!tag) {
        return false;
    }
    span_copy(out.last(hpke_tag_size), span<uint8_t const>(*tag));
    return true;
}

template <class S>
auto hpke_encrypt_payload(
    typename S::Pk const& recipient_pk,
    span<uint8_t const> aad,
    span<uint8_t const> plaintext,
    span<uint8_t> out,
    span<uint8_t const, hpke_min_ikm_size> ikm_e) -> std::optional<span<uint8_t const>>
{
    size_t const size = plaintext.size() + S::overhead;
    if ((size > eecf_max_encrypted_payload_size) || (out.size() < size)) {
        return std::nullopt;
    }
    auto setup = hpke_setup_base_s(eecf_hpke_aead, recipient_pk, as_bytes(S::info), ikm_e);
    if (!setup) {
        return std::nullopt;
    }
    span_copy(out.first(S::enc_size), span<uint8_t const>(setup->enc));
    return hpke_seal_payload<S>(setup->context, aad, plaintext, out.first(size)) ? std::optional{out.first(size)} : std::nullopt;
}

template <class S>
auto hpke_decrypt_payload(
    typename S::Sk const& sk, span<uint8_t const> aad, span<uint8_t const> encrypted_payload, span<uint8_t> plaintext_out)
    -> std::optional<span<uint8_t const>>
{
    if ((encrypted_payload.size() < S::overhead) || (encrypted_payload.size() > eecf_max_encrypted_payload_size) ||
        (plaintext_out.size() < (encrypted_payload.size() - S::overhead))) {
        return std::nullopt;
    }
    auto context = hpke_setup_base_r(eecf_hpke_aead, encrypted_payload.template first<S::enc_size>(), sk, as_bytes(S::info));
    auto const plaintext = plaintext_out.first(encrypted_payload.size() - S::overhead);
    span_copy(plaintext, encrypted_payload.subspan(S::enc_size, plaintext.size()));
    if ((!context) || (!hpke_open(*context, aad, plaintext, encrypted_payload.template last<hpke_tag_size>()))) {
        return std::nullopt;
    }
    return plaintext;
}

template <class S>
auto hpke_encrypt_framed(
    typename S::Pk const& recipient_pk,
    statusbar::ieee::Eui64 const& key_id,
    uint64_t const encryption_timestamp,
    span<uint8_t const> encapsulated_avtpdu,
    span<uint8_t> out,
    span<uint8_t const, hpke_min_ikm_size> ikm_e) -> std::optional<span<uint8_t const>>
{
    size_t const size = eecf_timestamp_size + encapsulated_avtpdu.size() + S::overhead;
    if (size > eecf_max_encrypted_payload_size) {
        return std::nullopt;
    }
    SecureArray<eecf_max_encrypted_payload_size> plaintext_storage{};
    auto const plaintext = framed_plaintext(plaintext_storage, encryption_timestamp, encapsulated_avtpdu);
    return hpke_encrypt_payload<S>(recipient_pk, hpke_header<S>(key_id, size), plaintext, out, ikm_e);
}

// 17.4.3: step 2 (at least Npk + 24 octets), then SetupBaseR and Open with the header as aad.
template <class S>
auto hpke_decrypt_framed(
    typename S::Sk const& sk,
    span<uint8_t const, eecf_header_size> eecf_header,
    span<uint8_t const> encrypted_payload,
    span<uint8_t> plaintext_out) -> std::optional<EecfPlaintext>
{
    if (encrypted_payload.size() < S::min_framed_size) {
        return std::nullopt;
    }
    return split_plaintext(hpke_decrypt_payload<S>(sk, eecf_header, encrypted_payload, plaintext_out));
}

}  // namespace

auto eecf_ecc2_header(statusbar::ieee::Eui64 const& key_id, size_t const encrypted_payload_size)
    -> std::array<uint8_t, eecf_header_size>
{
    return hpke_header<Ecc2>(key_id, encrypted_payload_size);
}

auto eecf_ecc3_header(statusbar::ieee::Eui64 const& key_id, size_t const encrypted_payload_size)
    -> std::array<uint8_t, eecf_header_size>
{
    return hpke_header<Ecc3>(key_id, encrypted_payload_size);
}

auto eecf_ecc2_encrypt_payload(
    P256PublicKey const& recipient_pk,
    span<uint8_t const> aad,
    span<uint8_t const> plaintext,
    span<uint8_t> out,
    span<uint8_t const, hpke_min_ikm_size> ikm_e) -> std::optional<span<uint8_t const>>
{
    return hpke_encrypt_payload<Ecc2>(recipient_pk, aad, plaintext, out, ikm_e);
}

auto eecf_ecc3_encrypt_payload(
    X25519PublicKey const& recipient_pk,
    span<uint8_t const> aad,
    span<uint8_t const> plaintext,
    span<uint8_t> out,
    span<uint8_t const, hpke_min_ikm_size> ikm_e) -> std::optional<span<uint8_t const>>
{
    return hpke_encrypt_payload<Ecc3>(recipient_pk, aad, plaintext, out, ikm_e);
}

auto eecf_ecc2_decrypt_payload(
    P256PrivateKey const& sk, span<uint8_t const> aad, span<uint8_t const> encrypted_payload, span<uint8_t> plaintext_out)
    -> std::optional<span<uint8_t const>>
{
    return hpke_decrypt_payload<Ecc2>(sk, aad, encrypted_payload, plaintext_out);
}

auto eecf_ecc3_decrypt_payload(
    X25519PrivateKey const& sk, span<uint8_t const> aad, span<uint8_t const> encrypted_payload, span<uint8_t> plaintext_out)
    -> std::optional<span<uint8_t const>>
{
    return hpke_decrypt_payload<Ecc3>(sk, aad, encrypted_payload, plaintext_out);
}

auto eecf_ecc2_encrypt(
    P256PublicKey const& recipient_pk,
    statusbar::ieee::Eui64 const& key_id,
    uint64_t encryption_timestamp,
    span<uint8_t const> encapsulated_avtpdu,
    span<uint8_t> out,
    span<uint8_t const, hpke_min_ikm_size> ikm_e) -> std::optional<span<uint8_t const>>
{
    return hpke_encrypt_framed<Ecc2>(recipient_pk, key_id, encryption_timestamp, encapsulated_avtpdu, out, ikm_e);
}

auto eecf_ecc3_encrypt(
    X25519PublicKey const& recipient_pk,
    statusbar::ieee::Eui64 const& key_id,
    uint64_t encryption_timestamp,
    span<uint8_t const> encapsulated_avtpdu,
    span<uint8_t> out,
    span<uint8_t const, hpke_min_ikm_size> ikm_e) -> std::optional<span<uint8_t const>>
{
    return hpke_encrypt_framed<Ecc3>(recipient_pk, key_id, encryption_timestamp, encapsulated_avtpdu, out, ikm_e);
}

auto eecf_ecc2_decrypt(
    P256PrivateKey const& sk,
    span<uint8_t const, eecf_header_size> eecf_header,
    span<uint8_t const> encrypted_payload,
    span<uint8_t> plaintext_out) -> std::optional<EecfPlaintext>
{
    return hpke_decrypt_framed<Ecc2>(sk, eecf_header, encrypted_payload, plaintext_out);
}

auto eecf_ecc3_decrypt(
    X25519PrivateKey const& sk,
    span<uint8_t const, eecf_header_size> eecf_header,
    span<uint8_t const> encrypted_payload,
    span<uint8_t> plaintext_out) -> std::optional<EecfPlaintext>
{
    return hpke_decrypt_framed<Ecc3>(sk, eecf_header, encrypted_payload, plaintext_out);
}

}  // namespace experimental

}  // namespace statusbar::crypto::avtp
