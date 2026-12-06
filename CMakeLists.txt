cmake_minimum_required(VERSION 3.20)
project(VoiceDeck VERSION 2.0.0 LANGUAGES C CXX)

message(STATUS "VoiceDeck - Soundpad + VoiceLab + RVC (Windows only)")

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "VoiceDeck targets Windows only (WASAPI + VB-CABLE). Linux support is not planned for now.")
endif()

# ---- vendored DSP libraries --------------------------------------------
# Only the DaisySP modules we actually use (Decimator; PitchShifter pulls in
# Phasor). Everything else in DaisySP that we touch is header-only.
add_library(daisysp STATIC
    third_party/daisysp/Effects/decimator.cpp
    third_party/daisysp/Control/phasor.cpp
)
target_include_directories(daisysp PUBLIC
    third_party/daisysp
    third_party/daisysp/Utility
    third_party/daisysp/Control
    third_party/daisysp/Effects
)

file(GLOB IIR1_SRC CONFIGURE_DEPENDS third_party/iir1/iir/*.cpp)
add_library(iir1 STATIC ${IIR1_SRC})
target_include_directories(iir1 PUBLIC third_party/iir1)

# ------------------------------------------------------------------------

add_executable(voicedeck WIN32
    src/app/main.cpp
    src/app/voicedeck.rc
    src/app/App.cpp
    src/ui/UiApp.cpp
    src/core/engine/AudioEngine.cpp
    src/ipc/ApoClient.cpp
    src/ipc/SharedSession.cpp
    src/core/capture/ProcessAudioCapture.cpp
    src/core/capture/AppAudioCaptureManager.cpp
    src/core/dsp/VoiceProcessor.cpp
    src/core/dsp/AmbientPlayer.cpp
    src/core/ai/Ort.cpp
    src/core/ai/VoiceLibrary.cpp
    src/core/ai/RvcConverter.cpp
    src/core/ai/AiVoiceService.cpp
    src/core/ai/AiVoiceStage.cpp
    src/core/soundboard/Sound.cpp
    src/core/soundboard/SoundBank.cpp
    src/core/soundboard/SoundSpectrum.cpp
    src/core/soundboard/VoiceMixer.cpp
    src/core/settings/Settings.cpp
    src/core/platform/HotkeyManager.cpp
    src/core/platform/Console.cpp
    src/core/platform/AutoStart.cpp
    src/core/platform/ApoInstaller.cpp
    src/core/platform/ApoSelfTest.cpp
    src/core/platform/DefaultAudioDevice.cpp
    src/core/platform/Elevation.cpp
    src/core/platform/ThreadAffinity.cpp
    third_party/miniaudio/miniaudio.c
)

target_include_directories(voicedeck PRIVATE
    src
    third_party
    third_party/miniaudio
    third_party/signalsmith
    third_party/onnxruntime/include
    third_party/webview2/include
)

target_compile_definitions(voicedeck PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    _WIN32_WINNT=0x0A00
    NTDDI_VERSION=0x0A00000A
)

if(MSVC)
    # main() is the real entry point in both GUI and CLI modes; the GUI
    # subsystem prevents Windows from creating a console before startup.
    target_link_options(voicedeck PRIVATE /ENTRY:mainCRTStartup)
    target_compile_options(voicedeck PRIVATE /W3 /permissive-)
    # Real-time DSP: fast FP math; /MP for quick parallel builds.
    # (Whole-program /GL+/LTCG was tried and dropped: 3x slower rebuilds for
    # no measurable audio-path gain.)
    target_compile_options(voicedeck PRIVATE /fp:fast /MP)
    # miniaudio is vendored third-party C - keep its warnings silent
    set_source_files_properties(third_party/miniaudio/miniaudio.c PROPERTIES COMPILE_OPTIONS "/W0")
else()
    target_compile_options(voicedeck PRIVATE -Wall -Wextra)
endif()

# WASAPI/COM (ole32), hotkeys/tray (user32, shell32), WebView2 UI (static loader)
target_link_libraries(voicedeck PRIVATE user32 shell32 ole32 Mmdevapi avrt daisysp iir1
    "${CMAKE_SOURCE_DIR}/third_party/webview2/lib/x64/WebView2LoaderStatic.lib")

# onnxruntime.dll is loaded dynamically (OrtGetApiBase); ship it next to the exe.
add_custom_command(TARGET voicedeck POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/third_party/onnxruntime/bin/onnxruntime.dll"
        "${CMAKE_SOURCE_DIR}/third_party/onnxruntime/bin/onnxruntime_providers_shared.dll"
        $<TARGET_FILE_DIR:voicedeck>)

# Standalone icon for the portable package; the executable also embeds it.
add_custom_command(TARGET voicedeck POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/assets/voicedeck.ico" "$<TARGET_FILE_DIR:voicedeck>/voicedeck.ico")

# The web front-end lives in a "web" folder next to the exe.
add_custom_command(TARGET voicedeck POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_SOURCE_DIR}/web" "$<TARGET_FILE_DIR:voicedeck>/web")

# Python tooling for the in-app RVC .pth -> ONNX converter.
add_custom_command(TARGET voicedeck POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_SOURCE_DIR}/tools/aivoice" "$<TARGET_FILE_DIR:voicedeck>/tools/aivoice")

if(MSVC)
    set_source_files_properties(third_party/daisysp/Effects/decimator.cpp
                                third_party/daisysp/Control/phasor.cpp
                                PROPERTIES COMPILE_OPTIONS "/W0")
endif()

# ---- shared-memory IPC smoke test ---------------------------------------
# Validates the SPSC ring over a section mapped twice at different addresses
# and the SharedSession/ApoClient wake protocol.
add_executable(ipc_smoke
    tools/ipc-smoke/ipc_smoke.cpp
    src/ipc/ApoClient.cpp
    src/ipc/SharedSession.cpp)
target_include_directories(ipc_smoke PRIVATE src)
target_compile_definitions(ipc_smoke PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(ipc_smoke PRIVATE advapi32)

# ---- shared-mode WASAPI capture probe (sAPO injection check) ------------
add_executable(wasapi_probe tools/wasapi-probe/wasapi_probe.cpp)
target_compile_definitions(wasapi_probe PRIVATE
    WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_link_libraries(wasapi_probe PRIVATE ole32 uuid)

# ---- microphone capture probe (end-to-end sAPO injection check) ---------
add_executable(mic_probe
    tools/mic-probe/mic_probe.cpp
    third_party/miniaudio/miniaudio.c)
target_include_directories(mic_probe PRIVATE third_party third_party/miniaudio)
target_compile_definitions(mic_probe PRIVATE
    WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
set_source_files_properties(third_party/miniaudio/miniaudio.c
                            PROPERTIES COMPILE_OPTIONS "/W0")

# ---- manual sAPO injection check ----------------------------------------
# Attaches to the live session and injects a sine tone into the soundboard.
add_executable(apo_tone
    tools/apo-tone/apo_tone.cpp
    src/ipc/ApoClient.cpp
    src/ipc/SharedSession.cpp)
target_include_directories(apo_tone PRIVATE src)
target_compile_definitions(apo_tone PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(apo_tone PRIVATE advapi32)

# ---- optional sAPO DLL (Direct Mic Injection) --------------------------
# Requires the WDK headers and audiobaseprocessingobject.lib. Off by default
# so a normal Windows SDK build of the app keeps working. See docs/apo/PLAN.md.
option(VOICEDECK_ENABLE_APO "Build the VoiceDeck sAPO (Direct Mic Injection)" OFF)

if(VOICEDECK_ENABLE_APO)
    add_library(voicedeck_apo SHARED
        src/apo/ApoGuids.cpp
        src/apo/ApoFactory.cpp
        src/apo/VoicedeckApo.cpp
        src/ipc/SharedSession.cpp
        src/apo/VoicedeckApo.def
    )
    set_target_properties(voicedeck_apo PROPERTIES OUTPUT_NAME VoicedeckAPO)

    target_include_directories(voicedeck_apo PRIVATE src)
    target_compile_definitions(voicedeck_apo PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
        _WIN32_WINNT=0x0A00
        NTDDI_VERSION=0x0A00000A)

    if(MSVC)
        target_compile_options(voicedeck_apo PRIVATE /W3 /permissive- /EHsc /MP)
        # An embedded manifest makes an APO fail to load in a protected audio
        # environment (documented WDK requirement).
        target_link_options(voicedeck_apo PRIVATE /MANIFEST:NO)
        # The APO is loaded into audiodg.exe: do not depend on the VC runtime.
        set_property(TARGET voicedeck_apo PROPERTY MSVC_RUNTIME_LIBRARY
            "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()

    target_link_libraries(voicedeck_apo PRIVATE
        audiobaseprocessingobject
        audiomediatypecrt
        advapi32
        ole32
        uuid)

    # Loads the DLL without registering it and exercises the full RT path
    # (passthrough + shared-memory injection) in-process.
    add_executable(apo_smoke
        tools/apo-smoke/apo_smoke.cpp
        src/ipc/ApoClient.cpp
        src/ipc/SharedSession.cpp)
    target_include_directories(apo_smoke PRIVATE src)
    target_compile_definitions(apo_smoke PRIVATE
        UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(apo_smoke PRIVATE audiomediatypecrt advapi32 ole32 uuid)
    add_dependencies(apo_smoke voicedeck_apo)
endif()
