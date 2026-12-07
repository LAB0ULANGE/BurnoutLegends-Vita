// Native cars (tex136, 2026-11-20): what a car sub-object draw hands the
// renderer instead of GE words.
//
// The game's dessin_sous_objet (0x08842A84), native (car_native.cpp), puts one
// NOP carrying kCarRecordTag | sequence in the GE list where its vertex
// address, vertex type, bone matrices and CALL or PRIM were, and the draw's
// data in a ring. The decode thread, reaching the NOP, draws the model from a
// mesh made once (no list words, no PRIM decode, no vertex hash; bone
// batches skinned by the GPU).
#pragma once

#include <bit>
#include <cstdint>

namespace psprecomp {
class Runtime;
struct AllegrexContext;
}  // namespace psprecomp

namespace burnout::gl {

constexpr std::uint32_t kCarRecordTag = 0x00D00000u;   // NOP payload: tag | sequence (20 bits)
constexpr std::uint32_t kCarRecordMask = 0x000FFFFFu;

// tex142: the state a car draw sets (texture, blending, alpha test, light 0,
// the reflection's environment map and texture matrix) travels in the record
// too, as the register values the decode thread sets before the record's
// draw: the GE list holds no car word but the record's NOP. (The decode
// thread keeps its state as GE registers until its own GXM renderer, step 4.)
constexpr std::uint32_t kCarStateMax = 64u;
enum class CarKind : std::uint8_t { Draw, World, State };

struct CarRecord {
    std::uint32_t sequence{};  // full sequence (checks the NOP's 20 bits)
    CarKind kind{};            // Draw: the model; World: the world matrix in bones[0..11]; State: only `state`
    std::uint8_t state_count{};
    // gxm7: a skinned Draw heading `group` (2..kCarGroupMax) consecutive
    // records of the same sub-object, drawn as one (only its NOP is in the
    // list; the others follow it in the ring). 0 or 1: alone.
    std::uint8_t group{};
    // gxm21: the vertices are not static model data (a car the game deformed
    // after a crash): the decode thread hashes them whole at each draw and
    // makes the mesh again when they changed.
    std::uint8_t dynamic{};
    // gxm24: the bones are computed on the decode thread (core 1) from the
    // inputs the game thread copied (car_bone_inputs_push): `inputs` names
    // that block, picks[k] the table entry of bone k (0xFF: the body).
    std::uint8_t deferred{};
    std::uint8_t picks[6]{};
    std::uint32_t inputs{};
    std::uint32_t vertices{};  // guest address of the model's vertices (VADDR)
    std::uint32_t call{};      // the model's list of PRIMs (0: one strip of `count`)
    std::uint32_t count{};     // strip vertex count (call == 0)
    std::uint32_t vtype{};     // vertex type (weights: `bones` holds the 6 bone matrices)
    // gxm5: not zeroed (a record is ~560 bytes, ~220 a frame on the game's
    // core): car_record_push copies only the part the kind uses.
    float bones[6 * 12];       // GE bone matrices (4x3 rows, as the 0x2B words: float24)
    std::uint32_t state[kCarStateMax];  // register values set before the record (command << 24 | value)
};

// Producer side (game thread): stores the record, returns the NOP to write.
// The record's state is taken from the pending state (car_state_put) and
// that is emptied.
std::uint32_t car_record_push(const CarRecord &record);
// gxm19: the same, a skinned Draw whose 72 bone values are read from `bones`
// (record.bones is not read): one copy of them instead of two.
std::uint32_t car_record_push(const CarRecord &record, const float *bones);
// A register value for the next record (game thread). When the pending
// state is full, returns a NOP of a State record to write first (else 0).
std::uint32_t car_state_put(std::uint32_t word);
// The pending state as a State record's NOP (0: none pending).
std::uint32_t car_state_flush();
// gxm7: the skinned record whose NOP this is heads `count` records (it and
// the count - 1 pushed after it, whose NOPs are not written).
constexpr std::uint32_t kCarGroupMax = 8u;
void car_record_group(std::uint32_t nop, std::uint32_t count);

// The game's vmmul (0x08843008, 0x08843210): S x T, both read with their
// fourth column forced to (0, 0, 0, 1), summed in the VFPU's order; the GE
// bone (4x3, rows) is its first three columns, as float24. Shared by the
// game thread and the decode thread so both give the same bits.
inline void car_bone_of(const float s[16], const float t[16], float out[12]) {
    float a[16], b[16];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 3; ++c) {
            a[r * 4 + c] = s[r * 4 + c];
            b[r * 4 + c] = t[r * 4 + c];
        }
        a[r * 4 + 3] = r == 3 ? 1.0f : 0.0f;
        b[r * 4 + 3] = r == 3 ? 1.0f : 0.0f;
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 3; ++c) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += a[r * 4 + k] * b[k * 4 + c];
            out[r * 3 + c] = std::bit_cast<float>(std::bit_cast<std::uint32_t>(sum) & 0xFFFFFF00u);
        }
}
// gxm24: one sub-object call's bone inputs: S, A (the body bone) and the
// table entries its batches use (at most kCarBoneEntries).
constexpr std::uint32_t kCarBoneEntries = 32u;
std::uint32_t car_bone_inputs_push(const float s[16], const float a[12], const float (*entries)[16], std::uint32_t count);
// gxm29: the pending blocks' bones made on the calling thread (GE front end).
void car_bones_precompute();

}  // namespace burnout::gl

namespace burnout::car {
// dessin_sous_objet natively: -1 not handled (the game's code runs), 0 a
// callee stopped (the game's code goes on from ctx.pc), 1 done (ctx.pc = ra).
int subobj_record(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx);
// dessin_objet (0x088439BC) natively, same results.
int objet_record(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx);
}  // namespace burnout::car

// native_funcs.cpp: a game function called from host code as the natives
// call it (false: it stopped, the game's code goes on from ctx.pc), and
// whether natives run at all (not with the PC check).
bool burnout_native_call(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx, std::uint32_t target, std::uint32_t ret);
bool burnout_natives_on();
