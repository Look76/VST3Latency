cmake_minimum_required(VERSION 3.22)
project(VST3Latency VERSION 1.0.9 LANGUAGES C CXX)

if(MSVC)
    # A portable Release executable should not require a separate VC runtime setup.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

include(FetchContent)
FetchContent_Declare(JUCE
    GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
    GIT_TAG 8.0.8
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(JUCE)

juce_add_gui_app(VST3Latency
    PRODUCT_NAME "VST3 Latency"
    ICON_BIG "${CMAKE_CURRENT_SOURCE_DIR}/AppIcon.png"
    VERSION 1.0.9
    BUNDLE_ID com.vst3latency.desktop
    MICROPHONE_PERMISSION_ENABLED TRUE
    MICROPHONE_PERMISSION_TEXT "A VST3 plug-in may request audio input during scanning. VST3 Latency does not use the microphone to measure latency.")
target_sources(VST3Latency PRIVATE Main.cpp)
target_compile_features(VST3Latency PRIVATE cxx_std_17)
if(MSVC)
    target_compile_options(VST3Latency PRIVATE /utf-8)
endif()
target_compile_definitions(VST3Latency PRIVATE
    JUCE_PLUGINHOST_VST3=1 JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_USE_CAMERA=0 JUCE_MODAL_LOOPS_PERMITTED=0)
target_link_libraries(VST3Latency PRIVATE
    juce::juce_audio_processors juce::juce_gui_basics
    juce::juce_recommended_config_flags)
