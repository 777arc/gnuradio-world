#pragma once

#include "browser_file_sink.hpp"
#include "browser_file_source.hpp"
#include "wav_format.hpp"

#include <gnuradio/hier_block2.h>
#include <gnuradio/io_signature.h>
#include <gnuradio/sync_block.h>
#include <cstdint>
#include <memory>
#include <string>

// gr-blocks' Wav File Source and Wav File Sink, over the same browser file
// reader and writer File Source and SigMF Sink use.
//
// Each is a pair: one block that moves whole WAV frames between the ring and
// the disk, and one that converts between a frame and a float per channel.
// Keeping them apart is what leaves BrowserFileSource and BrowserFileSink
// knowing nothing about sample formats.

class WavDecoder : public gr::sync_block
{
public:
    using sptr = std::shared_ptr<WavDecoder>;
    static sptr make(const wav::Format& format, unsigned outputs)
    {
        return sptr(new WavDecoder(format, outputs));
    }

    int work(int noutput_items,
             gr_vector_const_void_star& input_items,
             gr_vector_void_star& output_items) override
    {
        const auto* frames = static_cast<const unsigned char*>(input_items[0]);
        for (std::size_t channel = 0; channel < output_items.size(); ++channel) {
            auto* out = static_cast<float*>(output_items[channel]);
            const auto* in = frames + channel * d_format.bytes_per_sample();
            for (int i = 0; i < noutput_items; ++i, in += d_format.frame_bytes())
                out[i] = wav::decode(in, d_format);
        }
        return noutput_items;
    }

private:
    WavDecoder(const wav::Format& format, unsigned outputs)
        : gr::sync_block("wav_decoder",
                         gr::io_signature::make(1, 1, format.frame_bytes()),
                         gr::io_signature::make(outputs, outputs, sizeof(float))),
          d_format(format)
    {
    }

    wav::Format d_format;
};

class WavFileSource : public gr::hier_block2
{
public:
    using sptr = std::shared_ptr<WavFileSource>;

    // `path` is bound to the samples alone: the editor slices the header off, so
    // a repeat pass starts on the first sample rather than back in the header.
    // `outputs` may be fewer than the file's channels, as upstream allows.
    static sptr make(const std::string& path,
                     const wav::Format& format,
                     unsigned outputs,
                     bool repeat)
    {
        format.validate();
        if (outputs < 1)
            throw std::runtime_error("Wav File Source: N Channels must be at least 1");
        if (outputs > format.channels)
            throw std::runtime_error(
                "Wav File Source: N Channels is " + std::to_string(outputs) +
                ", but the file has " + std::to_string(format.channels));
        return gnuradio::make_block_sptr<WavFileSource>(path, format, outputs, repeat);
    }

    WavFileSource(const std::string& path,
                  const wav::Format& format,
                  unsigned outputs,
                  bool repeat)
        : gr::hier_block2("wavfile_source",
                          gr::io_signature::make(0, 0, 0),
                          gr::io_signature::make(outputs, outputs, sizeof(float)))
    {
        auto reader = BrowserFileSource::make(format.frame_bytes(), path, repeat, 0, 0);
        auto decoder = WavDecoder::make(format, outputs);
        connect(reader, 0, decoder, 0);
        for (unsigned channel = 0; channel < outputs; ++channel)
            connect(decoder, channel, self(), channel);
    }
};

class WavEncoder : public gr::sync_block
{
public:
    using sptr = std::shared_ptr<WavEncoder>;
    static sptr make(const wav::Format& format) { return sptr(new WavEncoder(format)); }

    int work(int noutput_items,
             gr_vector_const_void_star& input_items,
             gr_vector_void_star& output_items) override
    {
        auto* frames = static_cast<unsigned char*>(output_items[0]);
        for (std::size_t channel = 0; channel < input_items.size(); ++channel) {
            const auto* in = static_cast<const float*>(input_items[channel]);
            auto* out = frames + channel * d_format.bytes_per_sample();
            for (int i = 0; i < noutput_items; ++i, out += d_format.frame_bytes())
                wav::encode(in[i], out, d_format);
        }
        return noutput_items;
    }

private:
    explicit WavEncoder(const wav::Format& format)
        : gr::sync_block(
              "wav_encoder",
              gr::io_signature::make(format.channels, format.channels, sizeof(float)),
              gr::io_signature::make(1, 1, format.frame_bytes())),
          d_format(format)
    {
    }

    wav::Format d_format;
};

// The header goes in front of the samples but counts them, so the writer worker
// leaves room for it at the start and fills it in from finish_payload().
class WavFileWriter : public BrowserFileSink
{
public:
    using sptr = std::shared_ptr<WavFileWriter>;
    static sptr make(const std::string& path, const wav::Format& format, bool rf64)
    {
        return sptr(new WavFileWriter(path, format, rf64));
    }

protected:
    int header_bytes() const override
    {
        return static_cast<int>(wav::header(d_format, 0, d_rf64).size());
    }

    // As hex: the payload crosses into JavaScript as a UTF-8 string.
    std::string finish_payload() override
    {
        static const char digits[] = "0123456789abcdef";
        if (!d_rf64 && items_written() * d_format.frame_bytes() > UINT32_MAX - 64)
            d_logger->error("Wav File Sink: the recording is over 4 GB, which a WAV "
                            "header cannot describe; use the 64-bit WAV format");
        std::string hex;
        for (const unsigned char byte : wav::header(d_format, items_written(), d_rf64)) {
            hex.push_back(digits[byte >> 4]);
            hex.push_back(digits[byte & 15]);
        }
        return hex;
    }

private:
    WavFileWriter(const std::string& path, const wav::Format& format, bool rf64)
        : BrowserFileSink("wavfile_sink", format.frame_bytes(), path),
          d_format(format),
          d_rf64(rf64)
    {
    }

    wav::Format d_format;
    bool d_rf64;
};

class WavFileSink : public gr::hier_block2
{
public:
    using sptr = std::shared_ptr<WavFileSink>;
    static sptr make(const std::string& path, const wav::Format& format, bool rf64)
    {
        format.validate();
        if (!format.sample_rate)
            throw std::runtime_error("Wav File Sink: Sample Rate must be positive");
        return gnuradio::make_block_sptr<WavFileSink>(path, format, rf64);
    }

    WavFileSink(const std::string& path, const wav::Format& format, bool rf64)
        : gr::hier_block2(
              "wavfile_sink",
              gr::io_signature::make(format.channels, format.channels, sizeof(float)),
              gr::io_signature::make(0, 0, 0))
    {
        auto encoder = WavEncoder::make(format);
        for (unsigned channel = 0; channel < format.channels; ++channel)
            connect(self(), channel, encoder, channel);
        connect(encoder, 0, WavFileWriter::make(path, format, rf64), 0);
    }
};
