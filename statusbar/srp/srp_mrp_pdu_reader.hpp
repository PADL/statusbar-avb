#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The one reader of MRPDUs (IEEE 802.1Q-2022 10.8): it walks the
/// ProtocolVersion, the Messages, their VectorAttributes and the EndMarks of
/// a PDU and hands each piece to a visitor. MSRP and MVRP differ only in what
/// a PduFormat tells the reader. It reads no clock, keeps no state and
/// allocates nothing.
///
/// An invalid field ends the read (Milan v1.3 4.2.7.1.2): what came before it
/// has been handed to the visitor, nothing after it is, in that AttributeList
/// or in any later Message.
///
/// The end of the PDU stands for an EndMark it does not hold (IEEE
/// 802.1Q-2022 10.8.1.2 f, 10.8.3.4 a): a PDU that ends after a whole
/// VectorAttribute, with no EndMark for its list or for itself, is read whole.
/// One that ends inside a field is not: the cut field is invalid (10.8.3.4 b),
/// and so is a single octet left over, which is neither an EndMark nor the
/// start of anything.
///
/// A PDU of a higher ProtocolVersion than ours is read as one of ours (IEEE
/// 802.1Q-2022 10.8.3.5 b), and none is lower than 0. A station of IEEE
/// 802.1Q-2022 sends its MSRPDUs with ProtocolVersion 1 to every neighbour
/// (35.2.2.3), the four attribute types of version 0 encoded as they always
/// were; its Messages of the types version 1 adds are passed over by their
/// AttributeListLength (10.8.3.5 c 1).

#include "statusbar/srp/srp_mrp.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

namespace statusbar::srp::mrp {

struct PduVector;

/// What an MRP application tells the reader of its PDUs.
struct PduFormat
{
    /// The FirstValue length of each AttributeType, indexed by type. A type
    /// past the end, or with 0, is one the application does not define.
    std::span<uint8_t const> first_value_lengths{};
    /// The AttributeType whose vectors carry FourPackedEvents after their
    /// ThreePackedEvents (MSRP Listener, IEEE 802.1Q 35.2.2.7.2); 0 for none.
    uint8_t four_packed_type{0};
    /// Whether each Message carries an AttributeListLength after its header
    /// (MSRP, IEEE 802.1Q 35.2.2.3). Without one a Message of a type the
    /// application does not define can be passed over only when its list is
    /// empty.
    bool attribute_list_length{false};
    /// What the application itself asks of a vector whose fields are whole,
    /// which the reader cannot know: that its values stay in the range the
    /// application defines, say. nullptr asks nothing. A vector turned down
    /// holds an invalid field, and nothing of it is handed on.
    bool (*vector_is_valid)(PduVector const& vector) noexcept {nullptr};

    /// The FirstValue length of @p attribute_type, 0 for a type not defined.
    [[nodiscard]] constexpr auto first_value_length(uint8_t const attribute_type) const noexcept -> size_t
    {
        return attribute_type < first_value_lengths.size() ? first_value_lengths[attribute_type] : 0;
    }
};

/// How the read of an MRPDU ended.
enum class PduRead : uint8_t
{
    Ended,      ///< at the PDU's EndMark
    RanOut,     ///< at the end of the PDU, which stands for the EndMark it lacks
    Malformed,  ///< at an invalid field (or too short to hold an EndMark)
    Empty,      ///< no octets at all: nothing was read
};

/// Whether a PDU read as @p read counts as malformed.
[[nodiscard]] constexpr auto is_malformed(PduRead const read) noexcept -> bool
{
    return read == PduRead::Malformed;
}

/// One Message's header.
struct PduMessage
{
    uint8_t attribute_type{0};
    uint8_t attribute_length{0};
};

/// One VectorAttribute's header, with the type of its Message.
struct PduVectorHeader
{
    uint8_t attribute_type{0};
    uint8_t attribute_length{0};
    bool leave_all{false};
    uint16_t number_of_values{0};
};

/// One whole VectorAttribute: its header, and its fields as spans of the PDU.
struct PduVector
{
    PduVectorHeader header{};
    std::span<uint8_t const> first_value{};   ///< AttributeLength octets
    std::span<uint8_t const> three_packed{};  ///< the ThreePackedEvents
    std::span<uint8_t const> four_packed{};   ///< the FourPackedEvents; empty for a type without them
};

/// One value of a vector: its index from the FirstValue and its events.
struct PduValue
{
    uint16_t index{0};
    AttributeEvent event{};
    uint8_t four_packed_event{0};  ///< 0 for a type without FourPackedEvents
};

/// The value at @p index of @p vector, which the caller keeps below the
/// vector's NumberOfValues. Its event is as sent: it may be none of the six.
[[nodiscard]] constexpr auto value_at(PduVector const& vector, uint16_t const index) noexcept -> PduValue
{
    AttributeEvent const event = nth_of_three(unpack3_events(vector.three_packed[index / 3]), index);
    uint8_t const four =
        vector.four_packed.empty() ? uint8_t{0} : nth_of_four(unpack4_declarations(vector.four_packed[index / 4]), index);
    return PduValue{.index = index, .event = event, .four_packed_event = four};
}

/// A visitor that does nothing. A visitor derives from it and hides the
/// calls it wants:
/// - message(): each Message header, before its list is read;
/// - vector_header(): each vector's header, before its FirstValue and
///   events are known to be whole (an application may act on the LeaveAll
///   here, which precedes any invalid field in the vector);
/// - vector(): each vector once its fields are known to be whole and the
///   application takes it (PduFormat::vector_is_valid);
/// - value(): each value of a vector in order, up to the first event that
///   is none of the six.
struct PduVisitor
{
    constexpr void message(PduMessage const& /*message*/) noexcept {}
    constexpr void vector_header(PduVectorHeader const& /*header*/) noexcept {}
    constexpr void vector(PduVector const& /*vector*/) noexcept {}
    constexpr void value(PduVector const& /*vector*/, PduValue const& /*value*/) noexcept {}
};

namespace detail_pdu_reader {

/// Where a VectorAttribute list stopped.
enum class ListEnd : uint8_t
{
    EndMark,  ///< at the list's EndMark, not yet passed
    RanOut,   ///< at the end of its bounds
    Invalid,  ///< at an invalid field
};

/// A Message's header and where its AttributeList begins.
struct MessageAt
{
    PduMessage message{};
    size_t list_begin{0};
};

/// Whether @p event is one of the six AttributeEvents (IEEE 802.1Q 10.8.2.5).
[[nodiscard]] constexpr auto is_attribute_event(AttributeEvent const event) noexcept -> bool
{
    return static_cast<uint8_t>(event) <= static_cast<uint8_t>(AttributeEvent::Lv);
}

/// The walk of one PDU.
template <class Visitor>
class Reader
{
  public:
    constexpr Reader(std::span<uint8_t const> const pdu, PduFormat const& format, Visitor& visitor) noexcept
        : pdu_{pdu}
        , format_{format}
        , visitor_{visitor}
    {}

    /// The Messages in order, up to the PDU's EndMark or its end.
    [[nodiscard]] constexpr auto read() -> PduRead
    {
        if (pdu_.empty()) {
            return PduRead::Empty;
        }
        if (pdu_.size() < 3) {  // the version and an EndMark at least
            return PduRead::Malformed;
        }
        size_t pos = 1;
        while (((pos + 2) <= pdu_.size()) && (read_doublet_at(pdu_, pos) != END_MARK)) {
            if (!read_message(pos)) {
                return PduRead::Malformed;
            }
        }
        if ((pos + 2) <= pdu_.size()) {
            return PduRead::Ended;
        }
        return pos == pdu_.size() ? PduRead::RanOut : PduRead::Malformed;
    }

  private:
    std::span<uint8_t const> pdu_;
    PduFormat const& format_;
    Visitor& visitor_;

    /// The Message at @p pos, with @p pos moved past it. False at an invalid field.
    [[nodiscard]] constexpr auto read_message(size_t& pos) -> bool
    {
        return format_.attribute_list_length ? read_counted_message(pos) : read_open_message(pos);
    }

    /// The header of the Message at @p pos, which the caller has checked is there.
    [[nodiscard]] constexpr auto message_at(size_t const pos) const noexcept -> PduMessage
    {
        AttributeListHeader header;
        // NOLINTNEXTLINE(statusbar-unchecked-calls) each caller tests that a message header remains at pos
        (void)load_unchecked(pdu_.subspan(pos), &header);
        return PduMessage{.attribute_type = header.attribute_type.get(), .attribute_length = header.attribute_length.get()};
    }

    /// Whether the vectors of @p message can be sized: its type is defined
    /// and its AttributeLength holds the type's FirstValue.
    [[nodiscard]] constexpr auto sized(PduMessage const& message) const noexcept -> bool
    {
        size_t const length = format_.first_value_length(message.attribute_type);
        return (length != 0) && (message.attribute_length >= length);
    }

    //
    // A Message with an AttributeListLength (IEEE 802.1Q 35.2.2.3): the
    // next Message starts where the length says, whatever the list held.
    //

    /// The Message at @p pos with its list's end, or nullopt when its header
    /// or the AttributeListLength it gives runs past the PDU.
    [[nodiscard]] constexpr auto counted_message_at(size_t const pos) const noexcept -> std::optional<std::pair<MessageAt, size_t>>
    {
        if ((pos + AttributeListHeader::LENGTH + 2) > pdu_.size()) {
            return std::nullopt;
        }
        size_t const list_begin = pos + AttributeListHeader::LENGTH + 2;
        size_t const list_end = list_begin + read_doublet_at(pdu_, pos + AttributeListHeader::LENGTH);
        if (list_end > pdu_.size()) {
            return std::nullopt;
        }
        return std::pair{MessageAt{.message = message_at(pos), .list_begin = list_begin}, list_end};
    }

    [[nodiscard]] constexpr auto read_counted_message(size_t& pos) -> bool
    {
        auto const at = counted_message_at(pos);
        if (!at) {
            return false;
        }
        pos = at->second;
        visitor_.message(at->first.message);
        return read_counted_list(at->first, pdu_.first(at->second));
    }

    /// A type not defined is passed over whole; a defined one whose
    /// AttributeLength is short of its FirstValue is invalid, and so is a
    /// list that ends without its EndMark, unless it ends where the PDU does.
    [[nodiscard]] constexpr auto read_counted_list(MessageAt const& at, std::span<uint8_t const> const list) -> bool
    {
        if (format_.first_value_length(at.message.attribute_type) == 0) {
            return true;
        }
        if (!sized(at.message)) {
            return false;
        }
        size_t pos = at.list_begin;
        ListEnd const end = read_list(at.message, list, pos);
        return (end == ListEnd::EndMark) || ((end == ListEnd::RanOut) && (list.size() == pdu_.size()));
    }

    //
    // A Message with no AttributeListLength: its list runs to its EndMark,
    // or to the end of the PDU.
    //

    [[nodiscard]] constexpr auto read_open_message(size_t& pos) -> bool
    {
        if ((pos + AttributeListHeader::LENGTH) > pdu_.size()) {
            return false;
        }
        PduMessage const message = message_at(pos);
        pos += AttributeListHeader::LENGTH;
        visitor_.message(message);
        return read_open_list(message, pos);
    }

    [[nodiscard]] constexpr auto read_open_list(PduMessage const& message, size_t& pos) -> bool
    {
        ListEnd const end = read_list(message, pdu_, pos);
        if (end == ListEnd::EndMark) {
            pos += 2;
        }
        return end != ListEnd::Invalid;
    }

    //
    // Both: the VectorAttributes of a list.
    //

    /// The vectors from @p pos up to the list's EndMark or the end of @p list.
    /// One octet left at the end is invalid: it holds no VectorHeader.
    [[nodiscard]] constexpr auto read_list(PduMessage const& message, std::span<uint8_t const> const list, size_t& pos) -> ListEnd
    {
        while ((pos + 2) <= list.size()) {
            if (read_doublet_at(list, pos) == END_MARK) {
                return ListEnd::EndMark;
            }
            if (!read_vector(message, list, pos)) {
                return ListEnd::Invalid;
            }
        }
        return pos == list.size() ? ListEnd::RanOut : ListEnd::Invalid;
    }

    /// The vector at @p pos, which holds its header, with @p pos moved past
    /// it. False when it cannot be sized, overruns @p list, is one the
    /// application turns down, or holds an event that is none of the six.
    [[nodiscard]] constexpr auto read_vector(PduMessage const& message, std::span<uint8_t const> const list, size_t& pos) -> bool
    {
        if (!sized(message)) {
            return false;
        }
        PduVectorHeader const header = vector_header_at(message, list, pos);
        pos += VectorAttributeHeader::LENGTH;
        visitor_.vector_header(header);
        auto const vector = vector_fields(header, list, pos);
        return vector.has_value() && taken(*vector) && read_values(*vector);
    }

    /// Whether the application takes @p vector (PduFormat::vector_is_valid).
    [[nodiscard]] constexpr auto taken(PduVector const& vector) const noexcept -> bool
    {
        return (format_.vector_is_valid == nullptr) || format_.vector_is_valid(vector);
    }

    [[nodiscard]] static constexpr auto vector_header_at(
        PduMessage const& message, std::span<uint8_t const> const list, size_t const pos) noexcept -> PduVectorHeader
    {
        VectorAttributeHeader header;
        // NOLINTNEXTLINE(statusbar-unchecked-calls) read_list() goes on only while a vector header remains at pos
        (void)load_unchecked(list.subspan(pos), &header);
        return PduVectorHeader{
            .attribute_type = message.attribute_type,
            .attribute_length = message.attribute_length,
            .leave_all = header.get_leave_all(),
            .number_of_values = header.get_number_of_values()};
    }

    /// The octets of each field of the vector @p header heads.
    struct FieldSizes
    {
        size_t first_value{0};
        size_t three_packed{0};
        size_t four_packed{0};

        [[nodiscard]] constexpr auto total() const noexcept -> size_t { return first_value + three_packed + four_packed; }
    };

    [[nodiscard]] constexpr auto field_sizes(PduVectorHeader const& header) const noexcept -> FieldSizes
    {
        bool const four = (format_.four_packed_type != 0) && (header.attribute_type == format_.four_packed_type);
        return FieldSizes{
            .first_value = header.attribute_length,
            .three_packed = threepacked_octet_count(header.number_of_values),
            .four_packed = four ? fourpacked_octet_count(header.number_of_values) : 0};
    }

    /// The fields of the vector @p header heads, from @p pos, with @p pos
    /// moved past them; nullopt when they run past @p list.
    [[nodiscard]] constexpr auto vector_fields(
        PduVectorHeader const& header, std::span<uint8_t const> const list, size_t& pos) const noexcept -> std::optional<PduVector>
    {
        FieldSizes const sizes = field_sizes(header);
        if ((pos + sizes.total()) > list.size()) {
            return std::nullopt;
        }
        auto const fields = list.subspan(pos, sizes.total());
        pos += fields.size();
        return PduVector{
            .header = header,
            .first_value = fields.first(sizes.first_value),
            .three_packed = fields.subspan(sizes.first_value, sizes.three_packed),
            .four_packed = fields.last(sizes.four_packed)};
    }

    /// The vector, then each of its values in order. False at the first
    /// event that is none of the six, with the values before it handed on.
    [[nodiscard]] constexpr auto read_values(PduVector const& vector) -> bool
    {
        visitor_.vector(vector);
        for (uint16_t i = 0; i < vector.header.number_of_values; ++i) {
            PduValue const value = value_at(vector, i);
            if (!is_attribute_event(value.event)) {
                return false;
            }
            visitor_.value(vector, value);
        }
        return true;
    }
};

}  // namespace detail_pdu_reader

/// Read the MRPDU @p pdu of an application described by @p format, handing
/// each Message, vector and value to @p visitor in wire order.
template <class Visitor>
[[nodiscard]] constexpr auto read_pdu(std::span<uint8_t const> const pdu, PduFormat const& format, Visitor& visitor) -> PduRead
{
    return detail_pdu_reader::Reader<Visitor>{pdu, format, visitor}.read();
}

}  // namespace statusbar::srp::mrp
