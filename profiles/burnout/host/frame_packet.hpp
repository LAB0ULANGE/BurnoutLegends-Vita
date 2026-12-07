// Frame packet (Doro's architecture, first part: particles, gxm75).
//
// A native producer on the game's core (core 0) writes what a draw needs
// into an entry of our own instead of GE words and vertices in the game's
// list: the commands (colour, vertex address, PRIMs) and the vertices. The
// game's list keeps one NOP (kTag | sequence) where they were. The GE front
// end (core 3), reaching the NOP, forwards the entry's commands as if they
// were the list's, the vertices read from the entry at the fake guest
// addresses kVertexBase + offset: the decode thread sees the same commands
// and records as before, and nothing of it is in the game's memory, so the
// copy and the walk at enqueue time no longer see it.
//
// Entries are a ring; an entry is free again once the front end has
// forwarded it. The producer waits (Doro's rule) only if the slot it would
// write is still unread, and no longer than kWaitMs.
//
// Switch: on by default; Vita no_packet.txt off; PC PSPRECOMP_BURNOUT_PACKET=0 off.
#pragma once

#include <atomic>
#include <cstdint>
#include <vector>

namespace burnout::packet {

constexpr std::uint32_t kTag = 0x00E00000u;   // NOP payload: tag | sequence (20 bits)
constexpr std::uint32_t kMask = 0x000FFFFFu;
constexpr std::uint32_t kVertexBase = 0x0B000000u;  // an entry's vertices, as guest addresses (BASE 0x0B)
constexpr std::uint32_t kRing = 1024u;
// gxm109: a placeholder among an entry's last 4 words. The front end puts
// there the vertex type the list had before the entry (an entry may draw in
// a vertex type of its own; the producer does not know the list's).
constexpr std::uint32_t kRestoreVtype = 0x00B00012u;

struct Entry {
    std::uint32_t sequence{};
    std::atomic<bool> busy{false};  // written, not yet forwarded
    std::vector<std::uint32_t> words;
    std::vector<std::uint8_t> vertices;
};

// Producer (game thread). Whether entries may be used at all (the front end
// forwards asynchronously).
bool enabled();
// The next entry, emptied (waits while the front end has not read it).
Entry &begin();
// The entry is complete: the NOP to write in the list.
std::uint32_t commit(Entry &entry);

// Front end: the entry a NOP names, or nullptr (not ours, or overwritten).
Entry *find(std::uint32_t word);
// Forwarded: the slot is free again.
void release(Entry &entry);

// gxm79: a producer's pool block start (the frame's block of its vertices
// in the list, now empty): the copy at enqueue leaves out a block starting
// there (within 64 bytes) when nothing points into it (game thread; the
// last 64 kept).
// gxm114 (measure, Vita gpu_ab.txt): what limits the GPU while sparks and
// smoke fill the screen. One 300-flip window in four each: 0 as usual, 1 no
// effect quads, 2 no hand-written particles, 3 neither (game thread).
int gpu_ab_phase();
void note_empty_pool(std::uint32_t address);
bool empty_pool(std::uint32_t address);

}  // namespace burnout::packet
