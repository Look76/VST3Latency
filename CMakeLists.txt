cmake_minimum_required(VERSION 3.22)
project(VST3Latency VERSION 1.4.4 LANGUAGES C CXX)

if(MSVC)
    # A portable Release executable should not require a separate VC runtime setup.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

include(FetchContent)
FetchContent_Declare(JUCE
    GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
    GIT_TAG 8.0.8
    GIT_SHALLOW TRUE
    PATCH_COMMAND "${CMAKE_COMMAND}" "-DSOURCE_DIR=<SOURCE_DIR>"
                  -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/PatchJuceVst3.cmake")
FetchContent_MakeAvailable(JUCE)

set(vst3_latency_icon "${CMAKE_CURRENT_SOURCE_DIR}/AppIcon.png")
juce_add_gui_app(VST3Latency
    PRODUCT_NAME "VST3 Latency"
    ICON_BIG "${vst3_latency_icon}"
    VERSION 1.4.4
    BUNDLE_ID com.vst3latency.desktop
    MICROPHONE_PERMISSION_ENABLED TRUE
    MICROPHONE_PERMISSION_TEXT "A VST3 plug-in may request audio input during scanning. VST3 Latency does not use the microphone to measure latency.")
if(WIN32)
    juce_add_binary_data(VST3LatencyIcon
        HEADER_NAME VST3LatencyIconData.h
        NAMESPACE VST3LatencyIconData
        SOURCES "${vst3_latency_icon}")
    target_link_libraries(VST3Latency PRIVATE VST3LatencyIcon shell32)
endif()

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

option(VST3LATENCY_TEST_MODULE "Build the VST3 metadata integration fixture" OFF)
if(WIN32 AND VST3LATENCY_TEST_MODULE)
    juce_add_plugin(VST3MetadataFixture
        COMPANY_NAME "VST3 Latency Tests"
        PLUGIN_MANUFACTURER_CODE Ltcy
        PLUGIN_CODE LmFx
        FORMATS VST3
        PRODUCT_NAME "Latency Metadata Fixture"
        VST3_AUTO_MANIFEST FALSE)
    target_sources(VST3MetadataFixture PRIVATE tests/MetadataFixture.cpp)
    target_compile_features(VST3MetadataFixture PRIVATE cxx_std_17)
    target_compile_definitions(VST3MetadataFixture PRIVATE JUCE_VST3_CAN_REPLACE_VST2=0)
    target_link_libraries(VST3MetadataFixture PRIVATE juce::juce_audio_processors)
endif()
