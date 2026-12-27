// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/atdecc/atdecc_jdks.hpp"

#include <optional>
#include <string_view>

namespace statusbar::atdecc::jdks {

auto log_priority_name(uint8_t const priority) noexcept -> std::string_view
{
    switch (priority) {
        case log_priority::ERROR:
            return "Error";
        case log_priority::WARNING:
            return "Warning";
        case log_priority::INFO:
            return "Info";
        case log_priority::DEBUG1:
            return "Debug1";
        case log_priority::DEBUG2:
            return "Debug2";
        case log_priority::DEBUG3:
            return "Debug3";
        case log_priority::CONSOLE:
            return "Console";
        default:
            return "Unknown";
    }
}

auto generate_log_response(
    std::span<uint8_t> buffer, ConsoleCommandContext const& ctx, uint16_t& sequence_id, uint8_t log_detail, std::string_view text)
    -> size_t
{  // NOLINT(statusbar-block-statements) a long block that waits for a split
    using ieee::EthernetFrame;
    using statusbar::BufferSerializerBuilder;
    using statusbar::MutableBuffer;

    // Validate text length
    size_t const text_len = std::min(text.size(), LOG_MAX_TEXT_LEN);

    // Calculate frame size
    constexpr size_t ETH_HEADER_LEN = 14;  // Untagged ethernet frame
    size_t const frame_len =
        ETH_HEADER_LEN + AemDu::LENGTH + aem::AemControlPayloadHeader::LENGTH + LogBlobHeader::LENGTH + text_len;

    if (buffer.size() < frame_len) {
        return 0;
    }

    // Build Ethernet frame header (always multicast for log responses)
    EthernetFrame eth{};
    eth.dest_mac = MULTICAST_LOG;
    eth.src_mac = ctx.src_mac;
    eth.ethertype = avtp::AVTP_ETHERTYPE;

    // Build AEM header
    AemDu aem{};
    aem.subtype = AvtpSubtype::aecp;
    aem.set_message_type(AECP_MESSAGE_TYPE_AEM_RESPONSE);
    aem.set_status(AEM_STATUS_SUCCESS);
    // control_data_length = AEMDU fields after common header + control header + blob
    uint16_t const cdl =
        static_cast<uint16_t>(AemDu::AEM_DATA_LENGTH + aem::AemControlPayloadHeader::LENGTH + LogBlobHeader::LENGTH + text_len);
    aem.set_control_data_length(cdl);
    aem.target_entity_id = ctx.my_entity_id;
    aem.controller_entity_id = NOTIFICATIONS_CONTROLLER_ENTITY_ID;
    aem.sequence_id = sequence_id;
    aem.set_unsolicited(true);
    aem.set_command_code(AEM_COMMAND_SET_CONTROL);

    // Build SET_CONTROL header
    aem::AemControlPayloadHeader ctrl_hdr{};
    ctrl_hdr.descriptor_type = aem::DESCRIPTOR_CONTROL;
    ctrl_hdr.descriptor_index = ctx.descriptor_index;

    // Build Log blob header
    LogBlobHeader blob{};
    blob.vendor_eui64 = CONTROL_LOG_TEXT;
    blob.blob_size = static_cast<uint32_t>(text_len + 2);  // text + log_detail + reserved
    blob.log_detail = log_detail;
    blob.reserved = 0;

    // Serialize using BufferSerializerBuilder
    MutableBuffer mut_buf(buffer);
    BufferSerializerBuilder builder(mut_buf);
    builder.append(eth).append(aem).append(ctrl_hdr).append(blob);

    // Append text bytes
    if (text_len > 0) {
        // NOLINTNEXTLINE(statusbar-unchecked-calls) buffer was tested for the whole frame, this text included, at the top
        mut_buf.append_unchecked(make_const_span(text).first(text_len));
    }

    if (!builder) {
        return 0;
    }

    // Increment sequence ID on success
    ++sequence_id;

    return mut_buf.size();
}

auto generate_console_command(
    std::span<uint8_t> buffer, ConsoleCommandContext const& ctx, uint16_t& sequence_id, uint8_t log_detail, std::string_view text)
    -> size_t
{  // NOLINT(statusbar-block-statements) a long block that waits for a split
    using ieee::EthernetFrame;
    using statusbar::BufferSerializerBuilder;
    using statusbar::MutableBuffer;

    // Validate text length
    size_t const text_len = std::min(text.size(), LOG_MAX_TEXT_LEN);

    // Calculate frame size
    constexpr size_t ETH_HEADER_LEN = 14;  // Untagged ethernet frame
    size_t const frame_len =
        ETH_HEADER_LEN + AemDu::LENGTH + aem::AemControlPayloadHeader::LENGTH + LogBlobHeader::LENGTH + text_len;

    if (buffer.size() < frame_len) {
        return 0;
    }

    // Build Ethernet frame header
    EthernetFrame eth{};
    eth.dest_mac = ctx.dest_mac;
    eth.src_mac = ctx.src_mac;
    eth.ethertype = avtp::AVTP_ETHERTYPE;

    // Build AEM header
    AemDu aem{};
    aem.subtype = AvtpSubtype::aecp;
    aem.set_message_type(AECP_MESSAGE_TYPE_AEM_COMMAND);
    aem.set_status(AEM_STATUS_SUCCESS);
    uint16_t const cdl =
        static_cast<uint16_t>(AemDu::AEM_DATA_LENGTH + aem::AemControlPayloadHeader::LENGTH + LogBlobHeader::LENGTH + text_len);
    aem.set_control_data_length(cdl);
    aem.target_entity_id = ctx.target_entity_id;
    aem.controller_entity_id = ctx.my_entity_id;
    aem.sequence_id = sequence_id;
    aem.set_unsolicited(false);
    aem.set_command_code(AEM_COMMAND_SET_CONTROL);

    // Build SET_CONTROL header
    aem::AemControlPayloadHeader ctrl_hdr{};
    ctrl_hdr.descriptor_type = aem::DESCRIPTOR_CONTROL;
    ctrl_hdr.descriptor_index = ctx.descriptor_index;

    // Build Log blob header
    LogBlobHeader blob{};
    blob.vendor_eui64 = CONTROL_LOG_TEXT;
    blob.blob_size = static_cast<uint32_t>(text_len + 2);
    blob.log_detail = log_detail;
    blob.reserved = 0;

    // Serialize using BufferSerializerBuilder
    MutableBuffer mut_buf(buffer);
    BufferSerializerBuilder builder(mut_buf);
    builder.append(eth).append(aem).append(ctrl_hdr).append(blob);

    // Append text bytes
    if (text_len > 0) {
        // NOLINTNEXTLINE(statusbar-unchecked-calls) buffer was tested for the whole frame, this text included, at the top
        mut_buf.append_unchecked(make_const_span(text).first(text_len));
    }

    if (!builder) {
        return 0;
    }

    // Increment sequence ID on success
    ++sequence_id;

    return mut_buf.size();
}

namespace {

/// Where the parts of a log frame start: the AEMDU after the untagged Ethernet header, then the
/// control header, the blob header and the text. The text's offset is also the shortest log frame.
constexpr size_t LOG_FRAME_AEMDU_OFFSET = 14;
constexpr size_t LOG_FRAME_CONTROL_OFFSET = LOG_FRAME_AEMDU_OFFSET + 24;
constexpr size_t LOG_FRAME_BLOB_OFFSET = LOG_FRAME_CONTROL_OFFSET + 4;
constexpr size_t LOG_FRAME_TEXT_OFFSET = LOG_FRAME_BLOB_OFFSET + 14;

/// A wire structure loaded from a frame at an offset that the caller has checked the frame reaches.
template <typename T>
auto loaded_at(std::span<uint8_t const> data, size_t offset) noexcept -> T
{
    T value{};
    span_load(value, data.subspan(offset));
    return value;
}

/// True when the frame is long enough for a log blob and is an AEM SET_CONTROL of the given message type.
auto is_set_control(std::span<uint8_t const> data, uint8_t message_type) noexcept -> bool
{
    if (data.size() < LOG_FRAME_TEXT_OFFSET) {
        return false;
    }
    auto const aem = loaded_at<AemDu>(data, LOG_FRAME_AEMDU_OFFSET);
    if (aem.subtype != AvtpSubtype::aecp) {
        return false;
    }
    if (aem.message_type() != message_type) {
        return false;
    }
    return aem.command_code() == AEM_COMMAND_SET_CONTROL;
}

/// The blob header of a frame that is_set_control() accepted, when its vendor EUI-64 is
/// CONTROL_LOG_TEXT and its blob size is reasonable.
auto log_blob(std::span<uint8_t const> data) noexcept -> std::optional<LogBlobHeader>
{
    auto const blob = loaded_at<LogBlobHeader>(data, LOG_FRAME_BLOB_OFFSET);
    if (blob.vendor_eui64 != CONTROL_LOG_TEXT) {
        return std::nullopt;
    }
    uint32_t const blob_size = static_cast<uint32_t>(blob.blob_size);
    if ((blob_size < 2) || (blob_size > BLOB_MAX_SIZE)) {
        return std::nullopt;
    }
    return blob;
}

/// True when the frame is a SET_CONTROL of the given message type that carries a log blob.
/// The blob's header is copied to out_blob when that is not null.
auto is_log_frame(std::span<uint8_t const> data, uint8_t message_type, LogBlobHeader* out_blob) noexcept -> bool
{
    if (!is_set_control(data, message_type)) {
        return false;
    }
    auto const blob = log_blob(data);
    if (!blob) {
        return false;
    }
    if (out_blob != nullptr) {
        *out_blob = *blob;
    }
    return true;
}

/// Fill the message's entity IDs and sequence ID from the frame's AEM header.
void fill_from_aem(LogMessage& msg, AemDu const& aem) noexcept
{
    msg.target_entity_id = aem.target_entity_id;
    msg.controller_entity_id = aem.controller_entity_id;
    msg.source_entity_id = aem.target_entity_id;  // For responses, target is source
    msg.sequence_id = static_cast<uint16_t>(aem.sequence_id);
}

/// The text that follows the blob header: as long as the blob says, or empty when the frame does not hold it all.
auto log_text(std::span<uint8_t const> data, LogBlobHeader const& blob) noexcept -> std::string_view
{
    uint32_t const blob_size = static_cast<uint32_t>(blob.blob_size);
    size_t const text_len = (blob_size >= 2) ? (blob_size - 2) : 0;

    if ((text_len > 0) && ((LOG_FRAME_TEXT_OFFSET + text_len) <= data.size())) {
        return as_string_view(data.subspan(LOG_FRAME_TEXT_OFFSET, text_len));
    }
    return {};
}

/// Fill a log message from a frame that is_log_frame() accepted and the blob header it gave.
void fill_log_message(LogMessage& msg, std::span<uint8_t const> data, LogBlobHeader const& blob) noexcept
{
    fill_from_aem(msg, loaded_at<AemDu>(data, LOG_FRAME_AEMDU_OFFSET));
    auto const ctrl_hdr = loaded_at<aem::AemControlPayloadHeader>(data, LOG_FRAME_CONTROL_OFFSET);
    msg.descriptor_index = static_cast<uint16_t>(ctrl_hdr.descriptor_index);
    msg.log_detail = static_cast<uint8_t>(blob.log_detail);
    msg.text = log_text(data, blob);
}

}  // namespace

auto is_log_response(std::span<uint8_t const> data, LogBlobHeader* out_blob) noexcept -> bool
{
    return is_log_frame(data, AECP_MESSAGE_TYPE_AEM_RESPONSE, out_blob);
}

auto is_console_command(std::span<uint8_t const> data, LogBlobHeader* out_blob) noexcept -> bool
{
    return is_log_frame(data, AECP_MESSAGE_TYPE_AEM_COMMAND, out_blob);
}

auto parse_log_message(std::span<uint8_t const> data, LogMessage& msg) noexcept -> bool
{
    LogBlobHeader blob{};
    if ((!is_log_response(data, &blob)) && (!is_console_command(data, &blob))) {
        return false;
    }
    fill_log_message(msg, data, blob);
    return true;
}

}  // namespace statusbar::atdecc::jdks
