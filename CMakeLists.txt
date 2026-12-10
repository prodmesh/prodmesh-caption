cmake_minimum_required(VERSION 3.21)
project(ProdMeshCaption VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Qt6 REQUIRED COMPONENTS Widgets Multimedia Network WebSockets)
qt_standard_project_setup()

# PortAudio: Qt Multimedia cannot address discrete channels (ChannelConfig is a
# positional 22.2 speaker bitmask), and discrete multichannel is the premise of
# this app. See AGENTS.md.
find_path(PORTAUDIO_INCLUDE_DIR portaudio.h
          HINTS /opt/homebrew/opt/portaudio/include /usr/local/opt/portaudio/include)
find_library(PORTAUDIO_LIBRARY NAMES portaudio
             HINTS /opt/homebrew/opt/portaudio/lib /usr/local/opt/portaudio/lib)
if(NOT PORTAUDIO_INCLUDE_DIR OR NOT PORTAUDIO_LIBRARY)
    message(FATAL_ERROR "PortAudio not found (brew install portaudio)")
endif()

qt_add_executable(caption
    src/main.cpp
    src/ring.h src/resample.h src/automix.h src/channels.h src/audio.h
    src/stt.h src/stt_null.h src/stt_apple.h src/pipeline.h src/transcript.h
    src/widgets.h src/dialogs.h src/mainwindow.h)

target_include_directories(caption PRIVATE ${PORTAUDIO_INCLUDE_DIR})
target_link_libraries(caption PRIVATE
    Qt6::Widgets Qt6::Multimedia Qt6::Network Qt6::WebSockets
    ${PORTAUDIO_LIBRARY})
target_compile_definitions(caption PRIVATE APP_VERSION="${PROJECT_VERSION}")
set_target_properties(caption PROPERTIES OUTPUT_NAME "ProdMeshCaption")

if(WIN32)
    set_target_properties(caption PROPERTIES WIN32_EXECUTABLE TRUE)
endif()

if(APPLE)
    # Apple SpeechAnalyzer shim. CMake cannot compile Swift and C++ in the same
    # target, so this is a separate STATIC library — static specifically so
    # macdeployqt has nothing extra to do and there is no dylib to re-sign.
    #
    # Swift is supported only by the Ninja and Xcode generators (build.sh forces
    # Ninja). The Ninja path resolves swiftc from PATH without calling xcrun, so
    # Command Line Tools alone are enough — verified, no full Xcode required.
    enable_language(Swift)
    add_library(pmcaption_speech STATIC swift/SpeechShim.swift)
    set_target_properties(pmcaption_speech PROPERTIES
        AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    # The C header is imported as a bridging header rather than regenerated:
    # @_cdecl symbols never appear in -emit-objc-header output, so the header
    # is the contract of record and both sides read the same file.
    target_compile_options(pmcaption_speech PRIVATE
        "SHELL:-import-objc-header ${CMAKE_CURRENT_SOURCE_DIR}/swift/include/pmcaption_speech.h")

    target_include_directories(caption PRIVATE swift/include)
    target_link_libraries(caption PRIVATE
        pmcaption_speech
        "-framework CoreAudio" "-framework AudioToolbox"
        "-framework AudioUnit" "-framework CoreServices"
        "-framework Speech" "-framework AVFoundation" "-framework CoreMedia")
    target_compile_definitions(caption PRIVATE PMC_HAVE_APPLE_STT=1)

    # Linking a Swift archive makes CMake choose swiftc as the linker driver for
    # the whole executable, and swiftc rejects the -Wl,-u,... flag Qt passes for
    # its permission plugins. Force the C++ driver back. The Swift runtime still
    # resolves: it ships with macOS, and the archive carries LC_LINKER_OPTION
    # autolink hints — the explicit -L is belt and braces if a future toolchain
    # drops those.
    set_target_properties(caption PROPERTIES LINKER_LANGUAGE CXX)
    target_link_options(caption PRIVATE
        "-L${CMAKE_OSX_SYSROOT}/usr/lib/swift")

    set_target_properties(caption PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/macos/Info.plist.in"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}")
endif()

# Dev-only test rig: plays a synthetic multi-channel "virtual soundcheck" out
# to a loopback device so the capture path can be exercised without a console.
# Never built by CI, never shipped.
if(APPLE)
    add_executable(soundcheck EXCLUDE_FROM_ALL tools/soundcheck.c)
    set_target_properties(soundcheck PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    target_link_libraries(soundcheck PRIVATE
        "-framework CoreAudio" "-framework AudioToolbox" "-framework CoreFoundation")
endif()

option(PMC_BUILD_CONTRACT_TESTS "Build synthetic socket API fixture" OFF)
if(PMC_BUILD_CONTRACT_TESTS)
    qt_add_executable(caption-api-fixture tests/api-fixture.cpp)
    target_include_directories(caption-api-fixture PRIVATE src)
    target_compile_definitions(caption-api-fixture PRIVATE APP_VERSION="${PROJECT_VERSION}")
    target_link_libraries(caption-api-fixture PRIVATE Qt6::Core Qt6::Gui Qt6::Network Qt6::WebSockets)
endif()
