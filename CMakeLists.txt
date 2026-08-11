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
    src/stt.h src/stt_null.h src/transcript.h)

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
    target_link_libraries(caption PRIVATE
        "-framework CoreAudio" "-framework AudioToolbox"
        "-framework AudioUnit" "-framework CoreServices")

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
