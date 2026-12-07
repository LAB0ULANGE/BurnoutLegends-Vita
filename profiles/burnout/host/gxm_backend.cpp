// Own GXM renderer, G1 (2026-11-23): see gxm_backend.hpp.
#include "gxm_backend.hpp"

#include <psp2/common_dialog.h>
#include <psp2/display.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/shacccg.h>
#include <psp2/kernel/modulemgr.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>

namespace burnout::gxm {
namespace {

// ---------------------------------------------------------------- GPU memory
//
// One memory block per kind, mapped for the GPU once; first-fit inside it.
struct Heap {
    SceUID block{-1};
    std::uintptr_t base{}, size{};
    std::map<std::uintptr_t, std::size_t> free;  // address -> bytes
    std::size_t free_total{};
};
Heap g_heaps[2];
struct Used {
    std::uintptr_t start;  // the free-list range taken (before alignment)
    std::size_t bytes;
    int heap;
};
std::unordered_map<std::uintptr_t, Used> g_used;
std::mutex g_memory_mutex;

constexpr std::size_t align_up(std::size_t v, std::size_t a) { return (v + a - 1u) & ~(a - 1u); }

bool heap_create(Heap &heap, SceKernelMemBlockType type, std::size_t size, std::size_t minimum, std::size_t step, const char *name,
                 std::string &error) {
    // Smaller by `step` until the system gives it.
    heap.block = sceKernelAllocMemBlock(name, type, static_cast<SceSize>(size), nullptr);
    while (heap.block < 0 && size >= minimum + step) {
        size -= step;
        heap.block = sceKernelAllocMemBlock(name, type, static_cast<SceSize>(size), nullptr);
    }
    if (heap.block < 0) {
        char line[128];
        std::snprintf(line, sizeof(line), "sceKernelAllocMemBlock %s %u KiB: 0x%08X", name, static_cast<unsigned>(size / 1024u),
                      static_cast<unsigned>(heap.block));
        error = line;
        return false;
    }
    void *base = nullptr;
    sceKernelGetMemBlockBase(heap.block, &base);
    if (const int r = sceGxmMapMemory(base, static_cast<SceSize>(size), SCE_GXM_MEMORY_ATTRIB_RW); r < 0) {
        char line[96];
        std::snprintf(line, sizeof(line), "sceGxmMapMemory %s: 0x%08X", name, static_cast<unsigned>(r));
        error = line;
        return false;
    }
    heap.base = reinterpret_cast<std::uintptr_t>(base);
    heap.size = size;
    heap.free.clear();
    heap.free[heap.base] = size;
    heap.free_total = size;
    return true;
}

// A USSE (shader code) block: mapped for the vertex or fragment units.
void *usse_block(std::size_t size, bool fragment, unsigned int *offset) {
    size = align_up(size, 4096u);
    const SceUID block = sceKernelAllocMemBlock(fragment ? "gxm_fusse" : "gxm_vusse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                                               static_cast<SceSize>(size), nullptr);
    if (block < 0) return nullptr;
    void *base = nullptr;
    sceKernelGetMemBlockBase(block, &base);
    const int r = fragment ? sceGxmMapFragmentUsseMemory(base, static_cast<SceSize>(size), offset)
                           : sceGxmMapVertexUsseMemory(base, static_cast<SceSize>(size), offset);
    return r < 0 ? nullptr : base;
}

// ---------------------------------------------------------------- display
struct DisplayData {
    void *address;
    int vsync;
};

void display_callback(const void *data) {
    const auto *d = static_cast<const DisplayData *>(data);
    SceDisplayFrameBuf frame{};
    frame.size = sizeof(frame);
    frame.base = d->address;
    frame.pitch = kDisplayWidth;
    frame.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    frame.width = kDisplayWidth;
    frame.height = kDisplayHeight;
    sceDisplaySetFrameBuf(&frame, SCE_DISPLAY_SETBUF_NEXTFRAME);
    if (d->vsync != 0) sceDisplayWaitVblankStart();
}

bool g_ready{};
SceGxmContext *g_context{};
SceGxmShaderPatcher *g_patcher{};
SceGxmRenderTarget *g_display_target{};
SceGxmColorSurface g_display_surfaces[kDisplayBuffers];
void *g_display_addresses[kDisplayBuffers]{};
SceGxmSyncObject *g_display_syncs[kDisplayBuffers]{};
SceGxmDepthStencilSurface g_depth{};
void *g_depth_address{};
int g_front{}, g_back{1};
bool g_shark{};

// SceShaccCg's input: the one source being compiled.
SceShaccCgSourceFile g_source_file{};
SceShaccCgSourceFile *open_source(const char *, const SceShaccCgSourceLocation *, const SceShaccCgCompileOptions *, const char **) {
    return &g_source_file;
}
void *shacc_alloc(unsigned int size) { return std::malloc(size); }
void shacc_free(void *pointer) { std::free(pointer); }

void *host_alloc(void *, unsigned int size) { return std::malloc(size); }
void host_free(void *, void *mem) { std::free(mem); }

}  // namespace

void *allocate(Memory kind, std::size_t size, std::size_t align) {
    std::lock_guard lock(g_memory_mutex);
    Heap &heap = g_heaps[kind == Memory::Cdram ? 0 : 1];
    size = align_up(std::max<std::size_t>(size, 1u), 16u);
    align = std::max<std::size_t>(align, 16u);
    for (auto it = heap.free.begin(); it != heap.free.end(); ++it) {
        const std::uintptr_t start = it->first, end = it->first + it->second;
        const std::uintptr_t at = align_up(start, align);
        if (at + size > end) continue;
        heap.free.erase(it);
        // What is left before (alignment) stays in the used range; after it, free.
        if (at + size < end) heap.free[at + size] = end - (at + size);
        g_used[at] = {start, at + size - start, kind == Memory::Cdram ? 0 : 1};
        heap.free_total -= at + size - start;
        return reinterpret_cast<void *>(at);
    }
    return nullptr;
}

void release(void *pointer) {
    if (pointer == nullptr) return;
    std::lock_guard lock(g_memory_mutex);
    const auto it = g_used.find(reinterpret_cast<std::uintptr_t>(pointer));
    if (it == g_used.end()) return;
    const Used used = it->second;
    g_used.erase(it);
    Heap &heap = g_heaps[used.heap];
    heap.free_total += used.bytes;
    std::uintptr_t start = used.start;
    std::size_t bytes = used.bytes;
    // Joined with the free ranges on both sides.
    auto next = heap.free.lower_bound(start);
    if (next != heap.free.end() && next->first == start + bytes) {
        bytes += next->second;
        next = heap.free.erase(next);
    }
    if (next != heap.free.begin()) {
        auto previous = std::prev(next);
        if (previous->first + previous->second == start) {
            start = previous->first;
            bytes += previous->second;
            heap.free.erase(previous);
        }
    }
    heap.free[start] = bytes;
}

std::size_t free_bytes(Memory kind) {
    std::lock_guard lock(g_memory_mutex);
    return g_heaps[kind == Memory::Cdram ? 0 : 1].free_total;
}

bool initialize(const Sizes &wanted, std::string &error) {
    if (g_ready) return true;
    // The run-time shader compiler, libshacccg.suprx, called directly (2026-11-23:
    // vitashark's wrapper answered "fatal internal error" to any source).
    {
        SceUID module = sceKernelLoadStartModule("ur0:data/libshacccg.suprx", 0, nullptr, 0, nullptr, nullptr);
        if (module < 0) module = sceKernelLoadStartModule("ur0:data/external/libshacccg.suprx", 0, nullptr, 0, nullptr, nullptr);
        // Missing: not fatal, the shaders shipped in the VPK (app0:shd) and
        // those already kept on the memory card load without it; only a
        // shader in neither fails to compile (compile() returns null).
        if (module >= 0) {
            sceShaccCgSetDefaultAllocator(shacc_alloc, shacc_free);
            g_shark = true;
        }
    }

    SceGxmInitializeParams params{};
    params.flags = 0u;
    params.displayQueueMaxPendingCount = kDisplayBuffers - 1;
    params.displayQueueCallback = display_callback;
    params.displayQueueCallbackDataSize = sizeof(DisplayData);
    params.parameterBufferSize = static_cast<SceSize>(wanted.parameter_buffer);
    if (const int r = sceGxmInitialize(&params); r < 0) {
        char line[64];
        std::snprintf(line, sizeof(line), "sceGxmInitialize: 0x%08X", static_cast<unsigned>(r));
        error = line;
        return false;
    }

    // The heaps, from what is free once GXM took its parameter buffer (GXM
    // maps memory only once initialised).
    SceKernelFreeMemorySizeInfo info{};
    info.size = sizeof(info);
    sceKernelGetFreeMemorySize(&info);
    constexpr std::size_t kMiB = 1u << 20u;
    // Heaps: what is free, minus margins for the system (CDRAM blocks in
    // 256 KiB steps, main memory in 4 KiB steps).
    std::size_t cdram = wanted.cdram != 0u ? wanted.cdram : static_cast<std::size_t>(std::max(info.size_cdram - 4 * static_cast<int>(kMiB), 16 * static_cast<int>(kMiB)));
    std::size_t lpddr = wanted.lpddr != 0u ? wanted.lpddr : std::clamp<std::size_t>(static_cast<std::size_t>(std::max(info.size_user - 40 * static_cast<int>(kMiB), 0)), 8u * kMiB, 48u * kMiB);
    cdram = cdram / (256u << 10u) * (256u << 10u);
    lpddr = align_up(lpddr, 4096u);

    if (!heap_create(g_heaps[0], SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, cdram, 16u * kMiB, 8u * kMiB, "gxm_cdram", error)) return false;
    if (!heap_create(g_heaps[1], SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, lpddr, 8u * kMiB, 4u * kMiB, "gxm_lpddr", error)) return false;

    // The context and its rings.
    unsigned int fragment_usse_offset = 0u;
    void *vdm = allocate(Memory::Lpddr, wanted.vdm_ring, 4096u);
    void *vertex = allocate(Memory::Lpddr, wanted.vertex_ring, 4096u);
    void *fragment = allocate(Memory::Lpddr, wanted.fragment_ring, 4096u);
    void *fragment_usse = usse_block(SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE, true, &fragment_usse_offset);
    if (vdm == nullptr || vertex == nullptr || fragment == nullptr || fragment_usse == nullptr) {
        error = "GXM rings: out of memory";
        return false;
    }
    SceGxmContextParams context{};
    context.hostMem = std::malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
    context.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
    context.vdmRingBufferMem = vdm;
    context.vdmRingBufferMemSize = static_cast<SceSize>(wanted.vdm_ring);
    context.vertexRingBufferMem = vertex;
    context.vertexRingBufferMemSize = static_cast<SceSize>(wanted.vertex_ring);
    context.fragmentRingBufferMem = fragment;
    context.fragmentRingBufferMemSize = static_cast<SceSize>(wanted.fragment_ring);
    context.fragmentUsseRingBufferMem = fragment_usse;
    context.fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
    context.fragmentUsseRingBufferOffset = fragment_usse_offset;
    if (const int r = sceGxmCreateContext(&context, &g_context); r < 0) {
        char line[64];
        std::snprintf(line, sizeof(line), "sceGxmCreateContext: 0x%08X", static_cast<unsigned>(r));
        error = line;
        return false;
    }

    // The display's render target, buffers, sync objects, depth and stencil.
    SceGxmRenderTargetParams target{};
    target.width = kDisplayWidth;
    target.height = kDisplayHeight;
    target.scenesPerFrame = static_cast<std::uint16_t>(wanted.display_scenes);
    target.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
    target.driverMemBlock = -1;
    if (const int r = sceGxmCreateRenderTarget(&target, &g_display_target); r < 0) {
        char line[64];
        std::snprintf(line, sizeof(line), "sceGxmCreateRenderTarget: 0x%08X", static_cast<unsigned>(r));
        error = line;
        return false;
    }
    for (int i = 0; i < kDisplayBuffers; ++i) {
        g_display_addresses[i] = allocate(Memory::Cdram, 4u * kDisplayWidth * kDisplayHeight, 256u << 10u);
        if (g_display_addresses[i] == nullptr) {
            error = "display buffers: out of video memory";
            return false;
        }
        std::memset(g_display_addresses[i], 0, 4u * kDisplayWidth * kDisplayHeight);
        sceGxmColorSurfaceInit(&g_display_surfaces[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                               SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, kDisplayWidth, kDisplayHeight,
                               kDisplayWidth, g_display_addresses[i]);
        sceGxmSyncObjectCreate(&g_display_syncs[i]);
    }
    if (wanted.display_depth) {
        const unsigned width = static_cast<unsigned>(align_up(kDisplayWidth, SCE_GXM_TILE_SIZEX));
        const unsigned height = static_cast<unsigned>(align_up(kDisplayHeight, SCE_GXM_TILE_SIZEY));
        g_depth_address = allocate(Memory::Cdram, 4u * width * height, SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT);
        if (g_depth_address == nullptr) {
            error = "depth buffer: out of video memory";
            return false;
        }
        sceGxmDepthStencilSurfaceInit(&g_depth, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, width,
                                      g_depth_address, nullptr);
    }

    // The shader patcher.
    constexpr unsigned kPatcherBuffer = 256u << 10u, kPatcherUsse = 256u << 10u;
    unsigned int vertex_usse_offset = 0u, patcher_fragment_usse_offset = 0u;
    void *patcher_buffer = allocate(Memory::Lpddr, kPatcherBuffer, 4096u);
    void *patcher_vertex = usse_block(kPatcherUsse, false, &vertex_usse_offset);
    void *patcher_fragment = usse_block(kPatcherUsse, true, &patcher_fragment_usse_offset);
    if (patcher_buffer == nullptr || patcher_vertex == nullptr || patcher_fragment == nullptr) {
        error = "shader patcher: out of memory";
        return false;
    }
    SceGxmShaderPatcherParams patcher{};
    patcher.hostAllocCallback = host_alloc;
    patcher.hostFreeCallback = host_free;
    patcher.bufferMem = patcher_buffer;
    patcher.bufferMemSize = kPatcherBuffer;
    patcher.vertexUsseMem = patcher_vertex;
    patcher.vertexUsseMemSize = kPatcherUsse;
    patcher.vertexUsseOffset = vertex_usse_offset;
    patcher.fragmentUsseMem = patcher_fragment;
    patcher.fragmentUsseMemSize = kPatcherUsse;
    patcher.fragmentUsseOffset = patcher_fragment_usse_offset;
    if (const int r = sceGxmShaderPatcherCreate(&patcher, &g_patcher); r < 0) {
        char line[64];
        std::snprintf(line, sizeof(line), "sceGxmShaderPatcherCreate: 0x%08X", static_cast<unsigned>(r));
        error = line;
        return false;
    }

    g_front = 0;
    g_back = 1;
    g_ready = true;
    return true;
}

bool ready() { return g_ready; }
void finish() {
    if (g_context != nullptr) sceGxmFinish(g_context);
}
SceGxmContext *context() { return g_context; }
SceGxmShaderPatcher *patcher() { return g_patcher; }
const SceGxmColorSurface &display_surface() { return g_display_surfaces[g_back]; }
void *display_address() { return g_display_addresses[g_back]; }
SceGxmRenderTarget *display_target() { return g_display_target; }
SceGxmSyncObject *display_sync() { return g_display_syncs[g_back]; }

void begin_display_scene() {
    sceGxmBeginScene(g_context, 0u, g_display_target, nullptr, nullptr, g_display_syncs[g_back], &g_display_surfaces[g_back], &g_depth);
}

void end_scene() { sceGxmEndScene(g_context, nullptr, nullptr); }

void swap(bool vsync, bool dialog, void *dialog_depth) {
    sceGxmPadHeartbeat(&g_display_surfaces[g_back], g_display_syncs[g_back]);
    if (dialog) {
        SceCommonDialogUpdateParam update{};
        update.renderTarget.colorFormat = SCE_GXM_COLOR_FORMAT_A8B8G8R8;
        update.renderTarget.surfaceType = SCE_GXM_COLOR_SURFACE_LINEAR;
        update.renderTarget.width = kDisplayWidth;
        update.renderTarget.height = kDisplayHeight;
        update.renderTarget.strideInPixels = kDisplayWidth;
        update.renderTarget.colorSurfaceData = g_display_addresses[g_back];
        update.renderTarget.depthSurfaceData = dialog_depth != nullptr ? dialog_depth : g_depth_address;
        update.displaySyncObject = g_display_syncs[g_back];
        sceCommonDialogUpdate(&update);
    }
    const DisplayData data{g_display_addresses[g_back], vsync ? 1 : 0};
    sceGxmDisplayQueueAddEntry(g_display_syncs[g_front], g_display_syncs[g_back], &data);
    g_front = g_back;
    g_back = (g_back + 1) % kDisplayBuffers;
}

const SceGxmProgram *compile(const char *source, bool fragment, std::string &log) {
    log.clear();
    if (!g_shark) {
        log = "no shader compiler (libshacccg.suprx not installed) and the shader is not shipped";
        return nullptr;
    }
    g_source_file.fileName = "<built-in>";
    g_source_file.text = source;
    g_source_file.size = static_cast<SceUInt32>(std::strlen(source));
    SceShaccCgCallbackList callbacks;
    sceShaccCgInitializeCallbackList(&callbacks, SCE_SHACCCG_TRIVIAL);
    callbacks.openFile = open_source;
    SceShaccCgCompileOptions options;
    sceShaccCgInitializeCompileOptions(&options);
    options.mainSourceFile = g_source_file.fileName;
    options.targetProfile = fragment ? SCE_SHACCCG_PROFILE_FP : SCE_SHACCCG_PROFILE_VP;
    options.entryFunctionName = "main";
    options.locale = SCE_SHACCCG_ENGLISH;
    options.useFx = 1;
    options.optimizationLevel = 3;
    options.useFastmath = 1;
    options.useFastint = 1;
    options.warningLevel = 2;
    const SceShaccCgCompileOutput *out = sceShaccCgCompileProgram(&options, &callbacks, 0);
    const SceGxmProgram *copy = nullptr;
    if (out != nullptr) {
        for (int i = 0; i < out->diagnosticCount; ++i) {
            const SceShaccCgDiagnosticMessage &d = out->diagnostics[i];
            char line[48];
            std::snprintf(line, sizeof(line), "%s line %d: ",
                          d.level == SCE_SHACCCG_DIAGNOSTIC_LEVEL_ERROR ? "error" : d.level == SCE_SHACCCG_DIAGNOSTIC_LEVEL_WARNING ? "warning" : "note",
                          d.location != nullptr ? static_cast<int>(d.location->lineNumber) : -1);
            log += line;
            log += d.message != nullptr ? d.message : "";
            log += '\n';
        }
        if (out->programData != nullptr && out->programSize != 0u) {
            void *bytes = std::malloc(out->programSize);
            std::memcpy(bytes, out->programData, out->programSize);
            copy = static_cast<const SceGxmProgram *>(bytes);
        }
        sceShaccCgDestroyCompileOutput(out);
    }
    return copy;
}

std::string memory_report() {
    char text[128];
    std::snprintf(text, sizeof(text), "own GXM free: cdram %u KiB, lpddr %u KiB", static_cast<unsigned>(free_bytes(Memory::Cdram) / 1024u),
                  static_cast<unsigned>(free_bytes(Memory::Lpddr) / 1024u));
    return text;
}

}  // namespace burnout::gxm
