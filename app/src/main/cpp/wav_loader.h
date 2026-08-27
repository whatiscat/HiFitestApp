#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace hifitest {

// Decoded WAV payload: interleaved float samples in [-1, 1].
struct WavData {
    std::vector<float> samples;
    int sample_rate = 0;
    int channels = 0;
    int total_frames = 0;

    bool valid() const {
        return !samples.empty() && sample_rate > 0 && channels > 0 && total_frames > 0;
    }
};

// Load a PCM (8/16/24/32-bit) or 32-bit IEEE-float WAV, mono or stereo.
// Returns true on success; on failure sets `error` and leaves `out` unchanged.
bool load_wav_file(const std::string& path, WavData& out, std::string& error);

}  // namespace hifitest
