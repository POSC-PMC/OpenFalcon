// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace openfalcon {

class SfxMixer {
public:
    static SfxMixer &instance();

    // Decode a local audio file (WAV/OGG/FLAC/MP3) into 48kHz stereo S16LE PCM cache.
    // Returns sfxId (> 0) or -1 on error.
    int load(const std::string &appId, const std::string &filePath);
    bool unload(const std::string &appId, int sfxId);
    void unloadAllForApp(const std::string &appId);

    // Trigger polyphonic playback of a loaded SFX sample. Returns voiceId (> 0) or -1.
    int play(const std::string &appId, int sfxId, double volume = 1.0, double rate = 1.0,
             double pan = 0.0, bool loop = false);
    bool stop(const std::string &appId, int voiceId = -1);

    // Zero-asset procedural retro synthesizer ("square" | "triangle" | "sawtooth" | "sine" | "noise").
    int playTone(const std::string &appId, double freqHz, int durationMs,
                 const std::string &waveType = "square", double volume = 0.35, double slideToHz = 0.0);

    void shutdown();

private:
    SfxMixer();
    ~SfxMixer();
    SfxMixer(const SfxMixer &) = delete;
    SfxMixer &operator=(const SfxMixer &) = delete;
};

} // namespace openfalcon
