// Own GXM renderer test app (2026-11-23), run in place of the game's eboot by
// tools/vita_remote/run_gxm_test.sh; the log goes to
// ux0:data/burnout-gxmtest.log.
// G1: GXM without vitaGL, a full-screen quad of a cycling colour (60 Hz).
// G2: every shader of the renderer (gl_shaders.hpp: general, the known
// variants, present/FXAA/sharpen, photo, overlay; every filter) translated to
// Cg and compiled by SceShaccCg; failures logged with the line they name.
#include "filters.hpp"
#include "gl_shaders.hpp"
#include "gxm_backend.hpp"
#include "gxm_shaders.hpp"

#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <pthread.h>

#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

// The run-time shader compiler allocates from the C heap; it needs a deep
// stack (the work runs on a 4 MiB thread, as the game's GL thread).
extern "C" {
int _newlib_heap_size_user = 64 * 1024 * 1024;
}

namespace {

std::FILE *g_log{};
void say(const char *format, ...) {
    va_list args;
    va_start(args, format);
    if (g_log != nullptr) {
        std::vfprintf(g_log, format, args);
        std::fputc('\n', g_log);
        std::fflush(g_log);
    }
    va_end(args);
}

double now_ms() { return static_cast<double>(sceKernelGetProcessTimeWide()) / 1000.0; }

namespace gxm = burnout::gxm;
namespace shaders = burnout::gl::shaders;

const char *kVertex = R"(
float4 main(float2 position, out float2 v_uv : TEXCOORD0) : POSITION {
    v_uv = position * 0.5 + 0.5;
    return float4(position, 0.5, 1.0);
}
)";
const char *kFragment = R"(
uniform float4 u_color;
float4 main(float2 v_uv : TEXCOORD0) : COLOR {
    return float4(u_color.rgb * (0.5 + 0.5 * v_uv.y), 1.0);
}
)";

// G2: one GLSL shader translated and compiled; on failure the log and the
// lines it names.
int g_ok{}, g_failed{};
double g_compile_ms{};
bool check(const char *what, const std::string &defines, const char *glsl, bool fragment) {
    const std::string cg = gxm::glsl_to_cg(defines, glsl, fragment);
    std::string log;
    say("[gxmtest] G2 %s (%s), %u bytes of Cg", what, fragment ? "fragment" : "vertex", static_cast<unsigned>(cg.size()));
    const double started = now_ms();
    const SceGxmProgram *program = gxm::compile(cg.c_str(), fragment, log);
    g_compile_ms += now_ms() - started;
    if (program != nullptr) {
        say("[gxmtest]   ok in %.0f ms", now_ms() - started);
        ++g_ok;
        std::free(const_cast<SceGxmProgram *>(program));
        return true;
    }
    ++g_failed;
    say("[gxmtest] G2 FAILED %s (%s): %s", what, fragment ? "fragment" : "vertex", log.c_str());
    // The lines the messages name.
    std::vector<std::string> lines;
    std::istringstream in(cg);
    for (std::string l; std::getline(in, l);) lines.push_back(l);
    for (std::size_t at = log.find(" line "); at != std::string::npos; at = log.find(" line ", at + 6)) {
        const int n = std::atoi(log.c_str() + at + 6);
        if (n >= 1 && n <= static_cast<int>(lines.size())) say("[gxmtest]     %d: %s", n, lines[static_cast<std::size_t>(n - 1)].c_str());
    }
    return false;
}

void g2_shaders() {
    const double started = now_ms();
    for (const std::uint32_t key : shaders::kKnownVariants) {
        char what[32];
        std::snprintf(what, sizeof(what), "variant %06X", static_cast<unsigned>(key));
        check(what, shaders::variant_defines(key), shaders::kVariantVertexShader, false);
        check(what, shaders::variant_defines(key), shaders::kVariantFragmentShader, true);
    }
    check("present", "", shaders::kPresentVertexShader, false);
    const char *present[]{"#define FXAA 0\n#define SHARPEN 0\n",
                          "#define FXAA 2\n#define SHARPEN 0\n#define TEXEL_X 0.001\n#define TEXEL_Y 0.002\n",
                          "#define FXAA 1\n#define SHARPEN 0\n#define TEXEL_X 0.001\n#define TEXEL_Y 0.002\n",
                          "#define SHARPEN 1\n#define FXAA 0\n#define TEXEL_X 0.001\n#define TEXEL_Y 0.002\n#define STRENGTH 0.5\n"};
    for (const char *d : present) check("present", d, shaders::kPresentFragmentShader, true);
    check("photo", "", shaders::kPhotoFragmentShader, true);
    check("overlay", "", shaders::kOverlayVertexShader, false);
    check("overlay", "", shaders::kOverlayFragmentShader, true);
    const auto &filters = burnout::filters::all();
    for (std::size_t i = 0; i < filters.size(); ++i) {
        const std::string source = burnout::filters::fragment_shader({static_cast<int>(i)});
        check(filters[i].id, "", source.c_str(), true);
    }
    check("general", "", shaders::kFragmentShader, true);
    check("general", "", shaders::kVertexShader, false);
    say("[gxmtest] G2: %d shaders compiled, %d failed; %.0f ms compiling (%.0f ms in all)", g_ok, g_failed, g_compile_ms,
        now_ms() - started);
}

int test_main() {
    say("[gxmtest] own GXM, no vitaGL");
    std::string error;
    if (!gxm::initialize(gxm::Sizes{}, error)) {
        say("[gxmtest] init failed: %s", error.c_str());
        return 0;
    }
    say("[gxmtest] init ok; %s", gxm::memory_report().c_str());
    g2_shaders();

    // G1: the cycling colour for 5 seconds.
    std::string log;
    const SceGxmProgram *vp = gxm::compile(kVertex, false, log);
    const SceGxmProgram *fp = gxm::compile(kFragment, true, log);
    if (vp == nullptr || fp == nullptr) {
        say("[gxmtest] G1 shaders failed: %s", log.c_str());
        return 0;
    }
    SceGxmShaderPatcherId vid{}, fid{};
    sceGxmShaderPatcherRegisterProgram(gxm::patcher(), vp, &vid);
    sceGxmShaderPatcherRegisterProgram(gxm::patcher(), fp, &fid);
    const SceGxmProgramParameter *position = sceGxmProgramFindParameterByName(vp, "position");
    const SceGxmProgramParameter *color = sceGxmProgramFindParameterByName(fp, "u_color");
    SceGxmVertexAttribute attribute{};
    attribute.streamIndex = 0;
    attribute.offset = 0;
    attribute.format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    attribute.componentCount = 2;
    attribute.regIndex = static_cast<unsigned short>(sceGxmProgramParameterGetResourceIndex(position));
    SceGxmVertexStream stream{};
    stream.stride = 8;
    stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
    SceGxmVertexProgram *vertex_program = nullptr;
    SceGxmFragmentProgram *fragment_program = nullptr;
    const int r1 = sceGxmShaderPatcherCreateVertexProgram(gxm::patcher(), vid, &attribute, 1, &stream, 1, &vertex_program);
    const int r2 = sceGxmShaderPatcherCreateFragmentProgram(gxm::patcher(), fid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                            SCE_GXM_MULTISAMPLE_NONE, nullptr, vp, &fragment_program);
    if (r1 < 0 || r2 < 0) {
        say("[gxmtest] G1 programs: vertex 0x%08X fragment 0x%08X", static_cast<unsigned>(r1), static_cast<unsigned>(r2));
        return 0;
    }
    auto *quad = static_cast<float *>(gxm::allocate(gxm::Memory::Lpddr, 4 * 2 * sizeof(float), 16));
    auto *indices = static_cast<std::uint16_t *>(gxm::allocate(gxm::Memory::Lpddr, 4 * sizeof(std::uint16_t), 16));
    const float corners[8]{-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
    for (int i = 0; i < 8; ++i) quad[i] = corners[i];
    for (int i = 0; i < 4; ++i) indices[i] = static_cast<std::uint16_t>(i);
    const double test_start = now_ms();
    double last = test_start, worst = 0.0;
    int frames = 0;
    while (now_ms() - test_start < 5000.0) {
        gxm::begin_display_scene();
        sceGxmSetVertexProgram(gxm::context(), vertex_program);
        sceGxmSetFragmentProgram(gxm::context(), fragment_program);
        void *uniforms = nullptr;
        sceGxmReserveFragmentDefaultUniformBuffer(gxm::context(), &uniforms);
        const float t = static_cast<float>(frames) / 60.0f;
        const float rgba[4]{0.5f + 0.5f * std::sin(t), 0.5f + 0.5f * std::sin(t + 2.1f), 0.5f + 0.5f * std::sin(t + 4.2f), 1.0f};
        sceGxmSetUniformDataF(uniforms, color, 0, 4, rgba);
        sceGxmSetVertexStream(gxm::context(), 0, quad);
        sceGxmDraw(gxm::context(), SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, SCE_GXM_INDEX_FORMAT_U16, indices, 4);
        gxm::end_scene();
        gxm::swap(true, false);
        const double now = now_ms();
        if (frames > 0) worst = std::fmax(worst, now - last);
        last = now;
        ++frames;
    }
    gxm::finish();
    say("[gxmtest] G1: %d frames in %.0f ms, worst %.2f ms; %s", frames, now_ms() - test_start, worst, gxm::memory_report().c_str());
    return 0;
}

void *test_thread(void *) {
    test_main();
    return nullptr;
}

}  // namespace

// The work on a thread with a 4 MiB stack: SceShaccCg fails ("fatal
// internal error") on a small one (the game's GL thread has 4 MiB too).
int main() {
    g_log = std::fopen("ux0:data/burnout-gxmtest.log", "w");
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 4 * 1024 * 1024);
    pthread_t thread;
    if (pthread_create(&thread, &attributes, test_thread, nullptr) == 0) pthread_join(thread, nullptr);
    else say("[gxmtest] thread not created");
    std::fclose(g_log);
    sceKernelExitProcess(0);
    return 0;
}
