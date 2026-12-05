#include "launch_music.hpp"

#include "audio_out.hpp"
#include "core_load.hpp"
#include "detached_thread.hpp"

// Declarations only: the implementation is compiled in music.cpp.
#include "third_party/minimp3/minimp3.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>
#else
#include <chrono>
#include <thread>
#endif

namespace burnout::launch_music {
namespace {

constexpr std::uint32_t kChunk = 1024u;          // frames submitted at a time
constexpr std::uint32_t kAhead = 8192u;          // frames kept queued (~185 ms, half the channel's FIFO)
constexpr std::uint32_t kFadeFrames = 44100u * 3u / 2u;
constexpr std::uint32_t kVolume = 0x6000u;       // 75 %: under the game's sound effects

std::atomic<bool> g_running{false};
std::atomic<bool> g_fade{false};

void sleep_ms(unsigned ms) {
#if defined(__vita__)
    sceKernelDelayThread(ms * 1000u);
#else
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
#endif
}

// The MP3 decoded frame by frame from the file, resampled (nearest sample)
// to 44.1 kHz stereo, as music.cpp does for the EA Trax MP3s.
struct Decoder {
    std::FILE *file{};
    mp3dec_t mp3{};
    std::vector<std::uint8_t> input = std::vector<std::uint8_t>(16384u);
    std::size_t have{}, used{};
    bool eof{};
    std::array<std::int16_t, MINIMP3_MAX_SAMPLES_PER_FRAME> pcm{};
    int frame_samples{}, channels{2}, hz{44100};
    std::uint32_t phase{};

    bool next_frame() {
        for (int guard = 0; guard < 64; ++guard) {
            if (have - used < 2048u && !eof) {
                std::memmove(input.data(), input.data() + used, have - used);
                have -= used;
                used = 0u;
                const std::size_t got = std::fread(input.data() + have, 1u, input.size() - have, file);
                have += got;
                if (got == 0u) eof = true;
            }
            if (have == used) return false;
            mp3dec_frame_info_t info{};
            const int samples = mp3dec_decode_frame(&mp3, input.data() + used, static_cast<int>(have - used), pcm.data(), &info);
            if (info.frame_bytes == 0) {
                if (eof) return false;
                used = have;
                continue;
            }
            used += static_cast<std::size_t>(info.frame_bytes);
            if (samples > 0) {
                frame_samples = samples;
                channels = info.channels;
                hz = info.hz > 0 ? info.hz : 44100;
                return true;
            }
        }
        return false;
    }

    // Fills `out` with `frames` stereo frames; returns how many were decoded.
    std::uint32_t decode(std::int16_t *out, std::uint32_t frames) {
        for (std::uint32_t i = 0; i < frames; ++i) {
            while (frame_samples == 0 || (phase >> 16u) >= static_cast<std::uint32_t>(frame_samples)) {
                if (frame_samples != 0) phase -= static_cast<std::uint32_t>(frame_samples) << 16u;
                if (!next_frame()) return i;
            }
            const std::uint32_t at = phase >> 16u;
            if (channels >= 2) {
                out[i * 2u] = pcm[at * 2u];
                out[i * 2u + 1u] = pcm[at * 2u + 1u];
            } else {
                out[i * 2u] = out[i * 2u + 1u] = pcm[at];
            }
            phase += static_cast<std::uint32_t>((static_cast<std::uint64_t>(hz) << 16u) / 44100u);
        }
        return frames;
    }
};

void play(std::unique_ptr<Decoder> d) {
#if defined(__vita__)
    // Above the lowest priority start_detached gives: a starved decoder is a
    // gap in the music. It sleeps most of the time (a frame decodes in well
    // under a millisecond).
    sceKernelChangeThreadPriority(sceKernelGetThreadId(), 100);
#endif
    core_load::register_current_thread("launch_music");
    std::array<std::int16_t, kChunk * 2u> chunk{};
    std::uint32_t faded = 0u;  // frames into the fade
    std::uint64_t played = 0u;
    for (;;) {
        if (!audio::enabled()) break;
        if (audio::queued(audio::kLaunchChannel) >= kAhead) {
            sleep_ms(10u);
            continue;
        }
        const std::uint32_t got = d->decode(chunk.data(), kChunk);
        if (got == 0u) break;
        bool done = false;
        if (g_fade.load()) {
            for (std::uint32_t i = 0; i < got; ++i, ++faded) {
                const std::int32_t left = faded >= kFadeFrames ? 0 : static_cast<std::int32_t>(kFadeFrames - faded);
                chunk[i * 2u] = static_cast<std::int16_t>(chunk[i * 2u] * static_cast<std::int64_t>(left) / kFadeFrames);
                chunk[i * 2u + 1u] = static_cast<std::int16_t>(chunk[i * 2u + 1u] * static_cast<std::int64_t>(left) / kFadeFrames);
            }
            done = faded >= kFadeFrames;
        }
        audio::submit(audio::kLaunchChannel, chunk.data(), got, true, kVolume, kVolume);
        played += got;
        if (done || got < kChunk) break;
    }
    std::fclose(d->file);
    std::fprintf(stderr, "[launch music] stopped after %.1f s%s\n", static_cast<double>(played) / 44100.0,
                 g_fade.load() ? " (faded out: the game's music started)" : "");
    g_running = false;
}

} // namespace

bool start(const std::string &path) {
    if (g_running.load() || !audio::enabled()) return false;
    std::FILE *file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) return false;
    auto d = std::make_unique<Decoder>();
    d->file = file;
    // Past an ID3v2 tag (its size in the header), else from the start.
    std::uint8_t id3[10]{};
    long start = 0;
    if (std::fread(id3, 1u, 10u, file) == 10u && std::memcmp(id3, "ID3", 3u) == 0)
        start = 10L + ((id3[6] & 0x7FL) << 21 | (id3[7] & 0x7FL) << 14 | (id3[8] & 0x7FL) << 7 | (id3[9] & 0x7FL));
    std::fseek(file, start, SEEK_SET);
    mp3dec_init(&d->mp3);
    if (!d->next_frame()) {
        std::fclose(file);
        std::fprintf(stderr, "[launch music] %s: no MP3 frame found\n", path.c_str());
        return false;
    }
    g_fade = false;
    g_running = true;
    std::fprintf(stderr, "[launch music] playing %s (%d Hz, %d channel(s))\n", path.c_str(), d->hz, d->channels);
    Decoder *raw = d.release();
    start_detached([raw] { play(std::unique_ptr<Decoder>(raw)); }, 128u * 1024u);
    return true;
}

void fade_out() {
    if (g_running.load() && !g_fade.exchange(true)) std::fprintf(stderr, "[launch music] fading out\n");
}

} // namespace burnout::launch_music
