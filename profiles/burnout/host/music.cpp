#include "core_load.hpp"
#include "music.hpp"

// The player's own MP3s (trax.cpp): minimp3, public domain (CC0).
#define MINIMP3_IMPLEMENTATION
#include "third_party/minimp3/minimp3.h"

#include "thread_sync.hpp"

#include <algorithm>
#include <chrono>
#include <array>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <cstdlib>
#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>
// newlib has it, its header shows it only for POSIX 2008 builds.
extern "C" FILE *fmemopen(void *buffer, size_t size, const char *mode);
#include <pthread.h>
#else
#include <thread>
#endif

namespace burnout::music {

namespace {

// ux0:data/burnout/no_music_ahead.txt: MP3s decoded on the emulation thread as before.
bool no_music_ahead() {
#if defined(__vita__)
    static const bool off = [] {
        std::FILE *f = std::fopen("ux0:data/burnout/no_music_ahead.txt", "rb");
        if (f != nullptr) std::fclose(f);
        return f != nullptr;
    }();
    return off;
#else
    return false;
#endif
}

constexpr std::uint32_t kHeaderBytes = 36u;
constexpr std::uint32_t kBlockSamples = 2048u;
constexpr std::uint32_t kBlockBytes = 8u + kBlockSamples;  // states, then 1024 bytes per channel
constexpr std::uint32_t kWindowBlocks = 32u;

struct Header {
    std::uint32_t riff_size{}, total{}, start{}, loop_start{}, loop_end{}, block_samples{}, blocks{};
};

// The next window of a track, read by the prefetch thread with its own file
// handle while the current one plays, so the emulation thread does not wait
// for the memory card.
struct Ahead {
    std::FILE *file{};
    std::vector<std::uint8_t> data;
    std::uint32_t first{UINT32_MAX}, count{};
    bool busy{};   // queued or being read
    bool ready{};  // data holds blocks [first, first + count)
};

// An added MP3 (2026-11-14, trax.cpp): decoded frame by frame, resampled to
// 44.1 kHz stereo.
struct Mp3 {
    mp3dec_t decoder{};
    std::vector<std::uint8_t> input = std::vector<std::uint8_t>(16384u);
    std::size_t have{}, used{};
    bool eof{};
    std::array<std::int16_t, MINIMP3_MAX_SAMPLES_PER_FRAME> pcm{};
    int frame_samples{}, channels{2}, hz{44100};
    std::uint32_t phase{};      // 16.16 position in the current frame
    long data_start{};          // past the ID3v2 tag
    bool started{};
};

struct Track {
    std::FILE *file{};
    std::unique_ptr<Mp3> mp3;
    // MP3 frames decoded ahead by the decode thread (2026-11-15: ~1.4 ms a
    // frame of the emulation thread was this decode and its card reads).
    // Under g_decode_mutex; `decoding` while the thread works on this track
    // (then only it touches mp3 and file).
    std::vector<std::int16_t> ahead_pcm;
    std::size_t ahead_read{};
    bool decoding{};
    long file_size{};
    // Vita (2026-11-24): the whole MP3 is read into `bytes` by the decode
    // thread (`loading` until then: the track plays silence), then decoded
    // from memory. Its card reads waited behind the game's (the menu
    // movie): 50 ms per 2048 frames, then a 1 s freeze at a track's end.
    std::vector<std::uint8_t> bytes;
    bool loading{};
    // gxm157 (2026-12-03): closed by the game while the decode thread was
    // on it (loading a whole MP3: 1-2 s for 10-22 MB). close() no longer
    // waits: the decode thread drops the load and frees the track itself.
    // A 1.77 s freeze each time LB skipped a track during the load.
    bool closing{};
    Header header;
    std::unique_ptr<Ahead> ahead;
    std::uint32_t position{};                  // next sample
    std::uint32_t cached_block{UINT32_MAX};
    std::array<std::int16_t, kBlockSamples * 2u> samples{};  // decoded cached block, interleaved
    // Raw blocks read ahead in one go: the emulation thread reads the memory
    // card about once a second instead of twenty times.
    std::vector<std::uint8_t> window;
    std::uint32_t window_first{UINT32_MAX}, window_blocks{};
};

std::map<std::uint32_t, std::string> g_paths;  // by RIFF size
std::map<std::uint32_t, std::string> g_mp3_paths;  // added MP3s, by the RIFF size the HLE gave them
std::map<int, Track> g_tracks;
SyncMutex g_decode_mutex{"music_decode"};
SyncCondition g_decode_cv{"music_decode", g_decode_mutex};
bool g_decoder_started{};
constexpr std::uint32_t kAheadFrames = 2048u * 24u;  // ~1.1 s (was ~140 ms; Silver Lake freezes inside sceAtracDecodeData, probable cause, PERF_LOG 2026-11-24)
constexpr long kAheadStopBytes = 256L << 10;        // never near the end: loops and silence stay inline
int g_next_handle{1};

constexpr std::int32_t kSteps[89]{
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
    544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
    9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
constexpr std::int32_t kIndexStep[16]{-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};

std::uint32_t le32(const std::uint8_t *p) { return p[0] | (p[1] << 8u) | (p[2] << 16u) | (static_cast<std::uint32_t>(p[3]) << 24u); }

// Intel/DVI IMA ADPCM, two codes per byte, the first in the high nibble.
void decode_channel(const std::uint8_t *codes, std::int32_t predictor, std::int32_t index, std::int16_t *out) {
    for (std::uint32_t i = 0; i < kBlockSamples; ++i) {
        const std::uint8_t byte = codes[i / 2u];
        const std::uint32_t code = (i & 1u) == 0u ? byte >> 4u : byte & 15u;
        const std::int32_t step = kSteps[index];
        std::int32_t diff = step >> 3;
        if ((code & 4u) != 0u) diff += step;
        if ((code & 2u) != 0u) diff += step >> 1;
        if ((code & 1u) != 0u) diff += step >> 2;
        predictor = std::clamp((code & 8u) != 0u ? predictor - diff : predictor + diff, -32768, 32767);
        index = std::clamp(index + kIndexStep[code], 0, 88);
        out[i * 2u] = static_cast<std::int16_t>(predictor);
    }
}

SyncMutex g_ahead_mutex{"music_ahead"};
SyncCondition g_ahead_cv{"music_ahead", g_ahead_mutex};
std::deque<Ahead *> g_ahead_queue;
bool g_reader_started{};

bool read_window(std::FILE *file, std::uint32_t first, std::uint32_t count, std::vector<std::uint8_t> &data) {
    data.resize(static_cast<std::size_t>(count) * kBlockBytes);
    return std::fseek(file, static_cast<long>(kHeaderBytes + first * kBlockBytes), SEEK_SET) == 0 &&
           std::fread(data.data(), 1u, data.size(), file) == data.size();
}

void reader_loop() {
    for (;;) {
        Ahead *ahead = nullptr;
        {
            std::unique_lock lock(g_ahead_mutex);
            g_ahead_cv.wait(lock, [] { return !g_ahead_queue.empty(); });
            ahead = g_ahead_queue.front();
            g_ahead_queue.pop_front();
        }
        // Only this thread touches the window while it is busy.
        const bool ok = read_window(ahead->file, ahead->first, ahead->count, ahead->data);
        std::lock_guard lock(g_ahead_mutex);
        ahead->ready = ok;
        ahead->busy = false;
        g_ahead_cv.notify_all();
    }
}

#if defined(__vita__)
void *reader_entry(void *) {
    core_load::register_current_thread("music_read");
    reader_loop();
    return nullptr;
}
#endif

void start_reader() {
    if (g_reader_started) return;
#if defined(__vita__)
    pthread_t thread;
    if (pthread_create(&thread, nullptr, reader_entry, nullptr) != 0) return;
    pthread_detach(thread);
#else
    std::thread(reader_loop).detach();
#endif
    g_reader_started = true;
}

// Waits until the prefetch thread is done with `ahead`.
void settle(Ahead &ahead) {
    std::unique_lock lock(g_ahead_mutex);
    g_ahead_cv.wait(lock, [&] { return !ahead.busy; });
}

// Queues the window that will be needed after the current one: the next
// blocks, or the loop start once the current window holds the loop end.
void prefetch_next(Track &t) {
    if (!t.ahead || t.window_blocks == 0u) return;
    const std::uint32_t loop_end_block = t.header.loop_end / kBlockSamples;
    std::uint32_t first = t.window_first + t.window_blocks;
    if (loop_end_block >= t.window_first && loop_end_block < t.window_first + t.window_blocks)
        first = t.header.loop_start / kBlockSamples;
    if (first >= t.header.blocks) return;
    Ahead &ahead = *t.ahead;
    settle(ahead);
    if (ahead.ready && ahead.first == first) return;
    std::lock_guard lock(g_ahead_mutex);
    ahead.first = first;
    ahead.count = std::min(kWindowBlocks, t.header.blocks - first);
    ahead.ready = false;
    ahead.busy = true;
    g_ahead_queue.push_back(&ahead);
    g_ahead_cv.notify_all();
}

bool load_block(Track &t, std::uint32_t block) {
    if (t.cached_block == block) return true;
    if (block >= t.header.blocks) return false;
    if (block < t.window_first || block >= t.window_first + t.window_blocks) {
        bool have = false;
        if (t.ahead) {
            Ahead &ahead = *t.ahead;
            settle(ahead);
            if (ahead.ready && block >= ahead.first && block < ahead.first + ahead.count) {
                t.window.swap(ahead.data);
                t.window_first = ahead.first;
                t.window_blocks = ahead.count;
                ahead.ready = false;
                ahead.first = UINT32_MAX;
                have = true;
            }
        }
        if (!have) {
            const std::uint32_t count = std::min(kWindowBlocks, t.header.blocks - block);
            if (!read_window(t.file, block, count, t.window)) return false;
            t.window_first = block;
            t.window_blocks = count;
        }
        prefetch_next(t);
    }
    const std::uint8_t *raw = t.window.data() + static_cast<std::size_t>(block - t.window_first) * kBlockBytes;
    const auto state = [&](std::uint32_t at, std::int32_t &predictor, std::int32_t &index) {
        predictor = static_cast<std::int16_t>(raw[at] | (raw[at + 1u] << 8u));
        index = std::min<std::int32_t>(raw[at + 2u], 88);
    };
    std::int32_t pl, il, pr, ir;
    state(0u, pl, il);
    state(4u, pr, ir);
    decode_channel(raw + 8u, pl, il, t.samples.data());
    decode_channel(raw + 8u + kBlockSamples / 2u, pr, ir, t.samples.data() + 1);
    t.cached_block = block;
    return true;
}

// The next MP3 frame decoded into m.pcm; false at the end of the file.
bool next_frame(std::FILE *file, Mp3 &m) {
    for (int guard = 0; guard < 64; ++guard) {
        if (m.have - m.used < 2048u && !m.eof) {
            std::memmove(m.input.data(), m.input.data() + m.used, m.have - m.used);
            m.have -= m.used;
            m.used = 0u;
            const std::size_t got = std::fread(m.input.data() + m.have, 1u, m.input.size() - m.have, file);
            m.have += got;
            if (got == 0u) m.eof = true;
        }
        if (m.have == m.used) return false;
        mp3dec_frame_info_t info{};
        const int samples = mp3dec_decode_frame(&m.decoder, m.input.data() + m.used, static_cast<int>(m.have - m.used), m.pcm.data(), &info);
        if (info.frame_bytes == 0) {
            if (m.eof) return false;
            m.used = m.have;  // no frame in what is left: read on
            continue;
        }
        m.used += static_cast<std::size_t>(info.frame_bytes);
        if (samples > 0) {
            m.frame_samples = samples;
            m.channels = info.channels;
            m.hz = info.hz > 0 ? info.hz : 44100;
            return true;
        }
    }
    return false;
}

void rewind_mp3(std::FILE *file, Mp3 &m) {
    std::fseek(file, m.data_start, SEEK_SET);
    mp3dec_init(&m.decoder);
    m.have = m.used = 0u;
    m.eof = false;
    m.frame_samples = 0;
    m.phase = 0u;
}

// Stereo 44.1 kHz frames from the MP3 (nearest sample: the game's music
// is 44.1 kHz, most MP3s too); false once the file has ended.
bool decode_mp3(Track &t, std::int16_t *out, std::uint32_t frames, std::int32_t &loops) {
    Mp3 &m = *t.mp3;
    for (std::uint32_t i = 0; i < frames; ++i) {
        while (m.frame_samples == 0 || (m.phase >> 16u) >= static_cast<std::uint32_t>(m.frame_samples)) {
            if (m.frame_samples != 0) m.phase -= static_cast<std::uint32_t>(m.frame_samples) << 16u;
            if (!next_frame(t.file, m)) {
                if (loops == 0 || !m.started) {
                    std::memset(out + i * 2u, 0, (frames - i) * 4u);
                    return false;
                }
                if (loops > 0) --loops;
                rewind_mp3(t.file, m);
                if (!next_frame(t.file, m)) {
                    std::memset(out + i * 2u, 0, (frames - i) * 4u);
                    return false;
                }
            }
            m.started = true;
        }
        const std::uint32_t at = m.phase >> 16u;
        if (m.channels >= 2) {
            out[i * 2u] = m.pcm[at * 2u];
            out[i * 2u + 1u] = m.pcm[at * 2u + 1u];
        } else {
            out[i * 2u] = out[i * 2u + 1u] = m.pcm[at];
        }
        m.phase += static_cast<std::uint32_t>((static_cast<std::uint64_t>(m.hz) << 16u) / 44100u);
    }
    return true;
}

// A track the game closed while the decode thread worked on it: freed here,
// under g_decode_mutex, once the thread is done with it.
void free_closed(Track &t) {
    for (auto it = g_tracks.begin(); it != g_tracks.end(); ++it) {
        if (&it->second != &t) continue;
        if (it->second.file != nullptr) std::fclose(it->second.file);
        g_tracks.erase(it);
        return;
    }
}

constexpr std::size_t kLoadChunk = 256u << 10;  // ~20 ms of card reads

// Decode thread: tops up each MP3 track's frames ahead, away from its end
// (decode_mp3 there never reaches the end of the file, so `loops` is never
// read nor changed: the result is the inline decode's, sample for sample).
void decoder_loop() {
    std::vector<std::int16_t> block(2048u * 2u);
    for (;;) {
        Track *work = nullptr;
        {
            std::unique_lock lock(g_decode_mutex);
            g_decode_cv.wait(lock, [&] {
                for (auto &[handle, t] : g_tracks) {
                    if (!t.mp3 || t.decoding || t.closing || t.file_size == 0) continue;
                    if (t.loading) {
                        work = &t;
                        return true;
                    }
                    if (t.ahead_pcm.size() - t.ahead_read >= kAheadFrames * 2u) continue;
                    const long at = std::ftell(t.file);
                    if (at < 0 || at + kAheadStopBytes > t.file_size || t.mp3->eof) continue;
                    work = &t;
                    return true;
                }
                return false;
            });
            work->decoding = true;
        }
#if defined(__vita__)
        if (work->loading) {
            // The whole file, by chunks (stops when the game closes the
            // track), then the same FILE calls on memory.
            const long here = std::ftell(work->file);
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(work->file_size));
            std::FILE *memory = nullptr;
            bool ok = std::fseek(work->file, 0, SEEK_SET) == 0, dropped = false;
            for (std::size_t at = 0; ok && at < bytes.size();) {
                {
                    std::lock_guard check(g_decode_mutex);
                    dropped = work->closing;
                }
                if (dropped) break;
                const std::size_t n = std::min<std::size_t>(kLoadChunk, bytes.size() - at);
                ok = std::fread(bytes.data() + at, 1u, n, work->file) == n;
                at += n;
            }
            if (ok && !dropped) memory = fmemopen(bytes.data(), bytes.size(), "rb");
            std::lock_guard lock(g_decode_mutex);
            if (work->closing) {
                if (memory != nullptr) std::fclose(memory);
                free_closed(*work);
                g_decode_cv.notify_all();
                continue;
            }
            if (memory != nullptr) {
                std::fclose(work->file);
                work->bytes = std::move(bytes);  // same buffer: fmemopen keeps pointing at it
                work->file = memory;
                std::fseek(work->file, here, SEEK_SET);
            } else {
                std::fseek(work->file, here, SEEK_SET);  // stays on the card
                std::fprintf(stderr, "[music] MP3 not read into memory, streamed from the card\n");
            }
            work->loading = false;
            work->decoding = false;
            g_decode_cv.notify_all();
            continue;
        }
#endif
        std::int32_t loops = 0;  // not reached (see above)
        const auto started = std::chrono::steady_clock::now();
        const bool ok = decode_mp3(*work, block.data(), 2048u, loops);
        const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        if (took > 30.0) std::fprintf(stderr, "[music] decode thread: 2048 frames took %.0f ms\n", took);
        std::lock_guard lock(g_decode_mutex);
        if (work->closing) {
            free_closed(*work);
            g_decode_cv.notify_all();
            continue;
        }
        if (ok) {
            if (work->ahead_read != 0u) {
                work->ahead_pcm.erase(work->ahead_pcm.begin(), work->ahead_pcm.begin() + static_cast<std::ptrdiff_t>(work->ahead_read));
                work->ahead_read = 0u;
            }
            work->ahead_pcm.insert(work->ahead_pcm.end(), block.begin(), block.end());
        } else {
            work->file_size = 0;  // something unexpected: inline from now on
        }
        work->decoding = false;
        g_decode_cv.notify_all();
    }
}

#if defined(__vita__)
void *decoder_entry(void *) {
    // Core 3 (the system core CapUnlocker opens), else wherever it runs.
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), 0x80000);
    core_load::register_current_thread("music_decode");
    decoder_loop();
    return nullptr;
}
#endif

void start_decoder() {
    if (g_decoder_started) return;
#if defined(__vita__)
    pthread_t thread;
    if (pthread_create(&thread, nullptr, decoder_entry, nullptr) != 0) return;
    pthread_detach(thread);
#else
    std::thread(decoder_loop).detach();
#endif
    g_decoder_started = true;
}

// The MP3's length in 44.1 kHz frames, from its first frame header: the
// frame count of a Xing/Info or VBRI tag, else the bitrate (constant bitrate
// files). 0 when no MPEG audio frame is found. Reads 64 KiB at most.
// (GitHub issue #4 fix of 2026-11-15, brought over from laps-0.0.4.)
std::uint32_t mp3_length(std::FILE *file, long data_start) {
    static constexpr std::uint16_t kRates1[15] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static constexpr std::uint16_t kRates2[15] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    static constexpr std::uint32_t kHz[3] = {44100u, 48000u, 32000u};
    std::vector<std::uint8_t> head(65536u);
    std::fseek(file, 0, SEEK_END);
    const long file_size = std::ftell(file);
    std::fseek(file, data_start, SEEK_SET);
    const std::size_t got = std::fread(head.data(), 1u, head.size(), file);
    std::fseek(file, data_start, SEEK_SET);
    const auto be32 = [&](std::size_t at) {
        return static_cast<std::uint32_t>(head[at]) << 24u | static_cast<std::uint32_t>(head[at + 1u]) << 16u |
               static_cast<std::uint32_t>(head[at + 2u]) << 8u | head[at + 3u];
    };
    for (std::size_t at = 0; at + 64u <= got; ++at) {
        const std::uint32_t h = be32(at);
        if ((h & 0xFFE00000u) != 0xFFE00000u) continue;
        const std::uint32_t version = (h >> 19u) & 3u, layer = (h >> 17u) & 3u, rate = (h >> 12u) & 15u, hz_index = (h >> 10u) & 3u;
        if (version == 1u || layer != 1u || rate == 0u || rate == 15u || hz_index == 3u) continue;  // Layer III only
        const bool mpeg1 = version == 3u;
        const std::uint32_t hz = kHz[hz_index] >> (mpeg1 ? 0u : version == 2u ? 1u : 2u);
        const std::uint32_t frame_samples = mpeg1 ? 1152u : 576u;
        const bool mono = ((h >> 6u) & 3u) == 3u;
        const std::size_t side = mpeg1 ? (mono ? 17u : 32u) : (mono ? 9u : 17u);
        std::uint64_t samples = 0u;
        const std::size_t xing = at + 4u + side;
        if (xing + 12u <= got && (std::memcmp(&head[xing], "Xing", 4u) == 0 || std::memcmp(&head[xing], "Info", 4u) == 0) &&
            (be32(xing + 4u) & 1u) != 0u) {
            samples = static_cast<std::uint64_t>(be32(xing + 8u)) * frame_samples;
        } else if (at + 36u + 18u <= got && std::memcmp(&head[at + 36u], "VBRI", 4u) == 0) {
            samples = static_cast<std::uint64_t>(be32(at + 36u + 14u)) * frame_samples;
        } else {
            const std::uint32_t kbps = (mpeg1 ? kRates1 : kRates2)[rate];
            const long bytes = file_size - data_start - static_cast<long>(at);
            if (bytes <= 0) return 0u;
            samples = static_cast<std::uint64_t>(bytes) * 8u * hz / (kbps * 1000u);
        }
        return static_cast<std::uint32_t>(std::min<std::uint64_t>(samples * 44100u / hz, UINT32_MAX));
    }
    return 0u;
}

} // namespace

void add_mp3(std::uint32_t riff_size, const std::string &path) { g_mp3_paths[riff_size] = path; }

int set_dir(const std::string &dir) {
    g_paths.clear();
    for (int n = 0; n < 100; ++n) {
        char name[32];
        std::snprintf(name, sizeof(name), "EATrax%02d.ima", n);
        const std::string path = dir + "/" + name;
        std::FILE *file = std::fopen(path.c_str(), "rb");
        if (file == nullptr) continue;
        std::uint8_t header[kHeaderBytes];
        if (std::fread(header, 1u, sizeof(header), file) == sizeof(header) && std::memcmp(header, "BIMA", 4u) == 0)
            g_paths[le32(header + 8u)] = path;
        std::fclose(file);
    }
    return static_cast<int>(g_paths.size());
}

int open(const std::uint8_t *riff, std::uint32_t bytes) {
    if (riff == nullptr || bytes < 8u || std::memcmp(riff, "RIFF", 4u) != 0) return -1;
    if (const auto mp3 = g_mp3_paths.find(le32(riff + 4u)); mp3 != g_mp3_paths.end()) {
        std::FILE *file = std::fopen(mp3->second.c_str(), "rb");
        if (file == nullptr) return -1;
        std::fprintf(stderr, "[music] MP3 track: %s\n", mp3->second.c_str());
        Track track;
        track.file = file;
        track.mp3 = std::make_unique<Mp3>();
        // Past an ID3v2 tag (its size in the header), else from the start.
        std::uint8_t id3[10]{};
        if (std::fread(id3, 1u, 10u, file) == 10u && std::memcmp(id3, "ID3", 3u) == 0)
            track.mp3->data_start = 10L + ((id3[6] & 0x7FL) << 21 | (id3[7] & 0x7FL) << 14 | (id3[8] & 0x7FL) << 7 | (id3[9] & 0x7FL));
        track.header.total = mp3_length(file, track.mp3->data_start);
        rewind_mp3(file, *track.mp3);
        if (std::getenv("PSPRECOMP_BURNOUT_NO_MUSIC_AHEAD") == nullptr && !no_music_ahead()) {
            const long here = std::ftell(file);
            if (std::fseek(file, 0, SEEK_END) == 0) track.file_size = std::ftell(file);
            std::fseek(file, here, SEEK_SET);
            start_decoder();
            if (!g_decoder_started) track.file_size = 0;
#if defined(__vita__)
            track.loading = track.file_size > 0;
#endif
        }
        const int handle = g_next_handle++;
        std::lock_guard lock(g_decode_mutex);
        g_tracks.emplace(handle, std::move(track));
        g_decode_cv.notify_all();
        return handle;
    }
    const auto it = g_paths.find(le32(riff + 4u));
    if (it == g_paths.end()) return -1;
    std::FILE *file = std::fopen(it->second.c_str(), "rb");
    if (file == nullptr) return -1;
    std::uint8_t raw[kHeaderBytes];
    if (std::fread(raw, 1u, sizeof(raw), file) != sizeof(raw)) {
        std::fclose(file);
        return -1;
    }
    Track track;
    track.file = file;
    start_reader();
    if (g_reader_started) {
        track.ahead = std::make_unique<Ahead>();
        track.ahead->file = std::fopen(it->second.c_str(), "rb");
        if (track.ahead->file == nullptr) track.ahead.reset();
    }
    track.header = {le32(raw + 8u), le32(raw + 12u), le32(raw + 16u), le32(raw + 20u), le32(raw + 24u),
                    le32(raw + 28u), le32(raw + 32u)};
    track.position = track.header.start;
    const int handle = g_next_handle++;
    std::lock_guard lock(g_decode_mutex);
    g_tracks.emplace(handle, std::move(track));
    return handle;
}

void close(int handle) {
    std::unique_lock lock(g_decode_mutex);
    const auto it = g_tracks.find(handle);
    if (it == g_tracks.end()) return;
    if (it->second.decoding && it->second.mp3) {
        // The decode thread frees it (free_closed): no wait here.
        it->second.closing = true;
        return;
    }
    g_decode_cv.wait(lock, [&] { return !it->second.decoding; });
    if (it->second.ahead) {
        settle(*it->second.ahead);
        std::fclose(it->second.ahead->file);
    }
    std::fclose(it->second.file);
    g_tracks.erase(it);
}

std::uint32_t total_frames(int handle) {
    std::lock_guard lock(g_decode_mutex);
    const auto it = g_tracks.find(handle);
    return it == g_tracks.end() ? 0u : it->second.header.total;
}

bool decode(int handle, std::int16_t *out, std::uint32_t frames, std::int32_t &loops) {
    // gxm4 (PERF_LOG 2026-11-24): two freezes (1.75 s, 0.47 s) at Silver Lake
    // spent inside sceAtracDecodeData with an MP3 playing: says which part.
    using Clock = std::chrono::steady_clock;
    const auto ms = [](Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    const Clock::time_point entered = Clock::now();
    std::unique_lock lock(g_decode_mutex);
    const Clock::time_point locked = Clock::now();
    const auto it = g_tracks.find(handle);
    if (it == g_tracks.end()) {
        std::memset(out, 0, frames * 4u);
        return false;
    }
    Track &t = it->second;
    if (t.mp3 && t.loading) {
        // Still being read into memory: silence, nothing consumed.
        std::memset(out, 0, frames * 4u);
        return true;
    }
    if (t.mp3) {
        // The frames decoded ahead first, then the rest here (once the
        // decode thread is off this track), in the same order.
        const std::size_t have = (t.ahead_pcm.size() - t.ahead_read) / 2u;
        const std::size_t take = std::min<std::size_t>(have, frames);
        std::memcpy(out, t.ahead_pcm.data() + t.ahead_read, take * 4u);
        t.ahead_read += take * 2u;
        bool ok = true;
        Clock::time_point waited = locked, inline_end = locked;
        if (take < frames) {
            g_decode_cv.wait(lock, [&] { return !t.decoding; });
            waited = Clock::now();
            // The thread may have added frames meanwhile: those come first.
            const std::size_t more = std::min<std::size_t>((t.ahead_pcm.size() - t.ahead_read) / 2u, frames - take);
            std::memcpy(out + take * 2u, t.ahead_pcm.data() + t.ahead_read, more * 4u);
            t.ahead_read += more * 2u;
            if (take + more < frames) ok = decode_mp3(t, out + (take + more) * 2u, static_cast<std::uint32_t>(frames - take - more), loops);
            inline_end = Clock::now();
        }
        const double total = ms(entered, Clock::now());
        if (total > 30.0)
            std::fprintf(stderr, "[music] decode took %.0f ms: lock %.0f, wait for the decode thread %.0f, inline decode %.0f; %u of %u frames ahead\n",
                         total, ms(entered, locked), take < frames ? ms(locked, waited) : 0.0, take < frames ? ms(waited, inline_end) : 0.0,
                         static_cast<unsigned>(take), static_cast<unsigned>(frames));
        g_decode_cv.notify_all();
        return ok;
    }
    for (std::uint32_t i = 0; i < frames; ++i) {
        if (t.position > t.header.loop_end || t.position >= t.header.total) {
            if (loops == 0) {
                std::memset(out + i * 2u, 0, (frames - i) * 4u);
                return false;
            }
            if (loops > 0) --loops;
            t.position = t.header.loop_start;
        }
        if (!load_block(t, t.position / kBlockSamples)) {
            std::memset(out + i * 2u, 0, (frames - i) * 4u);
            return false;
        }
        const std::uint32_t at = (t.position % kBlockSamples) * 2u;
        out[i * 2u] = t.samples[at];
        out[i * 2u + 1u] = t.samples[at + 1u];
        ++t.position;
    }
    return true;
}

// PC check (PSPRECOMP_BURNOUT_MUSIC_SELFTEST=FILE.mp3, main_headless): the
// whole file decoded with the decode thread ahead (irregular pauses between
// calls) and inline, compared sample for sample.
int selftest(const std::string &path) {
    std::vector<std::int16_t> runs[2];
    for (int pass = 0; pass < 2; ++pass) {
        const std::uint32_t riff_size = 0x7FFF0000u + static_cast<std::uint32_t>(pass);
        add_mp3(riff_size, path);
        std::uint8_t riff[8]{'R', 'I', 'F', 'F', static_cast<std::uint8_t>(riff_size), static_cast<std::uint8_t>(riff_size >> 8u),
                             static_cast<std::uint8_t>(riff_size >> 16u), static_cast<std::uint8_t>(riff_size >> 24u)};
        const int handle = open(riff, 8u);
        if (handle < 0) return -1;
        if (pass == 1) {
            std::lock_guard lock(g_decode_mutex);
            g_tracks[handle].file_size = 0;  // inline only
        }
        std::vector<std::int16_t> block(2048u * 2u);
        std::int32_t loops = 0;
        for (std::uint32_t n = 0;; ++n) {
            const bool ok = decode(handle, block.data(), 2048u, loops);
            runs[pass].insert(runs[pass].end(), block.begin(), block.end());
            if (!ok) break;
#if !defined(__vita__)
            if (pass == 0 && (n % 7u) < 3u) std::this_thread::sleep_for(std::chrono::milliseconds(n % 5u));
#endif
        }
        close(handle);
    }
    std::fprintf(stderr, "[music] selftest %s: %zu / %zu samples, %s\n", path.c_str(), runs[0].size(), runs[1].size(),
                 runs[0] == runs[1] ? "identical" : "DIFFERENT");
    return runs[0] == runs[1] ? 0 : 1;
}

} // namespace burnout::music
