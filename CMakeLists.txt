cmake_minimum_required(VERSION 3.28)
if(APPLE)
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "")
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "")
endif()
project(StrudelVST VERSION 0.2.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)

include(FetchContent)
FetchContent_Declare(juce GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 9.0.7 GIT_SHALLOW ON EXCLUDE_FROM_ALL)
set(QJS_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(quickjs GIT_REPOSITORY https://github.com/quickjs-ng/quickjs.git GIT_TAG v0.18.0 GIT_SHALLOW ON EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(juce quickjs)
if(WIN32)
    # WebView2 SDK (NuGet package is a zip) for the editor UI; JUCE's FindWebView2 globs for this folder name.
    # macOS uses the system WKWebView instead.
    FetchContent_Declare(webview2
        URL https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/1.0.4402.50
        DOWNLOAD_NAME webview2.zip
        SOURCE_DIR ${CMAKE_BINARY_DIR}/nuget/Microsoft.Web.WebView2)
    FetchContent_MakeAvailable(webview2)
    set(JUCE_WEBVIEW2_PACKAGE_LOCATION ${CMAKE_BINARY_DIR}/nuget)
    set(STRUDEL_FORMATS VST3 Standalone)
    set(STRUDEL_WEBVIEW2 TRUE)
else()
    set(STRUDEL_FORMATS VST3 AU Standalone)
    set(STRUDEL_WEBVIEW2 FALSE)
endif()

# The js/*.bundle.js files come from `npm run build` in js/ (committed, so C++ builds don't need node).
juce_add_binary_data(StrudelJS SOURCES js/strudel.bundle.js js/ui.bundle.js js/ui/index.html)
set_target_properties(StrudelJS PROPERTIES POSITION_INDEPENDENT_CODE ON)

juce_add_plugin(StrudelVST
    COMPANY_NAME "StrudelVST"
    PLUGIN_MANUFACTURER_CODE Stdv
    PLUGIN_CODE Stdl
    FORMATS ${STRUDEL_FORMATS}
    PRODUCT_NAME "Strudel"
    IS_SYNTH TRUE
    NEEDS_MIDI_INPUT TRUE
    NEEDS_MIDI_OUTPUT TRUE
    NEEDS_WEBVIEW2 ${STRUDEL_WEBVIEW2}
    COPY_PLUGIN_AFTER_BUILD FALSE)

target_sources(StrudelVST PRIVATE src/Plugin.cpp src/Voice.cpp)
target_compile_definitions(StrudelVST PUBLIC JUCE_USE_WIN_WEBVIEW2_WITH_STATIC_LINKING=1 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(StrudelVST
    PRIVATE StrudelJS qjs juce::juce_audio_utils juce::juce_gui_extra juce::juce_dsp juce::juce_osc
    PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_lto_flags juce::juce_recommended_warning_flags)

# Runnable check: Strudel engine inside QuickJS, no JUCE involved.
enable_testing()
juce_add_console_app(engine_test)
target_sources(engine_test PRIVATE tests/engine_test.cpp src/Voice.cpp)
target_include_directories(engine_test PRIVATE src)
target_compile_definitions(engine_test PRIVATE JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0)
target_link_libraries(engine_test PRIVATE StrudelJS qjs juce::juce_audio_formats juce::juce_dsp juce::juce_recommended_config_flags)
add_test(NAME engine_test COMMAND engine_test)

juce_add_console_app(host_test)
target_sources(host_test PRIVATE tests/host_test.cpp)
target_compile_definitions(host_test PRIVATE JUCE_PLUGINHOST_VST3=1 JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0)
target_link_libraries(host_test PRIVATE juce::juce_audio_processors juce::juce_recommended_config_flags)
