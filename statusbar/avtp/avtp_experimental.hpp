#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avtp_experimental.hpp
/// @brief EXPERIMENTAL values of the AEF, ESCF and EECF algorithm fields. None of them is in
/// IEEE Std 1722-2025: its Tables 51, 52 and 53 define value 0 and reserve 1 to F.
///
/// They are proposals, or this stack's own, and no working group has approved them. The
/// numbers may change, and another device may give the same number another meaning. Use them
/// for tests between devices you control, not in a product.
///
/// What the standard defines is in avtp_aef.hpp, avtp_escf.hpp and avtp_eecf.hpp, which do not
/// include this header. See avb/docs/IEEE_1722_CRYPTO_AMENDMENT.md.

#include "statusbar/avtp/avtp_aef.hpp"
#include "statusbar/avtp/avtp_eecf.hpp"
#include "statusbar/avtp/avtp_escf.hpp"

namespace statusbar::avtp::experimental {

/// AEF enc: AES-GCM-SIV (RFC 8452). Table 51 reserves this value.
inline constexpr AefEncMode aef_enc_aes_gcm_siv{0x01U};

/// ESCF sig: Ed25519 (RFC 8032 Section 5.1, no prehash, no context). Table 52 reserves this value.
inline constexpr EscfSigMode escf_sig_ed25519{0x01U};

/// EECF enc: ECC2, RFC 9180 HPKE base mode, DHKEM(P-256, HKDF-SHA256) / HKDF-SHA256 /
/// AES-256-GCM. Table 53 reserves this value.
inline constexpr EecfEncMode eecf_enc_ecc2{0x01U};

/// EECF enc: ECC3, RFC 9180 HPKE base mode, DHKEM(X25519, HKDF-SHA256) / HKDF-SHA256 /
/// AES-256-GCM. Table 53 reserves this value.
inline constexpr EecfEncMode eecf_enc_ecc3{0x02U};

}  // namespace statusbar::avtp::experimental
