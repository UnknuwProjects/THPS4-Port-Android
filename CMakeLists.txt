# Tony Hawk's Pro Skater 4 (original Xbox), statically recompiled, as an Android library: libmain.so, loaded by
# SDL's activity. The x86 code is recompiled first (build.bat): this build takes generated/game as it is, with
# the SDK's portable runtime, the game's sources in src and the host in native.
#
# The SDK is this project's fork of XboxXBE-Recomp (UnknuwProjects/XboxXBERecomp), pinned below: upstream
# 99078b1 plus XDK 4928 support, which was recovered from this game - THPS4 was built with XDK 4928, a version
# the upstream recompiler did not cover. Its scanner finds the same 143/248 functions and 11/13 data as on
# main, and its recompiler emits the same static partitions.

cmake_minimum_required(VERSION 3.22)
project(thps4_android LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(REPO ${CMAKE_CURRENT_SOURCE_DIR})
set(NATIVE ${CMAKE_CURRENT_SOURCE_DIR}/native)
set(GAME ${CMAKE_CURRENT_SOURCE_DIR}/src)  # the game's hooks and identity (src/common, src/game)

# the SDK: sdk/ in the repo, a checkout beside it, else downloaded at the pin
include(FetchContent)
if(EXISTS ${REPO}/sdk/cmake/XbeRecomp.cmake)
    set(SDK ${REPO}/sdk)
elseif(EXISTS ${REPO}/../XboxXBE-Recomp/cmake/XbeRecomp.cmake)
    get_filename_component(SDK ${REPO}/../XboxXBE-Recomp ABSOLUTE)
else()
    FetchContent_Declare(xbe_sdk GIT_REPOSITORY https://github.com/UnknuwProjects/XboxXBERecomp.git
                         GIT_TAG 1ee7d18290fae42e9c1e10c4fc73c3e6c6e8cb12)
    FetchContent_MakeAvailable(xbe_sdk)
    set(SDK ${xbe_sdk_SOURCE_DIR})
endif()

# the recompiled code and the xbe it came from
set(XBE_GENERATED ${REPO}/generated/game CACHE PATH "the recompiled code of default.xbe")
set(XBE_IMAGE ${REPO}/assets/default.xbe CACHE FILEPATH "the xbe it was recompiled from")
set(GEN ${XBE_GENERATED})
set(XBE ${XBE_IMAGE})
if(NOT EXISTS ${GEN}/x86_func_mapping.cpp OR NOT EXISTS ${XBE})
    message(FATAL_ERROR "No recompiled code: put the game in assets/ or iso/ and run build.bat, it writes generated/game")
endif()
file(STRINGS ${REPO}/config/game.toml GAME_PARTITIONS REGEX "^partitions *=")
string(REGEX MATCH "[0-9]+" GAME_PARTITIONS "${GAME_PARTITIONS}")
math(EXPR last "${GAME_PARTITIONS} - 1")
set(GEN_SOURCES ${GEN}/x86_func_mapping.cpp)
foreach(i RANGE ${last})
    list(APPEND GEN_SOURCES ${GEN}/x86_recomp.${i}.cpp)
endforeach()
file(SHA1 ${XBE} xbe_sha1)
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/image_sha1.cpp CONTENT "extern const char kImageSha1[] = \"${xbe_sha1}\";\n")
# the build's version for the log: the commit when the project is in git, else unknown
set(BUILD_COMMIT "unknown")
find_package(Git QUIET)
if(GIT_EXECUTABLE)
    execute_process(COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD WORKING_DIRECTORY ${REPO}
                    OUTPUT_VARIABLE head OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE failed)
    if(NOT failed AND head)
        set(BUILD_COMMIT ${head})
    endif()
endif()
# the human version: the repo VERSION file names every build, and the
# build wrapper stamps it into the APK's versionName and file name.
set(BUILD_VERSION "dev")
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/VERSION)
    file(READ ${CMAKE_CURRENT_SOURCE_DIR}/VERSION BUILD_VERSION)
    string(STRIP "${BUILD_VERSION}" BUILD_VERSION)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/VERSION)
endif()
# the second-install test variant (-PportVariantB in the app's Gradle
# file): the same tree under its own package, with its own log file.
# The stamp says so, so a log from it can never be mistaken for a
# release build's.
if(PORT_VARIANT_B)
    add_compile_definitions(PORT_VARIANT_B)
    set(BUILD_VERSION "variant-b")
endif()
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/build_info.h CONTENT "#define BUILD_COMMIT \"${BUILD_COMMIT}\"\n#define BUILD_VERSION \"${BUILD_VERSION}\"\n")
message(STATUS "THPS4: ${GAME_PARTITIONS} recomp partitions, xbe sha1 ${xbe_sha1}, commit ${BUILD_COMMIT}")

# dependencies: on Android SDL3 from the checkout Gradle makes (its Java side goes into the APK); the rest fetched
set(SDL_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/SDL)
if(NOT ANDROID AND NOT EXISTS ${SDL_DIR}/CMakeLists.txt)
    FetchContent_Declare(SDL3 GIT_REPOSITORY https://github.com/libsdl-org/SDL.git GIT_TAG release-3.4.16 GIT_SHALLOW TRUE)
    FetchContent_GetProperties(SDL3)
    if(NOT sdl3_POPULATED)
        FetchContent_Populate(SDL3)
    endif()
    set(SDL_DIR ${sdl3_SOURCE_DIR})
endif()
if(NOT TARGET SDL3::SDL3)
    if(NOT EXISTS ${SDL_DIR}/CMakeLists.txt)
        message(FATAL_ERROR "SDL3 is missing from ${SDL_DIR}: the Gradle build clones it")
    endif()
    set(SDL_SHARED ${ANDROID} CACHE BOOL "" FORCE)
    if(ANDROID)
        set(SDL_STATIC OFF CACHE BOOL "" FORCE)
    else()
        set(SDL_STATIC ON CACHE BOOL "" FORCE)
    endif()
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_RENDER OFF CACHE BOOL "" FORCE)
    set(SDL_GPU OFF CACHE BOOL "" FORCE)
    set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
    add_subdirectory(${SDL_DIR} ${CMAKE_CURRENT_BINARY_DIR}/SDL EXCLUDE_FROM_ALL)
endif()

set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
set(ENABLE_HLSL ON CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BUILD_EXTERNAL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(glslang GIT_REPOSITORY https://github.com/KhronosGroup/glslang.git GIT_TAG 16.0.0 GIT_SHALLOW TRUE)
FetchContent_Declare(tomlplusplus GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git GIT_TAG v3.4.0 GIT_SHALLOW TRUE)
FetchContent_Declare(imgui GIT_REPOSITORY https://github.com/ocornut/imgui.git GIT_TAG v1.91.0 GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(glslang tomlplusplus imgui)

# the SDK's runtime but its Windows parts: the app layer (native/app_host.cpp is Android's), the D3D12 GPU
# backend (native/vulkan.cpp replaces it), XAudio2 (native/audio.cpp replaces it), and the render thread -
# it includes x86 intrinsics headers and does not compile for ARM, so THPS4 forks it into src/d3d/.
# The SDK's own xdk/d3d8.cpp and xdk/dsound.cpp stay in for now too: THPS4's src/ forks of them do not
# exist yet. core/input.cpp is forked into native/ instead:
# hot-plug arrives from the main thread there, and the touch controls and keyboard/mouse merge in.
file(GLOB RUNTIME_SOURCES ${SDK}/runtime/*/*.cpp)
list(FILTER RUNTIME_SOURCES EXCLUDE REGEX
     "/runtime/app/|/gpu/(d3d12|render_thread)\\.cpp$|/audio/xaudio2\\.cpp$|/core/input\\.cpp$")
# the game's sources: its identity and hooks
file(GLOB GAME_HOST_SOURCES CONFIGURE_DEPENDS ${GAME}/*/*.cpp)
file(GLOB HOST_PLATFORM_SOURCES CONFIGURE_DEPENDS ${NATIVE}/*.cpp)
# main.cpp is Android's; a *_linux.cpp would be a PC's
list(FILTER HOST_PLATFORM_SOURCES EXCLUDE REGEX "_linux\\.cpp$")
set(IMGUI_SOURCES ${imgui_SOURCE_DIR}/imgui.cpp ${imgui_SOURCE_DIR}/imgui_draw.cpp ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp)
# the Vulkan backend loads its functions through the port's own dispatch
# (ImGui_ImplVulkan_LoadFunctions), so it works with a custom GPU driver too
set_source_files_properties(${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp
    PROPERTIES COMPILE_DEFINITIONS "VK_NO_PROTOTYPES")

set(ALL_SOURCES ${RUNTIME_SOURCES} ${GAME_HOST_SOURCES} ${HOST_PLATFORM_SOURCES} ${GEN_SOURCES} ${IMGUI_SOURCES}
    ${CMAKE_CURRENT_BINARY_DIR}/image_sha1.cpp)
if(ANDROID)
    add_library(main SHARED ${ALL_SOURCES})
else()
    add_executable(main ${ALL_SOURCES})
    set_target_properties(main PROPERTIES OUTPUT_NAME thps4)
endif()
# compat/ for the SDK's x86 header on ARM (an x86 host has its own), the SDK harness's for the Winsock and DXGI
# names its portable runtime uses
if(ANDROID OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
    target_include_directories(main PRIVATE ${NATIVE}/compat)
endif()
target_include_directories(main PRIVATE ${SDK}/harness/compat ${NATIVE} ${GAME} ${SDK}/runtime ${GEN}
                           ${CMAKE_CURRENT_BINARY_DIR} ${glslang_SOURCE_DIR})
target_include_directories(main SYSTEM PRIVATE ${imgui_SOURCE_DIR})
# x86 chars are signed, as the game's code and the runtime were written for
target_compile_options(main PRIVATE -fno-strict-aliasing -fsigned-char)
set(HOST_SOURCES ${RUNTIME_SOURCES} ${GAME_HOST_SOURCES} ${HOST_PLATFORM_SOURCES})
set_source_files_properties(${HOST_SOURCES} PROPERTIES COMPILE_OPTIONS "-include;${NATIVE}/compat/crt.h")
# glslang's HLSL entry points exist in a translation unit only under this define (the sister ports' line)
set_source_files_properties(${NATIVE}/vk_shader.cpp PROPERTIES COMPILE_DEFINITIONS ENABLE_HLSL)
set_source_files_properties(${GEN_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-O2;-w;-fno-strict-aliasing;-fsigned-char")
target_link_libraries(main PRIVATE SDL3::SDL3 tomlplusplus::tomlplusplus glslang glslang-default-resource-limits)
if(ANDROID)
    target_link_libraries(main PRIVATE vulkan android log mediandk z)
else()
    find_package(Vulkan REQUIRED)
    find_package(Threads REQUIRED)
    target_link_libraries(main PRIVATE Vulkan::Vulkan Threads::Threads ${CMAKE_DL_LIBS})
    find_package(ZLIB)
    if(ZLIB_FOUND)
        target_link_libraries(main PRIVATE ZLIB::ZLIB)
        target_compile_definitions(main PRIVATE HAVE_ZLIB)
    endif()
endif()
if(ANDROID)
    # 16 KB pages, as Android 15 devices may have
    target_link_options(main PRIVATE -Wl,-z,max-page-size=16384)
endif()
# diagnostic builds: the SDK's full info/warn logging (file opens, unhandled exports,
# unsupported sound formats) - release builds keep only report and error lines.
# On while the save-space and music faults are hunted; see sdk/LOCAL_PATCHES.md.
target_compile_definitions(main PRIVATE XBE_VERBOSE_LOG)
