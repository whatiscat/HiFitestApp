#include "wav_loader.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>

namespace hifitest {

namespace {

constexpr size_t kMaxWavBytes = 256u * 1024u * 1024u;

uint16_t read_u16le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_u32le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0])
         | (static_cast<uint32_t>(p[1]) << 8)
         | (static_cast<uint32_t>(p[2]) << 16)
         | (static_cast<uint32_t>(p[3]) << 24);
}

}  // namespace

bool load_wav_file(const std::string& path, WavData& out, std::string& error) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "cannot open file: " + path;
        return false;
    }

    std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)),
                              std::istreambuf_iterator<char>());
    if (data.size() < 44) {
        error = "file too small to be a WAV";
        return false;
    }
    if (data.size() > kMaxWavBytes) {
        error = "WAV too large (limit 256 MB)";
        return false;
    }
    if (std::memcmp(data.data(), "RIFF", 4) != 0 ||
        std::memcmp(data.data() + 8, "WAVE", 4) != 0) {
        error = "not a RIFF/WAVE file";
        return false;
    }

    uint16_t audio_format = 0;
    uint16_t channels = 0;
    uint32_t sample_rate = 0;
    uint16_t block_align = 0;
    const uint8_t* fmt_data = nullptr;
    uint32_t fmt_size = 0;
    const uint8_t* pcm = nullptr;
    size_t pcm_bytes = 0;

    size_t pos = 12;
    while (pos + 8 <= data.size()) {
        char id[5] = {0, 0, 0, 0, 0};
        std::memcpy(id, data.data() + pos, 4);
        const uint32_t sz = read_u32le(data.data() + pos + 4);
        pos += 8;
        if (pos + sz > data.size()) {
            error = "corrupt WAV chunk";
            return false;
        }
        if (std::string(id) == "fmt ") {
            if (sz < 16) {
                error = "fmt chunk too short";
                return false;
            }
            fmt_data = data.data() + pos;
            fmt_size = sz;
            audio_format = read_u16le(fmt_data + 0);
            channels = read_u16le(fmt_data + 2);
            sample_rate = read_u32le(fmt_data + 4);
            block_align = read_u16le(fmt_data + 12);
        } else if (std::string(id) == "data") {
            pcm = data.data() + pos;
            // Clamp oversized/streaming data chunks (some writers set size
            // to 0xFFFFFFFF) to the bytes actually present.
            pcm_bytes = std::min<size_t>(sz, data.size() - pos);
            break;
        }
        pos += sz + (sz & 1u);  // chunks are word-aligned
    }

    if (pcm == nullptr) {
        error = "no data chunk in WAV";
        return false;
    }
    if (fmt_data == nullptr) {
        error = "no fmt chunk in WAV";
        return false;
    }
    if (channels != 1 && channels != 2) {
        error = "only mono/stereo WAV supported (got " + std::to_string(channels) + " ch)";
        return false;
    }

    // Resolve the real sample encoding.
    //   1 = PCM, 3 = IEEE float, 6 = A-law, 7 = µ-law, 0xFFFE = extensible.
    int real_format = audio_format;
    if (audio_format == 0xFFFE) {  // WAVE_FORMAT_EXTENSIBLE
        if (fmt_size < 40) {
            error = "extensible fmt chunk too short";
            return false;
        }
        // SubFormat GUID starts at fmt offset 24; its low 16 bits = format tag.
        real_format = read_u16le(fmt_data + 24);
    }

    // Use the file's real blockAlign (NOT bits/8) so 24-bit-in-32-bit and
    // other packed layouts are decoded correctly.
    const int bytes_per_sample = block_align / static_cast<int>(channels);
    if (bytes_per_sample <= 0) {
        error = "invalid block align";
        return false;
    }
    const size_t frames = pcm_bytes / block_align;
    if (frames == 0) {
        error = "empty audio data";
        return false;
    }

    WavData w;
    w.sample_rate = static_cast<int>(sample_rate);
    w.channels = channels;
    w.total_frames = static_cast<int>(frames);
    w.samples.reserve(frames * channels);

    if (real_format == 3) {  // IEEE float
        if (bytes_per_sample != 4 && bytes_per_sample != 8) {
            error = "only 32/64-bit float WAV supported";
            return false;
        }
        for (size_t i = 0; i < frames * channels; ++i) {
            const uint8_t* p = pcm + i * bytes_per_sample;
            if (bytes_per_sample == 4) {
                const uint32_t b = read_u32le(p);
                float f = 0.0f;
                std::memcpy(&f, &b, sizeof(f));
                w.samples.push_back(f);
            } else {
                const uint64_t b = static_cast<uint64_t>(read_u32le(p))
                                 | (static_cast<uint64_t>(read_u32le(p + 4)) << 32);
                double d = 0.0;
                std::memcpy(&d, &b, sizeof(d));
                w.samples.push_back(static_cast<float>(d));
            }
        }
    } else if (real_format == 1) {  // PCM
        for (size_t i = 0; i < frames; ++i) {
            for (int c = 0; c < channels; ++c) {
                const uint8_t* p = pcm + (i * block_align + c * bytes_per_sample);
                float v = 0.0f;
                switch (bytes_per_sample) {
                    case 1:
                        v = (static_cast<int>(p[0]) - 128) / 128.0f;  // unsigned 8-bit
                        break;
                    case 2:
                        v = static_cast<int16_t>(read_u16le(p)) / 32768.0f;
                        break;
                    case 3: {
                        const uint32_t u = (static_cast<uint32_t>(p[0]) << 8)
                                         | (static_cast<uint32_t>(p[1]) << 16)
                                         | (static_cast<uint32_t>(p[2]) << 24);
                        const int32_t s = static_cast<int32_t>(u) >> 8;  // sign-extend
                        v = s / 8388608.0f;
                        break;
                    }
                    case 4:
                        // Covers both true 32-bit and 24-in-32 (left-justified):
                        // reading the latter as int32 yields s<<8, /2^31 = s/2^23.
                        v = static_cast<int32_t>(read_u32le(p)) / 2147483648.0f;
                        break;
                    default:
                        error = "unsupported PCM sample width: " +
                                std::to_string(bytes_per_sample * 8) + " bits";
                        return false;
                }
                w.samples.push_back(v);
            }
        }
    } else if (real_format == 6 || real_format == 7) {
        error = "A-law/µ-law WAV not supported (convert to PCM)";
        return false;
    } else {
        error = "unsupported WAV encoding (format tag 0x" +
                [&] {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "%04x", real_format);
                    return std::string(buf);
                }() + ")";
        return false;
    }

    out = std::move(w);
    return true;
}

}  // namespace hifitest
