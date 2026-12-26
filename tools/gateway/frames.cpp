#include "tools/gateway/frames.h"

#include <bit>
#include <string>

namespace revenant::gateway {

namespace {

// Byte by byte, so the layout does not depend on the host.
class Writer {
public:
    explicit Writer(std::size_t reserve) { out_.reserve(reserve); }

    void u8(std::uint8_t v) { out_.push_back(v); }
    void u16(std::uint16_t v) { put(v, 2); }
    void u32(std::uint32_t v) { put(v, 4); }
    void i64(std::int64_t v) { put(static_cast<std::uint64_t>(v), 8); }
    void f32(float v) { put(std::bit_cast<std::uint32_t>(v), 4); }
    void f64(double v) { put(std::bit_cast<std::uint64_t>(v), 8); }
    void bytes(ByteView v) { out_.insert(out_.end(), v.begin(), v.end()); }

    [[nodiscard]] Bytes take() { return std::move(out_); }

private:
    void put(std::uint64_t v, int count)
    {
        for (int i = 0; i < count; ++i) {
            out_.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        }
    }
    Bytes out_;
};

// Reads past the end give zero and make ok() false, so a decoder reads the
// whole layout and asks once.
class Reader {
public:
    explicit Reader(ByteView data) : data_(data) {}

    [[nodiscard]] std::uint8_t u8() { return static_cast<std::uint8_t>(get(1)); }
    [[nodiscard]] std::uint16_t u16() { return static_cast<std::uint16_t>(get(2)); }
    [[nodiscard]] std::uint32_t u32() { return static_cast<std::uint32_t>(get(4)); }
    [[nodiscard]] std::int64_t i64() { return static_cast<std::int64_t>(get(8)); }
    [[nodiscard]] float f32() { return std::bit_cast<float>(u32()); }
    [[nodiscard]] double f64() { return std::bit_cast<double>(get(8)); }
    [[nodiscard]] Bytes bytes(std::size_t count)
    {
        if (count > data_.size() - at_) {
            ok_ = false;
            return {};
        }
        const ByteView part = data_.subspan(at_, count);
        at_ += count;
        return {part.begin(), part.end()};
    }
    [[nodiscard]] std::size_t left() const { return data_.size() - at_; }
    [[nodiscard]] bool ok() const { return ok_; }

private:
    [[nodiscard]] std::uint64_t get(std::size_t count)
    {
        if (count > data_.size() - at_) {
            ok_ = false;
            at_ = data_.size();
            return 0;
        }
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < count; ++i) {
            v |= std::uint64_t{data_[at_ + i]} << (8 * i);
        }
        at_ += count;
        return v;
    }
    ByteView data_;
    std::size_t at_ = 0;
    bool ok_ = true;
};

[[nodiscard]] std::unexpected<Error> short_frame(const char* what)
{
    return fail(std::string("the ") + what + " frame's length does not match its fields");
}

}  // namespace

Bytes encode_frame(FrameType type, ByteView body)
{
    Writer w(5 + body.size());
    w.u32(static_cast<std::uint32_t>(body.size() + 1));
    w.u8(static_cast<std::uint8_t>(type));
    w.bytes(body);
    return w.take();
}

Bytes encode_json_frame(std::string_view json)
{
    return encode_frame(FrameType::Json,
                        {reinterpret_cast<const std::uint8_t*>(json.data()), json.size()});
}

void FrameReader::feed(ByteView data)
{
    if (used_ != 0) {
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(used_));
        used_ = 0;
    }
    buffer_.insert(buffer_.end(), data.begin(), data.end());
}

Expected<std::optional<Frame>> FrameReader::next()
{
    if (buffered() < 4) {
        return std::optional<Frame>();
    }
    Reader head(ByteView(buffer_).subspan(used_, 4));
    const std::size_t length = head.u32();
    // Judged from the header alone, before a byte of it is waited for.
    if (length == 0 || length > limit_) {
        return fail("a frame of " + std::to_string(length) + " bytes is not accepted here");
    }
    if (buffered() < 4 + length) {
        return std::optional<Frame>();
    }
    Frame frame;
    frame.type = buffer_[used_ + 4];
    const auto begin = buffer_.begin() + static_cast<std::ptrdiff_t>(used_ + 5);
    frame.body.assign(begin, begin + static_cast<std::ptrdiff_t>(length - 1));
    used_ += 4 + length;
    return std::optional<Frame>(std::move(frame));
}

// ---- Spectrum ------------------------------------------------------------------

Bytes encode_spectrum(const SpectrumRow& row)
{
    const bool trace = !row.trace.empty() && row.trace.size() == row.px.size();
    Writer w(52 + row.px.size() * 2);
    w.u8(row.view);
    w.u8(static_cast<std::uint8_t>((row.flags & ~kRowTrace) | (trace ? kRowTrace : 0)));
    w.u16(0);
    w.u32(row.sequence);
    w.i64(row.time_ns);
    w.f64(row.left_hz);
    w.f64(row.span_hz);
    w.f32(row.zero_db);
    w.f32(row.step_db);
    w.f32(row.trace_zero_db);
    w.f32(row.trace_step_db);
    w.u32(static_cast<std::uint32_t>(row.px.size()));
    w.bytes(row.px);
    if (trace) {
        w.bytes(row.trace);
    }
    return w.take();
}

Expected<SpectrumRow> decode_spectrum(ByteView body)
{
    Reader r(body);
    SpectrumRow row;
    row.view = r.u8();
    row.flags = r.u8();
    static_cast<void>(r.u16());
    row.sequence = r.u32();
    row.time_ns = r.i64();
    row.left_hz = r.f64();
    row.span_hz = r.f64();
    row.zero_db = r.f32();
    row.step_db = r.f32();
    row.trace_zero_db = r.f32();
    row.trace_step_db = r.f32();
    const std::uint32_t width = r.u32();
    row.px = r.bytes(width);
    if ((row.flags & kRowTrace) != 0) {
        row.trace = r.bytes(width);
    }
    if (!r.ok() || r.left() != 0) {
        return short_frame("spectrum");
    }
    return row;
}

// ---- Sound ---------------------------------------------------------------------

Bytes encode_sound(const SoundPacket& packet)
{
    Writer w(13 + packet.opus.size());
    w.u32(packet.sequence);
    w.i64(packet.time_ns);
    w.u8(packet.channels);
    w.bytes(packet.opus);
    return w.take();
}

Expected<SoundPacket> decode_sound(ByteView body)
{
    Reader r(body);
    SoundPacket packet;
    packet.sequence = r.u32();
    packet.time_ns = r.i64();
    packet.channels = r.u8();
    packet.opus = r.bytes(r.left());
    if (!r.ok() || packet.opus.empty() || packet.channels < 1 || packet.channels > 2) {
        return short_frame("sound");
    }
    return packet;
}

// ---- Passband ------------------------------------------------------------------

Bytes encode_passband(const PassbandRow& row)
{
    const bool raw = !row.raw_bins.empty() && row.raw_bins.size() == row.bins.size();
    Writer w(53 + row.bins.size() * 2 + row.audio_bins.size());
    w.u32(row.vrx);
    w.u32(row.sequence);
    w.i64(row.time_ns);
    w.f64(row.first_bin_hz);
    w.f64(row.bin_hz);
    w.f32(row.zero_db);
    w.f32(row.step_db);
    w.f32(row.audio_zero_db);
    w.f32(row.audio_step_db);
    w.u16(static_cast<std::uint16_t>(row.bins.size()));
    w.u16(static_cast<std::uint16_t>(row.audio_bins.size()));
    w.u8(raw ? 1 : 0);
    w.bytes(row.bins);
    if (raw) {
        w.bytes(row.raw_bins);
    }
    w.bytes(row.audio_bins);
    return w.take();
}

Expected<PassbandRow> decode_passband(ByteView body)
{
    Reader r(body);
    PassbandRow row;
    row.vrx = r.u32();
    row.sequence = r.u32();
    row.time_ns = r.i64();
    row.first_bin_hz = r.f64();
    row.bin_hz = r.f64();
    row.zero_db = r.f32();
    row.step_db = r.f32();
    row.audio_zero_db = r.f32();
    row.audio_step_db = r.f32();
    const std::size_t bins = r.u16();
    const std::size_t audio = r.u16();
    const std::uint8_t flags = r.u8();
    row.bins = r.bytes(bins);
    if ((flags & 1) != 0) {
        row.raw_bins = r.bytes(bins);
    }
    row.audio_bins = r.bytes(audio);
    if (!r.ok() || r.left() != 0) {
        return short_frame("passband");
    }
    return row;
}

// ---- Image ---------------------------------------------------------------------

Bytes encode_image(const ImageRows& rows)
{
    Writer w(17 + rows.px.size());
    w.u32(rows.image);
    w.u32(rows.first_row);
    w.u16(rows.rows);
    w.u16(rows.flags);
    w.u32(rows.width);
    w.u8(rows.colour);
    w.bytes(rows.px);
    return w.take();
}

Expected<ImageRows> decode_image(ByteView body)
{
    Reader r(body);
    ImageRows rows;
    rows.image = r.u32();
    rows.first_row = r.u32();
    rows.rows = r.u16();
    rows.flags = r.u16();
    rows.width = r.u32();
    rows.colour = r.u8();
    const std::uint64_t each = std::uint64_t{rows.width} * (rows.colour == 1 ? 3U : 1U);
    rows.px = r.bytes(r.left());
    if (!r.ok() || rows.colour > 1 || each * rows.rows != rows.px.size()) {
        return short_frame("image");
    }
    return rows;
}

}  // namespace revenant::gateway
