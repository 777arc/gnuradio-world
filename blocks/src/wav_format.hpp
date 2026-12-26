#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

// The WAV sample formats and headers behind Wav File Source and Wav File Sink.
//
// Upstream's two blocks are libsndfile, which is not in the WASM sysroot, and
// which would want a filesystem this runtime does not have. What they need of it
// for a WAV is small: scale a sample, and write a header. Parsing one is the
// editor's job (editor/src/wav-files.ts), because reading a File is asynchronous
// and a block's constructor is not.
//
// WAV is little-endian and so is WASM, hence the memcpy()s.
namespace wav {

enum class Encoding { PCM, FLOAT };

struct Format {
    unsigned channels = 1;
    unsigned sample_rate = 0;
    Encoding encoding = Encoding::PCM;
    unsigned bits = 16;

    unsigned bytes_per_sample() const { return bits / 8; }
    unsigned frame_bytes() const { return channels * bytes_per_sample(); }

    void validate() const
    {
        // block_align is a 16-bit field; upstream's own limit is 24 channels.
        if (channels < 1 || channels > 24)
            throw std::runtime_error("WAV: channel count must be from 1 to 24, not " +
                                     std::to_string(channels));
        const bool ok = encoding == Encoding::PCM
                            ? bits == 8 || bits == 16 || bits == 24 || bits == 32
                            : bits == 32 || bits == 64;
        if (!ok)
            throw std::runtime_error("WAV: unsupported sample size: " +
                                     std::to_string(bits) + " bits");
    }
};

template <typename T>
inline T load(const unsigned char* bytes)
{
    T value;
    std::memcpy(&value, bytes, sizeof(value));
    return value;
}

template <typename T>
inline void store(unsigned char* bytes, T value)
{
    std::memcpy(bytes, &value, sizeof(value));
}

// One sample to the [-1, 1) float libsndfile's sf_read_float() returns.
inline float decode(const unsigned char* bytes, const Format& format)
{
    if (format.encoding == Encoding::FLOAT)
        return format.bits == 32 ? load<float>(bytes)
                                 : static_cast<float>(load<double>(bytes));
    switch (format.bits) {
    case 8:   // the one unsigned width
        return (static_cast<int>(bytes[0]) - 128) / 128.0f;
    case 16:
        return load<std::int16_t>(bytes) / 32768.0f;
    case 24: {
        const std::uint32_t raw = static_cast<std::uint32_t>(bytes[0]) << 8 |
                                  static_cast<std::uint32_t>(bytes[1]) << 16 |
                                  static_cast<std::uint32_t>(bytes[2]) << 24;
        // Sign comes from the top byte of the 32-bit value, so scale by 2^31.
        return static_cast<float>(static_cast<std::int32_t>(raw) / 2147483648.0);
    }
    default:
        return static_cast<float>(load<std::int32_t>(bytes) / 2147483648.0);
    }
}

// The reverse, with sf_write_float()'s full-scale factors. A sample outside
// [-1, 1] is clipped rather than wrapped, and a NaN is silence.
inline void encode(float sample, unsigned char* bytes, const Format& format)
{
    if (format.encoding == Encoding::FLOAT) {
        if (format.bits == 32)
            store<float>(bytes, sample);
        else
            store<double>(bytes, sample);
        return;
    }
    const double clipped =
        std::isnan(sample) ? 0.0 : std::clamp(static_cast<double>(sample), -1.0, 1.0);
    const double full_scale = static_cast<double>((1LL << (format.bits - 1)) - 1);
    const auto value = static_cast<std::int32_t>(std::llrint(clipped * full_scale));
    switch (format.bits) {
    case 8:
        bytes[0] = static_cast<unsigned char>(value + 128);
        break;
    case 16:
        store<std::int16_t>(bytes, static_cast<std::int16_t>(value));
        break;
    case 24: {
        const auto raw = static_cast<std::uint32_t>(value);
        bytes[0] = static_cast<unsigned char>(raw);
        bytes[1] = static_cast<unsigned char>(raw >> 8);
        bytes[2] = static_cast<unsigned char>(raw >> 16);
        break;
    }
    default:
        store<std::int32_t>(bytes, value);
    }
}

// Everything in the file before the samples. Its length depends only on the
// format, never on `frames`, so a writer can reserve the space first and fill it
// in once the samples are counted.
//
// `rf64` is GRC's "64-bit WAV": the RIFF and data sizes move to a ds64 chunk.
inline std::string header(const Format& format, std::uint64_t frames, bool rf64)
{
    std::string out;
    const auto tag = [&](const char* four) { out.append(four, 4); };
    const auto put = [&](auto value) {
        out.append(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    const auto u16 = [&](std::uint32_t value) { put(static_cast<std::uint16_t>(value)); };
    // A field too small for its value reads as "until the end of the file",
    // which is what the common readers make of it, this project's own included.
    const auto u32 = [&](std::uint64_t value) {
        put(static_cast<std::uint32_t>(
            std::min<std::uint64_t>(value, std::numeric_limits<std::uint32_t>::max())));
    };

    const bool is_float = format.encoding == Encoding::FLOAT;
    const std::uint32_t header_bytes = 12 + (rf64 ? 36 : 0) + (is_float ? 26 + 12 : 24) + 8;
    const std::uint64_t data_bytes = frames * format.frame_bytes();
    // A chunk is padded to an even length; the pad is in the RIFF size only.
    const std::uint64_t riff_bytes = header_bytes - 8 + data_bytes + (data_bytes & 1);
    const std::uint32_t in_ds64 = std::numeric_limits<std::uint32_t>::max();

    tag(rf64 ? "RF64" : "RIFF");
    u32(rf64 ? in_ds64 : riff_bytes);
    tag("WAVE");
    if (rf64) {
        tag("ds64");
        u32(28);
        put(riff_bytes);
        put(data_bytes);
        put(frames);
        u32(0);   // no table of other oversized chunks
    }
    tag("fmt ");
    u32(is_float ? 18 : 16);
    u16(is_float ? 3 : 1);
    u16(format.channels);
    u32(format.sample_rate);
    u32(static_cast<std::uint64_t>(format.sample_rate) * format.frame_bytes());
    u16(format.frame_bytes());
    u16(format.bits);
    if (is_float) {
        u16(0);   // no format extension
        tag("fact");
        u32(4);
        u32(frames);
    }
    tag("data");
    u32(rf64 ? in_ds64 : data_bytes);
    return out;
}

} // namespace wav
