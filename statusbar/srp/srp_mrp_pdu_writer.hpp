#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The one writer of MRPDUs (IEEE 802.1Q-2022 10.8): it lays down the
/// ProtocolVersion, the Messages, their VectorAttributes and the EndMarks of
/// a PDU. MSRP and MVRP differ only in what a PduFormat tells the writer,
/// the same PduFormat that tells the reader (srp_mrp_pdu_reader.hpp). It
/// reads no clock, keeps no state between PDUs and allocates nothing.
///
/// What it writes is whole: a Message is written with its EndMark and, for
/// an application that has one, its AttributeListLength, or not at all; and
/// room is always kept for the EndMarks still owed, so a PDU never ends
/// short of them.

#include "statusbar/buffer/buffer.hpp"
#include "statusbar/srp/srp_mrp.hpp"
#include "statusbar/srp/srp_mrp_pdu_reader.hpp"
#include "statusbar/status/status.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <system_error>
#include <utility>

namespace statusbar::srp::mrp {

/// What became of a Message handed to PduWriter::message().
enum class PduMessageWrite : uint8_t
{
    Written,  ///< it is in the PDU, with its EndMark
    Empty,    ///< it had no vector to carry: the PDU is as it was
    Dropped,  ///< a vector of it did not go in: the PDU is as it was
};

namespace detail_pdu_writer {

/// The octets an EndMark takes.
inline constexpr size_t END_MARK_LENGTH = 2;

/// The octets of an AttributeListLength.
inline constexpr size_t LIST_LENGTH_LENGTH = 2;

/// The largest AttributeListLength and the largest NumberOfValues.
inline constexpr size_t MAX_LIST_LENGTH = 0xFFFF;

/// What fills the places of a vector's last ThreePackedEvents that hold no
/// value: "these values are encoded as the numeric value 0 on transmission
/// and are ignored on receipt" (IEEE 802.1Q-2022 10.8.2.10.1).
inline constexpr AttributeEvent UNUSED_EVENT{0};

/// The octets of @p value as they go on the wire.
template <class Wire>
[[nodiscard]] auto octets_of(Wire const& value) noexcept -> std::array<uint8_t, sizeof(Wire)>
{
    std::array<uint8_t, sizeof(Wire)> octets{};
    // NOLINTNEXTLINE(statusbar-unchecked-calls) the array is the value's size
    (void)store_unchecked(std::span<uint8_t>(octets), value);
    return octets;
}

/// @p value at the end of @p out, which the caller has checked has the room.
template <class Wire>
void put(MutableBuffer& out, Wire const& value) noexcept
{
    // NOLINTNEXTLINE(statusbar-unchecked-calls) each step of the writer tests for the room before it puts
    (void)store_unchecked(out.span_of_available_space(sizeof(Wire)), value);
    // NOLINTNEXTLINE(statusbar-unchecked-calls) each step of the writer tests for the room before it puts
    (void)out.advance_unchecked(sizeof(Wire));
}

/// @p count octets of zero at the end of @p out, which has the room.
inline void put_zeros(MutableBuffer& out, size_t const count) noexcept
{
    for (auto& octet : out.span_of_available_space(count)) {
        octet = 0;
    }
    // NOLINTNEXTLINE(statusbar-unchecked-calls) each step of the writer tests for the room before it puts
    (void)out.advance_unchecked(count);
}

/// @p out cut back to its first @p size octets.
inline void cut_back(MutableBuffer& out, size_t const size) noexcept
{
    out.set_span(out.get_span().first(size));
}

/// The PDU in @p out once its Messages are written: closed with its EndMark,
/// or, with no Message, nothing at all.
[[nodiscard]] inline auto close_pdu(MutableBuffer& out, size_t const message_count) noexcept -> std::span<uint8_t const>
{
    if (message_count == 0) {
        out.rewind();
    } else {
        put(out, doublet_t{END_MARK});
    }
    return out.get_span();
}

}  // namespace detail_pdu_writer

/// The octets of @p first_value as they go on the wire, for
/// PduMessageWriter::vector().
template <class FirstValue>
[[nodiscard]] auto first_value_octets(FirstValue const& first_value) noexcept -> std::array<uint8_t, sizeof(FirstValue)>
{
    return detail_pdu_writer::octets_of(first_value);
}

/// The vectors of one Message. PduWriter::message() makes it and hands it to
/// the caller's body.
class PduMessageWriter
{
  public:
    /// One VectorAttribute (IEEE 802.1Q 10.8.1.2): its header, its
    /// FirstValue, and one AttributeEvent for each of @p number_of_values
    /// values, the value at index i being event_at(i). For the type whose
    /// vectors carry FourPackedEvents, four_at(i) is the value's FourPackedType
    /// (0 to 3); for any other type four_at is not called.
    ///
    /// It goes in whole or not at all. It fails, writing nothing, when it
    /// has no room, when @p first_value is not the type's FirstValue length,
    /// or when @p number_of_values is 0 without @p leave_all (10.8.2.8 g) or
    /// more than 8191 (10.8.2.8 e).
    template <class EventAt, class FourAt>
    [[nodiscard]] auto vector(
        bool const leave_all,
        size_t const number_of_values,
        std::span<uint8_t const> const first_value,
        EventAt&& event_at,
        FourAt&& four_at) -> Status
    {
        if (auto const fits = vector_fits(leave_all, number_of_values, first_value.size()); !fits) {
            return fits;
        }
        put_vector_head(leave_all, number_of_values, first_value);
        put_three_packed(number_of_values, event_at);
        if (four_packed_) {
            put_four_packed(number_of_values, four_at);
        }
        ++vectors_;
        return success();
    }

    /// A VectorAttribute of a type with no FourPackedEvents.
    template <class EventAt>
    [[nodiscard]] auto vector(
        bool const leave_all, size_t const number_of_values, std::span<uint8_t const> const first_value, EventAt&& event_at)
        -> Status
    {
        return vector(leave_all, number_of_values, first_value, std::forward<EventAt>(event_at), [](size_t) { return uint8_t{0}; });
    }

    /// A LeaveAll that declares nothing: a vector of no values, whose
    /// FirstValue is there all the same, as zeros (IEEE 802.1Q 10.8.2.8 f).
    [[nodiscard]] auto leave_all() -> Status
    {
        if (auto const fits = vector_fits(true, 0, first_value_length_); !fits) {
            return fits;
        }
        detail_pdu_writer::put(out_, vector_header(true, 0));
        detail_pdu_writer::put_zeros(out_, first_value_length_);
        ++vectors_;
        return success();
    }

    /// The vectors written so far.
    [[nodiscard]] auto vector_count() const noexcept -> size_t { return vectors_; }

  private:
    friend class PduWriter;

    /// @p open says whether the Message's header went in; with none, no
    /// vector does.
    PduMessageWriter(MutableBuffer& out, size_t const first_value_length, bool const four_packed, bool const open) noexcept
        : out_{out}
        , first_value_length_{first_value_length}
        , four_packed_{four_packed}
        , open_{open}
    {}

    MutableBuffer& out_;
    size_t first_value_length_;
    bool four_packed_;
    bool open_;
    size_t list_begin_{out_.size()};
    size_t vectors_{0};

    [[nodiscard]] static auto vector_header(bool const leave_all, size_t const number_of_values) noexcept -> VectorAttributeHeader
    {
        VectorAttributeHeader header{};
        header.set(leave_all, static_cast<uint16_t>(number_of_values));
        return header;
    }

    /// The octets of a vector of @p number_of_values values.
    [[nodiscard]] auto vector_length(size_t const number_of_values) const noexcept -> size_t
    {
        size_t const four = four_packed_ ? fourpacked_octet_count(number_of_values) : 0;
        return VectorAttributeHeader::LENGTH + first_value_length_ + threepacked_octet_count(number_of_values) + four;
    }

    /// Whether the vector may be written: it is one the standard allows, and
    /// it fits with the two EndMarks that follow it, in a list no longer
    /// than an AttributeListLength can say.
    [[nodiscard]] auto vector_fits(
        bool const leave_all, size_t const number_of_values, size_t const first_value_size) const noexcept -> Status
    {
        bool const allowed = (number_of_values <= VECTOR_HEADER_NUMBER_OF_VALUES_MASK) && (leave_all || (number_of_values != 0));
        if ((!allowed) || (first_value_size != first_value_length_)) {
            return failure(std::errc::invalid_argument);
        }
        size_t const length = vector_length(number_of_values);
        size_t const list_length = out_.size() - list_begin_ + length + detail_pdu_writer::END_MARK_LENGTH;
        bool const room = open_ && ((length + (2 * detail_pdu_writer::END_MARK_LENGTH)) <= out_.available_space());
        return room && (list_length <= detail_pdu_writer::MAX_LIST_LENGTH) ? success() : failure(BufferError::insufficient_space);
    }

    void put_vector_head(bool const leave_all, size_t const number_of_values, std::span<uint8_t const> const first_value) noexcept
    {
        detail_pdu_writer::put(out_, vector_header(leave_all, number_of_values));
        // NOLINTNEXTLINE(statusbar-unchecked-calls) vector_fits() passed for this first value before the head is put
        out_.append_unchecked(first_value);
    }

    /// One octet for each three values, the places past the last value
    /// holding UNUSED_EVENT.
    template <class EventAt>
    void put_three_packed(size_t const number_of_values, EventAt& event_at)
    {
        auto const at = [&](size_t const i) { return i < number_of_values ? event_at(i) : detail_pdu_writer::UNUSED_EVENT; };
        for (size_t i = 0; i < number_of_values; i += 3) {
            detail_pdu_writer::put(out_, octet_t{pack3_events(at(i), at(i + 1), at(i + 2))});
        }
    }

    /// One octet for each four values, the places past the last value
    /// holding 0 (IEEE 802.1Q 10.8.2.10.2).
    template <class FourAt>
    void put_four_packed(size_t const number_of_values, FourAt& four_at)
    {
        auto const at = [&](size_t const i) { return i < number_of_values ? static_cast<uint8_t>(four_at(i)) : uint8_t{0}; };
        for (size_t i = 0; i < number_of_values; i += 4) {
            detail_pdu_writer::put(out_, octet_t{pack4_declarations(at(i), at(i + 1), at(i + 2), at(i + 3))});
        }
    }
};

/// The Messages of one PDU. write_pdu() makes it and hands it to the
/// caller's body.
class PduWriter
{
  public:
    /// One Message of @p attribute_type, a type the application defines. Its
    /// vectors are what @p body writes: body(PduMessageWriter&) -> Status.
    ///
    /// The Message stays, with its EndMark and its AttributeListLength, when
    /// body succeeds and has written a vector. When body fails, or writes
    /// none, the PDU is put back as it was before the call. A body with
    /// nothing to write is Empty even when the PDU has no room left.
    template <class Body>
    [[nodiscard]] auto message(uint8_t const attribute_type, Body&& body) -> PduMessageWrite
    {
        size_t const begin = out_.size();
        PduMessageWriter vectors = open_message(attribute_type);
        Status const wrote = std::forward<Body>(body)(vectors);
        if ((!wrote) || (vectors.vector_count() == 0)) {
            detail_pdu_writer::cut_back(out_, begin);
            return wrote ? PduMessageWrite::Empty : PduMessageWrite::Dropped;
        }
        close_message(vectors.list_begin_);
        return PduMessageWrite::Written;
    }

    /// The Messages written so far.
    [[nodiscard]] auto message_count() const noexcept -> size_t { return messages_; }

  private:
    template <class Body>
    friend auto write_pdu(MutableBuffer& out, PduFormat const& format, Body&& body) -> std::span<uint8_t const>;

    PduWriter(MutableBuffer& out, PduFormat const& format) noexcept
        : out_{out}
        , format_{format}
    {}

    MutableBuffer& out_;
    PduFormat const& format_;
    size_t messages_{0};

    /// The octets of a Message's header: the AttributeType, the
    /// AttributeLength and, for an application with one, the
    /// AttributeListLength.
    [[nodiscard]] auto header_length() const noexcept -> size_t
    {
        return AttributeListHeader::LENGTH + (format_.attribute_list_length ? detail_pdu_writer::LIST_LENGTH_LENGTH : 0);
    }

    /// The Message's header, when the type is defined and there is room for
    /// it and the two EndMarks after it; a writer of no vectors otherwise.
    [[nodiscard]] auto open_message(uint8_t const attribute_type) noexcept -> PduMessageWriter
    {
        size_t const first_value_length = format_.first_value_length(attribute_type);
        bool const four_packed = (format_.four_packed_type != 0) && (attribute_type == format_.four_packed_type);
        bool const room = (header_length() + (2 * detail_pdu_writer::END_MARK_LENGTH)) <= out_.available_space();
        bool const open = (first_value_length != 0) && room;
        if (open) {
            put_header(attribute_type, static_cast<uint8_t>(first_value_length));
        }
        return PduMessageWriter{out_, first_value_length, four_packed, open};
    }

    /// The AttributeListLength is written as 0 here and set by close_message().
    void put_header(uint8_t const attribute_type, uint8_t const first_value_length) noexcept
    {
        AttributeListHeader header{};
        header.attribute_type = attribute_type;
        header.attribute_length = first_value_length;
        detail_pdu_writer::put(out_, header);
        if (format_.attribute_list_length) {
            detail_pdu_writer::put(out_, doublet_t{0});
        }
    }

    /// The list's EndMark and, for an application with one, the
    /// AttributeListLength: the octets of the vectors and of that EndMark
    /// (IEEE 802.1Q 35.2.2.3). The Message is then one of the PDU's.
    void close_message(size_t const list_begin) noexcept
    {
        detail_pdu_writer::put(out_, doublet_t{END_MARK});
        if (format_.attribute_list_length) {
            auto const length = detail_pdu_writer::octets_of(doublet_t{static_cast<uint16_t>(out_.size() - list_begin)});
            // The offset is inside the header this Message wrote.
            (void)out_.store(list_begin - detail_pdu_writer::LIST_LENGTH_LENGTH, std::span<uint8_t const>(length));
        }
        ++messages_;
    }
};

/// Write into @p out the MRPDU of an application described by @p format:
/// the ProtocolVersion, the Messages @p body writes with the PduWriter it is
/// handed, and the PDU's EndMark. What @p out held before is discarded.
///
/// The PDU is returned, a span of @p out. With no Message written there is
/// no PDU: the span is empty, and so is @p out.
template <class Body>
[[nodiscard]] auto write_pdu(MutableBuffer& out, PduFormat const& format, Body&& body) -> std::span<uint8_t const>
{
    out.rewind();
    if (out.available_space() < (sizeof(octet_t) + detail_pdu_writer::END_MARK_LENGTH)) {
        return out.get_span();
    }
    detail_pdu_writer::put(out, octet_t{PROTOCOL_VERSION});
    PduWriter messages{out, format};
    std::forward<Body>(body)(messages);
    return detail_pdu_writer::close_pdu(out, messages.message_count());
}

}  // namespace statusbar::srp::mrp
