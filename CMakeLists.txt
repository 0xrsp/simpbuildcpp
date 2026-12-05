cmake_minimum_required(VERSION 3.29)
project(simpbuild LANGUAGES C CXX)

if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    message(FATAL_ERROR "Build with clang-cl (see CMakePresets.json)")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")

add_library(sb_flags INTERFACE)
target_compile_options(sb_flags INTERFACE /EHs-c- /GR- /clang:-march=x86-64-v2 /clang:-mtune=generic /utf-8 /Zc:__cplusplus
    /guard:cf /Brepro)
target_compile_definitions(sb_flags INTERFACE
    _HAS_EXCEPTIONS=0 WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
target_include_directories(sb_flags INTERFACE ${CMAKE_SOURCE_DIR}/src)

add_library(sb_warnings INTERFACE)
target_compile_options(sb_warnings INTERFACE /W4 -Wno-missing-field-initializers -Wno-unused-parameter)

# libzcomms (git submodule). It builds with simpbuild itself (libzcomms.sb), so the areas simpbuild needs are compiled
# here directly, with the same flags (libzcomms.sb: zc_flags, Control Flow Guard on). SB_ZCOMMS_DIR lets a worktree
# without the submodule checked out use another copy.
set(SB_ZCOMMS_DIR ${CMAKE_SOURCE_DIR}/third_party/libzcomms CACHE PATH "libzcomms checkout")
add_library(zc_flags INTERFACE)
target_compile_options(zc_flags INTERFACE /EHs-c- /GR- /clang:-march=x86-64-v2 /clang:-mtune=generic /utf-8 /Zc:__cplusplus
    /guard:cf)
target_compile_definitions(zc_flags INTERFACE
    _HAS_EXCEPTIONS=0 WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
function(sb_zc_lib name)
    cmake_parse_arguments(A "" "" "SRC;DEPS" ${ARGN})
    add_library(${name} STATIC ${A_SRC})
    target_include_directories(${name} PUBLIC ${SB_ZCOMMS_DIR}/include)
    target_link_libraries(${name} PUBLIC ${A_DEPS} PRIVATE zc_flags sb_warnings)
endfunction()
foreach(area core text fs os net)
    file(GLOB zc_${area}_src CONFIGURE_DEPENDS ${SB_ZCOMMS_DIR}/src/${area}/*.cpp ${SB_ZCOMMS_DIR}/src/${area}/*.c)
endforeach()
sb_zc_lib(zc_core SRC ${zc_core_src} DEPS kernel32 bcrypt)
sb_zc_lib(zc_text SRC ${zc_text_src} DEPS zc_core)
sb_zc_lib(zc_fs   SRC ${zc_fs_src}   DEPS zc_text zc_core advapi32 shell32 ole32 shlwapi)
sb_zc_lib(zc_os   SRC ${zc_os_src}   DEPS zc_core advapi32 shell32 ole32 bcrypt dbghelp)
sb_zc_lib(zc_net  SRC ${zc_net_src}  DEPS zc_core winhttp ws2_32 bcrypt crypt32 advapi32)
sb_zc_lib(zc_test SRC ${SB_ZCOMMS_DIR}/src/test/test.cpp DEPS zc_core)
foreach(area core text fs os net)
    target_include_directories(zc_${area} PRIVATE ${SB_ZCOMMS_DIR}/src/${area})
endforeach()

# Core: everything but the exe's entry points, one directory per area (picked up by glob).
file(GLOB SB_CORE_SRC CONFIGURE_DEPENDS src/sb/*.cpp src/cc/*.cpp src/cache/*.cpp src/os/*.cpp src/serve/*.cpp
    src/build/*.cpp)
add_library(sb_core STATIC ${SB_CORE_SRC})
target_link_libraries(sb_core PUBLIC sb_flags zc_core zc_text zc_fs zc_os zc_net PRIVATE sb_warnings)

file(GLOB SB_CMD_SRC CONFIGURE_DEPENDS src/cmd/*.cpp)
add_executable(simpbuild ${SB_CMD_SRC})
target_link_libraries(simpbuild PRIVATE sb_core sb_flags sb_warnings)
target_link_options(simpbuild PRIVATE /MANIFEST:NO /GUARD:CF /CETCOMPAT /DYNAMICBASE /HIGHENTROPYVA /NXCOMPAT
    /DEPENDENTLOADFLAG:0x800 /Brepro)

file(GLOB SB_TEST_SRC CONFIGURE_DEPENDS tests/*.cpp)
add_executable(simpbuild-tests ${SB_TEST_SRC} ${SB_ZCOMMS_DIR}/src/test/test_main.cpp)
target_include_directories(simpbuild-tests PRIVATE tests)
target_link_libraries(simpbuild-tests PRIVATE sb_core zc_test sb_flags sb_warnings)
target_link_options(simpbuild-tests PRIVATE /GUARD:CF /CETCOMPAT /DYNAMICBASE /HIGHENTROPYVA /NXCOMPAT
    /DEPENDENTLOADFLAG:0x800 /Brepro)
add_dependencies(simpbuild-tests simpbuild)
target_compile_definitions(simpbuild-tests PRIVATE SB_EXE="$<TARGET_FILE:simpbuild>")
