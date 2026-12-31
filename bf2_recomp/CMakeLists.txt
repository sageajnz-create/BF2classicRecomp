cmake_minimum_required(VERSION 3.20)

# ============================================================================
# Star Wars: Battlefront II - Native PC Static Recompilation
# ============================================================================

project(swbf2_recomp C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
)

set(XBOXRECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../tools/xboxrecomp" CACHE PATH
    "Path to the xboxrecomp toolkit root directory")

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(XBOXRECOMP_BUILD_D3D8 OFF)
    option(BF2_ENABLE_OPENGL "Build the experimental OpenGL world renderer" OFF)
endif()
add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)

# Recompiled generated C sources
file(GLOB RECOMP_GEN_SOURCES CONFIGURE_DEPENDS "src/recomp/gen/*.c")

set(GAME_SOURCES
    src/main.c
    src/cmdline_parser.c
    src/game_setup.c
    src/recomp_manual.c
    src/xnet_hle.c
    src/xnet_hle_guest.c
)
if(WIN32)
    list(APPEND GAME_SOURCES
        src/bf2_recomp.rc
        src/gpu_resolve.c
        src/gpu_shader_jit.c
        src/gpu_world.c
        src/host_profile.c
        src/overlay_config.c
        src/overlay_draw.c
        src/overlay_menu.c
    )
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND BF2_ENABLE_OPENGL)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(EPOXY REQUIRED IMPORTED_TARGET epoxy)
    list(APPEND GAME_SOURCES
        src/gpu_shader_jit_gl.c
        src/gpu_world_gl.c
        src/overlay_config.c
        src/overlay_draw.c
        src/overlay_menu.c
    )
    target_compile_definitions(xbox_video PRIVATE BF2_ENABLE_OPENGL=1)
endif()

add_executable(${PROJECT_NAME}
    ${GAME_SOURCES}
    ${RECOMP_GEN_SOURCES}
)
target_link_libraries(${PROJECT_NAME} PRIVATE xboxrecomp)

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/recomp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/gen
    ${XBOXRECOMP_DIR}/include
)

if(WIN32)
    include(cmake/RendererShaders.cmake)
    bf2_world_shaders(${PROJECT_NAME})
    bf2_resolve_shader(${PROJECT_NAME})
    target_link_libraries(${PROJECT_NAME} PRIVATE
        d3d11 d3dcompiler dxgi dxguid xinput winmm dbghelp ws2_32 iphlpapi
        ole32 shell32 uuid
    )
else()
    target_link_libraries(${PROJECT_NAME} PRIVATE pthread)
    if(TARGET PkgConfig::EPOXY)
        set_property(SOURCE src/main.c APPEND PROPERTY COMPILE_DEFINITIONS BF2_ENABLE_OPENGL=1)
        target_link_libraries(${PROJECT_NAME} PRIVATE PkgConfig::EPOXY)
    endif()
endif()

if(MSVC)
    # MSVC's optimizer can spend hours/hang on massive recompiled switch/block chunks.
    set_source_files_properties(
        src/recomp/gen/recomp_0016.c
        src/recomp/gen/recomp_0027.c
        src/recomp/gen/recomp_0050.c
        PROPERTIES COMPILE_OPTIONS /Od
    )
    set_source_files_properties(
        src/gpu_world.c
        PROPERTIES COMPILE_OPTIONS /arch:AVX2
    )

    target_link_options(${PROJECT_NAME} PRIVATE
        /LARGEADDRESSAWARE
        /DEBUG:FULL
        /OPT:REF
        # Identical-code folding merges byte-identical functions, which leaves
        # this app's sampling profiler (host_profile.c) reporting hot code under
        # an unrelated folded neighbour's name. Off, symbols name what ran.
        /OPT:NOICF
    )
    target_compile_options(${PROJECT_NAME} PRIVATE /bigobj /MP)
else()
    # Statically recompiled x86 integer arithmetic relies on two's-complement
    # wraparound (e.g. FNV-1a signed multiply hashes) and guest memory aliasing.
    target_compile_options(${PROJECT_NAME} PRIVATE -fno-strict-aliasing -fwrapv)
endif()

# Automatically deploy the Windows build to the development game directory.
option(BF2_COPY_TO_GAME_FILES "Copy the Windows build into the development game directory" ON)
if(WIN32 AND BF2_COPY_TO_GAME_FILES)
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/game_files"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:${PROJECT_NAME}>"
            "${CMAKE_CURRENT_SOURCE_DIR}/game_files/$<TARGET_FILE_NAME:${PROJECT_NAME}>"
        COMMAND ${CMAKE_COMMAND}
            "-DDEFAULT_INI=${CMAKE_CURRENT_SOURCE_DIR}/../bf2_recomp.ini"
            "-DGAME_DIR=${CMAKE_CURRENT_SOURCE_DIR}/game_files"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/SeedGameConfig.cmake"
        COMMENT "Deploying swbf2_recomp.exe to game_files"
        VERBATIM
    )
endif()

# Stage the host's runtime. The Windows package also includes the Wine helper. The user
# supplies the disc files separately in this same directory.
install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION .)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/../bf2_recomp.ini" DESTINATION .)
if(WIN32)
    install(PROGRAMS "${CMAKE_CURRENT_SOURCE_DIR}/../run_swbf2_linux.sh" DESTINATION .)
endif()

# ============================================================================
# Overlay Menu Unit Tests
# ============================================================================
enable_testing()

add_executable(check_cli_args tests/check_cli_args.c src/cmdline_parser.c)
add_test(NAME check_cli_args COMMAND check_cli_args)

add_executable(check_xnet_hle tests/check_xnet_hle.c src/xnet_hle.c)
target_include_directories(check_xnet_hle PRIVATE src)
if(WIN32)
    target_link_libraries(check_xnet_hle PRIVATE ws2_32 iphlpapi)
else()
    target_link_libraries(check_xnet_hle PRIVATE pthread)
endif()
add_test(NAME check_xnet_hle COMMAND check_xnet_hle)

add_executable(check_mkb_aim tests/check_mkb_aim.c)
target_link_libraries(check_mkb_aim PRIVATE xbox_input)
if(NOT WIN32)
    target_link_libraries(check_mkb_aim PRIVATE m)
endif()
add_test(NAME check_mkb_aim COMMAND check_mkb_aim)

if(WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(check_overlay_config
        tests/check_overlay_config.c
        src/overlay_config.c
    )
    target_include_directories(check_overlay_config PRIVATE src "${XBOXRECOMP_DIR}/src/input")
    add_test(NAME check_overlay_config COMMAND check_overlay_config)

    add_executable(check_overlay_draw
        tests/check_overlay_draw.c
        src/overlay_draw.c
    )
    target_include_directories(check_overlay_draw PRIVATE src)
    add_test(NAME check_overlay_draw COMMAND check_overlay_draw)
endif()

if(WIN32 OR BF2_ENABLE_OPENGL)
    add_executable(check_overlay_widgets
        tests/check_overlay_widgets.c
        src/overlay_menu.c
        src/overlay_draw.c
        src/overlay_config.c
    )
    target_include_directories(check_overlay_widgets PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}" "${XBOXRECOMP_DIR}/src/input")
    if(WIN32)
        target_link_libraries(check_overlay_widgets PRIVATE d3d11 d3dcompiler dxgi)
    else()
        target_sources(check_overlay_widgets PRIVATE src/gpu_shader_jit_gl.c)
        target_include_directories(check_overlay_widgets PRIVATE "${XBOXRECOMP_DIR}/src/kernel")
        target_link_libraries(check_overlay_widgets PRIVATE PkgConfig::EPOXY m)
    endif()
    add_test(NAME check_overlay_widgets COMMAND check_overlay_widgets)
endif()

# These fixtures use assert for their checks, including in Release builds.
foreach(test_target check_cli_args check_xnet_hle check_mkb_aim check_overlay_config check_overlay_draw check_overlay_widgets)
    if(TARGET ${test_target})
        if(MSVC)
            target_compile_options(${test_target} PRIVATE /UNDEBUG)
        else()
            target_compile_options(${test_target} PRIVATE -UNDEBUG)
        endif()
    endif()
endforeach()
