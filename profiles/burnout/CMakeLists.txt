set(BURNOUT_PROFILE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")

# The generated corpus is a translation of the commercial executable and is
# never committed (see .gitignore); regenerate it locally with psp_recomp.
set(BURNOUT_GENERATED_DIR "${BURNOUT_PROFILE_DIR}/generated" CACHE PATH
    "Directory holding the psp_recomp --auto output for this profile")
file(GLOB BURNOUT_GENERATED CONFIGURE_DEPENDS "${BURNOUT_GENERATED_DIR}/*.cpp")
if(NOT BURNOUT_GENERATED)
    message(WARNING "profiles/burnout/generated is empty; run psp_recomp --auto first")
endif()

set(BURNOUT_GENERATED_INLINE_LEVEL "0" CACHE STRING
    "MSVC /Ob level for the generated burnout units (0 keeps compile time low)")
if(NOT BURNOUT_GENERATED_INLINE_LEVEL MATCHES "^[0-3]$")
    message(FATAL_ERROR "BURNOUT_GENERATED_INLINE_LEVEL must be 0, 1, 2 or 3")
endif()

if(MSVC)
    if(PSPRECOMP_GENERATED_OPT_LEVEL STREQUAL "0")
        set(BURNOUT_GENERATED_MSVC_OPT "/Od")
    elseif(PSPRECOMP_GENERATED_OPT_LEVEL STREQUAL "3")
        set(BURNOUT_GENERATED_MSVC_OPT "/Ox")
    else()
        set(BURNOUT_GENERATED_MSVC_OPT "/O${PSPRECOMP_GENERATED_OPT_LEVEL}")
    endif()
    set_source_files_properties(${BURNOUT_GENERATED} PROPERTIES COMPILE_OPTIONS
        "${BURNOUT_GENERATED_MSVC_OPT};/Ob${BURNOUT_GENERATED_INLINE_LEVEL};/bigobj;${PSPRECOMP_MSVC_MP_FLAG}")
else()
    # Extra flags for the generated units only (e.g. relaxed float math).
    set(BURNOUT_GENERATED_EXTRA_FLAGS "" CACHE STRING "Additional compiler flags for the generated units")
    set(BURNOUT_GENERATED_GCC_OPTIONS "-O${PSPRECOMP_GENERATED_OPT_LEVEL};-g0")
    if(BURNOUT_GENERATED_EXTRA_FLAGS)
        list(APPEND BURNOUT_GENERATED_GCC_OPTIONS ${BURNOUT_GENERATED_EXTRA_FLAGS})
    endif()
    set_source_files_properties(${BURNOUT_GENERATED} PROPERTIES COMPILE_OPTIONS "${BURNOUT_GENERATED_GCC_OPTIONS}")
endif()

# A build of another checkout (a worktree) can link the generated units
# already compiled elsewhere (same corpus, same runtime headers) instead of
# compiling them again for 1-2 hours.
set(BURNOUT_PREBUILT_GENERATED_LIB "" CACHE FILEPATH "Already compiled libburnout_generated to link instead of compiling the corpus")
if(BURNOUT_PREBUILT_GENERATED_LIB)
    add_library(burnout_generated STATIC IMPORTED GLOBAL)
    set_target_properties(burnout_generated PROPERTIES IMPORTED_LOCATION "${BURNOUT_PREBUILT_GENERATED_LIB}")
    target_link_libraries(burnout_generated INTERFACE psprecomp_core)
    # Units copied from the same corpus and patched again (patch_native.py):
    # compiled in each program and linked before the library, so the
    # library's own copy of these units is left out.
    set(BURNOUT_GENERATED_OVERRIDES "" CACHE STRING "Generated units (paths) replacing the prebuilt library's copies")
    if(BURNOUT_GENERATED_OVERRIDES)
        if(MSVC)
            set_source_files_properties(${BURNOUT_GENERATED_OVERRIDES} PROPERTIES COMPILE_OPTIONS
                "${BURNOUT_GENERATED_MSVC_OPT};/Ob${BURNOUT_GENERATED_INLINE_LEVEL};/bigobj")
        else()
            set_source_files_properties(${BURNOUT_GENERATED_OVERRIDES} PROPERTIES COMPILE_OPTIONS "${BURNOUT_GENERATED_GCC_OPTIONS}")
        endif()
        set_source_files_properties(${BURNOUT_GENERATED_OVERRIDES} PROPERTIES INCLUDE_DIRECTORIES "${BURNOUT_GENERATED_DIR}")
        target_sources(burnout_generated INTERFACE ${BURNOUT_GENERATED_OVERRIDES})
    endif()
    # The game's SND thread on a host thread of its own: copies of the units it
    # runs, written by tools/make_snd_units.py against host/snd_runtime.hpp.
    set(BURNOUT_SND_UNITS_DIR "" CACHE PATH "Folder of make_snd_units.py (the game's SND thread on a host thread); empty: off")
    if(BURNOUT_SND_UNITS_DIR)
        file(GLOB BURNOUT_SND_UNITS CONFIGURE_DEPENDS "${BURNOUT_SND_UNITS_DIR}/*.cpp")
        if(MSVC)
            set_source_files_properties(${BURNOUT_SND_UNITS} PROPERTIES COMPILE_OPTIONS
                "${BURNOUT_GENERATED_MSVC_OPT};/Ob${BURNOUT_GENERATED_INLINE_LEVEL};/bigobj")
        else()
            set_source_files_properties(${BURNOUT_SND_UNITS} PROPERTIES COMPILE_OPTIONS "${BURNOUT_GENERATED_GCC_OPTIONS}")
        endif()
        set_source_files_properties(${BURNOUT_SND_UNITS} PROPERTIES INCLUDE_DIRECTORIES
            "${BURNOUT_GENERATED_DIR};${BURNOUT_SND_UNITS_DIR};${BURNOUT_PROFILE_DIR}/host")
        target_sources(burnout_generated INTERFACE ${BURNOUT_SND_UNITS})
        set_property(SOURCE host/burnout_hle.cpp APPEND PROPERTY COMPILE_DEFINITIONS BURNOUT_SND_UNITS=1)
    endif()
else()
    add_library(burnout_generated STATIC ${BURNOUT_GENERATED})
    target_include_directories(burnout_generated PRIVATE "${BURNOUT_GENERATED_DIR}")
    target_link_libraries(burnout_generated PUBLIC psprecomp_core)
    psprecomp_enable_host_avx(burnout_generated)
endif()

set(BURNOUT_HOST_SOURCES
    host/burnout_hle.cpp
    host/burnout_bench.cpp
    host/burnout_run.cpp
    host/workload_stats.cpp
    host/audio_out.cpp
    host/sas_core.cpp
    host/sas_worker.cpp
    host/music.cpp
    host/trax.cpp
    host/core_load.cpp
    host/movie.cpp
    host/save_dialog.cpp
    host/psp_savedata.cpp
    host/filters.cpp
    host/filter_names.cpp
    host/bonus.cpp
    host/paints.cpp
    host/texture_pack.cpp
    host/iso_reader.cpp
    host/game_setup.cpp
    host/bonus_menu.cpp
    host/native_funcs.cpp
    host/car_native.cpp
    host/particles_native.cpp
    host/skid_native.cpp
    host/render_split_probe.cpp
    # Host copies of short leaves (tools/inline_leaves.py on Vita override units).
    host/inline/inline_08847D8C.cpp host/inline/inline_089B5884.cpp host/inline/inline_089B58A0.cpp
    host/inline/inline_089B6B2C.cpp host/inline/inline_089E5CF8.cpp host/inline/inline_08A0E798.cpp
    host/inline/inline_08A1C234.cpp host/inline/inline_08A34C24.cpp host/inline/inline_08A3F3AC.cpp
    host/inline/inline_08A7F6C4.cpp host/inline/inline_08A7F798.cpp
    host/effects_native.cpp
    host/collide_native.cpp
    host/mix_stereo.cpp
    host/overlay.cpp
    host/perf_counters.cpp)

# Per-frame performance counters (host/perf_counters.hpp, BRIEF_PERF_60FPS.md
# step 0): a log of average, maximum and worst 1% over 600 frames. Off: no code.
option(BURNOUT_PERF_COUNTERS "Per-frame performance counters (burnout-perf.log)" OFF)
if(BURNOUT_PERF_COUNTERS)
    # Host sources only: switching it does not rebuild the generated code.
    set_property(SOURCE ${BURNOUT_HOST_SOURCES} host/ge_gl.cpp host/ge_render.cpp host/main_vita.cpp host/main_pc.cpp host/main_headless.cpp
                 APPEND PROPERTY COMPILE_DEFINITIONS PERF_COUNTERS=1)
endif()

# First-launch install from the player's disc image: PPSSPP's PRX decrypter
# and libkirk (GPL-2.0), and the FFmpeg ATRAC3plus decoder (LGPL) as
# extracted by PPSSPP (at3_standalone). Compiled with stand-in headers for
# PPSSPP's Common/ (host/third_party/ppsspp_shim).
enable_language(C)
file(GLOB BURNOUT_KIRK_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/host/third_party/libkirk/*.c")
file(GLOB BURNOUT_AT3_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/host/third_party/at3/*.cpp")
add_library(burnout_thirdparty STATIC ${BURNOUT_KIRK_SOURCES} ${BURNOUT_AT3_SOURCES}
    host/third_party/PrxDecrypter.cpp)
target_include_directories(burnout_thirdparty
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/host" "${CMAKE_CURRENT_SOURCE_DIR}/host/third_party/ppsspp_shim"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/host/third_party/at3")
if(MSVC)
    target_compile_options(burnout_thirdparty PRIVATE /w)
    target_compile_definitions(burnout_thirdparty PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(burnout_thirdparty PRIVATE -w -O2)
    target_compile_definitions(burnout_thirdparty PRIVATE _GNU_SOURCE M_PI=3.14159265358979323846 M_SQRT1_2=0.70710678118654752440 M_SQRT2=1.41421356237309504880)
endif()

if(VITA)
    # PS Vita: the same headless runtime packaged as a VPK that benchmarks the
    # scripted race and writes ux0:data/burnout-bench.txt.
    include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)
    add_executable(burnout_vita host/main_vita.cpp ${BURNOUT_HOST_SOURCES})
    target_compile_definitions(burnout_vita PRIVATE BURNOUT_GENERATED_OPT="-O${PSPRECOMP_GENERATED_OPT_LEVEL}")
    # Sampling profiler: needs a corpus generated with PSPRECOMP_PROFILE_LABELS=1.
    option(BURNOUT_VITA_PROFILE "Sample the generated block addresses during the window" OFF)
    if(BURNOUT_VITA_PROFILE)
        target_compile_definitions(burnout_vita PRIVATE BURNOUT_VITA_PROFILE=1)
    endif()
    target_include_directories(burnout_vita PRIVATE "${BURNOUT_PROFILE_DIR}/host")
    target_link_libraries(burnout_vita PRIVATE burnout_thirdparty)
    target_link_libraries(burnout_vita PRIVATE burnout_generated
        SceDisplay_stub SceSysmem_stub ScePower_stub SceKernelThreadMgr_stub
        SceProcessmgr_stub SceLibKernel_stub SceAudio_stub SceVideodec_stub SceAppUtil_stub SceRtc_stub SceCommonDialog_stub SceSysmodule_stub pthread)
    vita_create_self(eboot.bin burnout_vita UNSAFE)
    vita_create_vpk(burnout-bench.vpk BRNB00001 eboot.bin
        VERSION 01.00
        NAME "Burnout recomp bench")

    # Rendering build: the same runtime with the GE translated to vitaGL, the
    # real pad and real-time pacing. Separate title so the bench stays intact.
    option(BURNOUT_VITA_GL "Also build the vitaGL rendering VPK" ON)
    if(BURNOUT_VITA_GL)
        add_executable(burnout_vita_gl host/main_vita.cpp host/boot_menu_vita.cpp host/ge_render.cpp host/ge_gl.cpp
            host/gl_context_vita.cpp host/alloc_stats_vita.cpp ${BURNOUT_HOST_SOURCES})
        # Memory diagnostics: every malloc/free counted (alloc_stats_vita.cpp).
        target_link_options(burnout_vita_gl PRIVATE
            -Wl,--wrap=malloc -Wl,--wrap=free -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=memalign)
        # A second build (other generated-code flags) installs next to this
        # one under its own title ID; the label shows on the launch screen.
        set(BURNOUT_VITA_GL_TITLE_ID "BRNG00001" CACHE STRING "Title ID of the rendering VPK")
        set(BURNOUT_VITA_GL_NAME "Burnout Legends 2.0" CACHE STRING "LiveArea name of the rendering VPK")
        set(BURNOUT_VITA_GL_LABEL "" CACHE STRING "Build label on the launch screen (empty: none)")
        set(BURNOUT_VITA_GL_FILES "burnout-gl" CACHE STRING "Report and log names under ux0:data/")
        target_compile_definitions(burnout_vita_gl PRIVATE
            BURNOUT_GENERATED_OPT="-O${PSPRECOMP_GENERATED_OPT_LEVEL}" BURNOUT_GE_RENDER=1 BURNOUT_VITA_GL=1
            BURNOUT_VITA_LABEL="${BURNOUT_VITA_GL_LABEL}" BURNOUT_VITA_FILES="${BURNOUT_VITA_GL_FILES}")
        if(BURNOUT_VITA_PROFILE)
            target_compile_definitions(burnout_vita_gl PRIVATE BURNOUT_VITA_PROFILE=1)
        endif()
        target_include_directories(burnout_vita_gl PRIVATE "${BURNOUT_PROFILE_DIR}/host")
        # The renderer's decode thread (one core) bounds the frame rate on the
        # Vita: its math calls set no errno (-O3 measured no faster than -O2).
        target_compile_options(burnout_vita_gl PRIVATE -fno-math-errno)
    target_link_libraries(burnout_vita_gl PRIVATE burnout_thirdparty)
        target_link_libraries(burnout_vita_gl PRIVATE burnout_generated
            vitaGL vitashark SceShaccCgExt mathneon taihen_stub SceShaccCg_stub SceKernelDmacMgr_stub
            SceGxm_stub SceDisplay_stub SceCommonDialog_stub SceAppMgr_stub SceSysmodule_stub SceIme_stub
            SceCtrl_stub SceSysmem_stub ScePower_stub SceKernelThreadMgr_stub SceProcessmgr_stub
            SceLibKernel_stub SceAudio_stub SceVideodec_stub SceAppUtil_stub SceRtc_stub SceCommonDialog_stub pthread m)
        vita_create_self(eboot_gl.bin burnout_vita_gl UNSAFE)

        # Own GXM renderer (step 4): the same game with gxm_gl.cpp's GL subset
        # on GXM in place of vitaGL (vitaGL.h only declares the functions).
        # An eboot for the installed title (no VPK: vita.cmake's SFO flags
        # pile up across targets).
        option(BURNOUT_VITA_GXM "Also build the own GXM renderer's eboot" ON)
        if(BURNOUT_VITA_GXM)
            add_executable(burnout_vita_gxm host/main_vita.cpp host/boot_menu_vita.cpp host/ge_render.cpp host/ge_gl.cpp
                host/gl_context_vita.cpp host/gxm_gl.cpp host/gxm_backend.cpp host/gxm_shaders.cpp host/alloc_stats_vita.cpp
                ${BURNOUT_HOST_SOURCES})
            target_link_options(burnout_vita_gxm PRIVATE
                -Wl,--wrap=malloc -Wl,--wrap=free -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=memalign)
            target_compile_definitions(burnout_vita_gxm PRIVATE
                BURNOUT_GENERATED_OPT="-O${PSPRECOMP_GENERATED_OPT_LEVEL}" BURNOUT_GE_RENDER=1 BURNOUT_VITA_GL=1 BURNOUT_OWN_GXM=1
                BURNOUT_VITA_LABEL="${BURNOUT_VITA_GL_LABEL}" BURNOUT_VITA_FILES="${BURNOUT_VITA_GL_FILES}")
            if(BURNOUT_VITA_PROFILE)
                target_compile_definitions(burnout_vita_gxm PRIVATE BURNOUT_VITA_PROFILE=1)
            endif()
            target_include_directories(burnout_vita_gxm PRIVATE "${BURNOUT_PROFILE_DIR}/host")
            target_compile_options(burnout_vita_gxm PRIVATE -fno-math-errno)
            target_link_libraries(burnout_vita_gxm PRIVATE burnout_thirdparty)
            target_link_libraries(burnout_vita_gxm PRIVATE burnout_generated
                mathneon taihen_stub SceShaccCg_stub SceKernelModulemgr_stub SceKernelDmacMgr_stub
                SceGxm_stub SceDisplay_stub SceCommonDialog_stub SceAppMgr_stub SceSysmodule_stub SceIme_stub
                SceCtrl_stub SceSysmem_stub ScePower_stub SceKernelThreadMgr_stub SceProcessmgr_stub
                SceLibKernel_stub SceAudio_stub SceVideodec_stub SceAppUtil_stub SceRtc_stub pthread m)
            # Profile-guided build, training run: the generated units carry
            # -fprofile-generate (BURNOUT_GENERATED_EXTRA_FLAGS); the game
            # writes their counters after two minutes of race (main_vita.cpp).
            option(BURNOUT_PGO_GENERATE "Training run of a profile-guided build (counters to ux0:data/pgo)" OFF)
            if(BURNOUT_PGO_GENERATE)
                target_compile_definitions(burnout_vita_gxm PRIVATE BURNOUT_PGO_GENERATE=1)
                target_link_libraries(burnout_vita_gxm PRIVATE gcov)
            endif()
            vita_create_self(eboot_gxm.bin burnout_vita_gxm UNSAFE)
        endif()
        # LiveArea icon (128x128, 8-bit palette PNG): game-derived art, kept
        # beside the game files, never in the repository.
        set(BURNOUT_VITA_ICON "${CMAKE_SOURCE_DIR}/../original/vita_icon0.png" CACHE FILEPATH "LiveArea icon0.png")
        set(BURNOUT_VITA_ICON_FILE)
        # (vita.cmake quotes the -a paths: patched locally for "Burnout Legends".)
        if(EXISTS "${BURNOUT_VITA_ICON}")
            set(BURNOUT_VITA_ICON_FILE FILE "${BURNOUT_VITA_ICON}" sce_sys/icon0.png)
        endif()
        # LiveArea background and gate image (840x500 bg.png, 280x158
        # startup.png, 8-bit palette) with their template.xml, same place.
        set(BURNOUT_VITA_LIVEAREA "${CMAKE_SOURCE_DIR}/../original/vita_livearea" CACHE PATH "LiveArea contents folder")
        if(EXISTS "${BURNOUT_VITA_LIVEAREA}/template.xml")
            foreach(item bg.png startup.png template.xml)
                list(APPEND BURNOUT_VITA_ICON_FILE FILE "${BURNOUT_VITA_LIVEAREA}/${item}" sce_sys/livearea/contents/${item})
            endforeach()
        endif()
        # Save slot icons of the native save dialog (PSP / PS VITA marked):
        # made from the game's save icon, beside the game files.
        set(BURNOUT_VITA_SAVE_ICONS "${CMAKE_SOURCE_DIR}/../original/save_icons" CACHE PATH "Save dialog icons folder")
        # The Bonus menu's font (Oswald Bold, SIL Open Font License).
        list(APPEND BURNOUT_VITA_ICON_FILE FILE "${CMAKE_CURRENT_SOURCE_DIR}/host/third_party/fonts/Oswald-Bold.ttf" fonts/Oswald-Bold.ttf
             FILE "${CMAKE_CURRENT_SOURCE_DIR}/host/third_party/fonts/OFL.txt" fonts/OFL.txt)
        foreach(item psp.png vita.png)
            if(EXISTS "${BURNOUT_VITA_SAVE_ICONS}/${item}")
                list(APPEND BURNOUT_VITA_ICON_FILE FILE "${BURNOUT_VITA_SAVE_ICONS}/${item}" save_icons/${item})
            endif()
        endforeach()
        # The Bonus menu's ready-made postcards (<filter id>.jpg, made with
        # burnout_headless --make-postcards; not in git: pictures of the game).
        set(BURNOUT_VITA_POSTCARDS "${CMAKE_SOURCE_DIR}/../original/postcards" CACHE PATH "Bonus postcards folder")
        file(GLOB BURNOUT_POSTCARD_FILES CONFIGURE_DEPENDS "${BURNOUT_VITA_POSTCARDS}/*.jpg")
        foreach(item ${BURNOUT_POSTCARD_FILES})
            get_filename_component(name "${item}" NAME)
            list(APPEND BURNOUT_VITA_ICON_FILE FILE "${item}" postcards/${name})
        endforeach()
        # The Signature Takedown photos shown on the awards screen
        # (<name>.png from Frontend.txd, made with tools/modding burnout_bake;
        # not in git: pictures of the game).
        set(BURNOUT_VITA_SIGNATURES "${CMAKE_SOURCE_DIR}/../original/signatures" CACHE PATH "Signature photos folder")
        file(GLOB BURNOUT_SIGNATURE_FILES CONFIGURE_DEPENDS "${BURNOUT_VITA_SIGNATURES}/*.png")
        foreach(item ${BURNOUT_SIGNATURE_FILES})
            get_filename_component(name "${item}" NAME)
            list(APPEND BURNOUT_VITA_ICON_FILE FILE "${item}" signatures/${name})
        endforeach()
        # The title movie with the 2.0 logo (original/title/startB.pmf, made
        # with tools/make_title_movie.py; not in git): read before the
        # player's own USRDIR/ovid/startB.pmf (burnout_hle.cpp, sceIoOpen).
        set(BURNOUT_VITA_TITLE_MOVIE "${CMAKE_SOURCE_DIR}/../original/title/startB.pmf" CACHE FILEPATH "Title movie shipped in the VPK")
        if(EXISTS "${BURNOUT_VITA_TITLE_MOVIE}")
            list(APPEND BURNOUT_VITA_ICON_FILE FILE "${BURNOUT_VITA_TITLE_MOVIE}" ovid/startB.pmf)
        endif()
        # BONUS 2.0's pictures (Polaroids, postcards, newspapers: original/bonus,
        # not in git: pictures of the game).
        set(BURNOUT_VITA_BONUS "${CMAKE_SOURCE_DIR}/../original/bonus" CACHE PATH "BONUS 2.0 pictures folder")
        file(GLOB BURNOUT_BONUS_FILES CONFIGURE_DEPENDS "${BURNOUT_VITA_BONUS}/*.png")
        foreach(item ${BURNOUT_BONUS_FILES})
            get_filename_component(name "${item}" NAME)
            list(APPEND BURNOUT_VITA_ICON_FILE FILE "${item}" bonus/${name})
        endforeach()
        vita_create_vpk(burnout-gl.vpk ${BURNOUT_VITA_GL_TITLE_ID} eboot_gl.bin
            VERSION 01.00
            NAME "${BURNOUT_VITA_GL_NAME}"
            ${BURNOUT_VITA_ICON_FILE})
    endif()

    # Own GXM renderer (step 4, 2026-11-23): its bricks' test app, no vitaGL.
    # Run in place of the game's eboot (run_vita.sh backs it up and puts it
    # back); no VPK (vita.cmake's SFO flags pile up across targets).
    add_executable(burnout_gxm_test host/main_gxm_test.cpp host/gxm_backend.cpp host/gxm_shaders.cpp host/filters.cpp host/filter_names.cpp)
    target_include_directories(burnout_gxm_test PRIVATE "${BURNOUT_PROFILE_DIR}/host")
    target_link_libraries(burnout_gxm_test PRIVATE SceShaccCg_stub SceKernelModulemgr_stub
        SceGxm_stub SceDisplay_stub SceCommonDialog_stub SceSysmem_stub SceKernelThreadMgr_stub SceProcessmgr_stub
        SceLibKernel_stub SceRtc_stub SceAppMgr_stub SceSysmodule_stub pthread m)
    vita_create_self(eboot_gxm_test.bin burnout_gxm_test UNSAFE)
    return()
endif()

# GE renderer: the VCS profile's software rasterizer, driven by the Burnout GE
# command stream, with the GPU backend stubbed out.
set(BURNOUT_VCS_HOST "${BURNOUT_PROFILE_DIR}/../vcs/host")
add_library(burnout_ge_render STATIC
    "${BURNOUT_VCS_HOST}/ge_renderer.cpp"
    "${BURNOUT_VCS_HOST}/vcs_config.cpp"
    "${BURNOUT_VCS_HOST}/vcs_camera_input.cpp"
    "${BURNOUT_VCS_HOST}/vcs_vehicle_input.cpp"
    "${BURNOUT_VCS_HOST}/vcs_project2dfx.cpp"
    "${BURNOUT_VCS_HOST}/vcs_project2dfx_lights.cpp"
    "${BURNOUT_VCS_HOST}/vcs_fps_overlay.cpp"
    "${BURNOUT_VCS_HOST}/framebuffer_capture.cpp"
    host/ge_gpu_backend_none.cpp)
target_include_directories(burnout_ge_render PUBLIC "${BURNOUT_VCS_HOST}")
target_link_libraries(burnout_ge_render PUBLIC psprecomp_core)
psprecomp_enable_host_avx(burnout_ge_render)

add_executable(burnout_headless host/main_headless.cpp host/ge_render.cpp host/ge_gl.cpp host/gl_context_win.cpp
    ${BURNOUT_HOST_SOURCES}
    $<$<BOOL:${WIN32}>:host/sampling_profiler_win.cpp>)
target_link_libraries(burnout_headless PRIVATE burnout_generated burnout_ge_render opengl32 winmm mfplat mfuuid ole32)
target_compile_definitions(burnout_headless PRIVATE BURNOUT_GE_RENDER=1 BURNOUT_GE_SOFTWARE=1)
target_include_directories(burnout_headless PRIVATE "${BURNOUT_PROFILE_DIR}/host")
target_link_libraries(burnout_headless PRIVATE burnout_thirdparty)
if(MSVC)
    # Guest code runs on the host stack only one dispatch deep, but generated
    # units chain natively; keep the same headroom as the VCS profile.
    target_link_options(burnout_headless PRIVATE /STACK:67108864 /DEBUG)
    # Symbols for the host code (sampling profiler); generated units unchanged.
    target_compile_options(burnout_headless PRIVATE /Zi)
endif()

# The playable PC build (main_pc.cpp): a window, pad and keyboard, sound.
# Its pictures and font are copied next to it; the game files are made at
# its first launch from the player's own disc image.
if(WIN32)
    # Its icon: the LiveArea icon made into pc_icon.ico beside the game files
    # (game-derived art, not in the repository); none when it is missing.
    set(BURNOUT_PC_ICON "${CMAKE_SOURCE_DIR}/../original/pc_icon.ico" CACHE FILEPATH "Windows icon of the PC build")
    set(BURNOUT_PC_RC)
    if(EXISTS "${BURNOUT_PC_ICON}")
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/burnout_pc.rc" "1 ICON \"${BURNOUT_PC_ICON}\"\n")
        set(BURNOUT_PC_RC "${CMAKE_CURRENT_BINARY_DIR}/burnout_pc.rc")
    endif()
    add_executable(burnout_pc host/main_pc.cpp host/ge_render.cpp host/ge_gl.cpp host/gl_context_win.cpp host/sampling_profiler_win.cpp ${BURNOUT_HOST_SOURCES} ${BURNOUT_PC_RC})
    set_target_properties(burnout_pc PROPERTIES OUTPUT_NAME burnout_legends)
    target_link_libraries(burnout_pc PRIVATE burnout_generated burnout_ge_render opengl32 winmm mfplat mfuuid ole32 burnout_thirdparty)
    target_compile_definitions(burnout_pc PRIVATE BURNOUT_GE_RENDER=1 BURNOUT_GE_SOFTWARE=1)
    target_include_directories(burnout_pc PRIVATE "${BURNOUT_PROFILE_DIR}/host")
    if(MSVC)
        # No console window: main() through the windows subsystem.
        target_link_options(burnout_pc PRIVATE /STACK:67108864 /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup)
    endif()
    set(BURNOUT_PC_PICTURES "${CMAKE_SOURCE_DIR}/../original")
    add_custom_command(TARGET burnout_pc POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:burnout_pc>/fonts"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/host/third_party/fonts/Oswald-Bold.ttf"
                "${CMAKE_CURRENT_SOURCE_DIR}/host/third_party/fonts/OFL.txt" "$<TARGET_FILE_DIR:burnout_pc>/fonts/"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${BURNOUT_PC_PICTURES}/postcards" "$<TARGET_FILE_DIR:burnout_pc>/postcards"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${BURNOUT_PC_PICTURES}/signatures" "$<TARGET_FILE_DIR:burnout_pc>/signatures")
endif()

add_executable(burnout_opcode_census tools/opcode_census.cpp)
target_link_libraries(burnout_opcode_census PRIVATE psprecomp_core)
