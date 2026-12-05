# simpbuild integration for clang-cl + lld projects (CMake >= 3.29, Ninja).
#
#     project(myproj LANGUAGES C CXX)
#     include(path/to/simpbuild.cmake)        # after project(), before the first target
#
# With simpbuild.exe on PATH (or SIMPBUILD_EXE set) and the option SIMPBUILD on (default), every compile goes through
# `simpbuild cc` (cache shared by every worktree + machine-wide job limit) and every link through `simpbuild run`
# (job limit). Turn it off with -DSIMPBUILD=OFF, or per build with the environment variable SIMPBUILD_DISABLE=1.
include_guard(GLOBAL)

option(SIMPBUILD "Compile through simpbuild (compiler cache + machine-wide job limit)" ON)

if(NOT SIMPBUILD)
    message(STATUS "simpbuild: off (SIMPBUILD=OFF)")
    return()
endif()

find_program(SIMPBUILD_EXE simpbuild DOC "simpbuild.exe (compiler cache + job limit)")
if(NOT SIMPBUILD_EXE)
    message(STATUS "simpbuild: not found on PATH, building without it (set SIMPBUILD_EXE to use it)")
    return()
endif()

# `simpbuild cc` understands clang-cl command lines only (it adds /clang: flags to the compile).
foreach(_sb_lang C CXX)
    if(CMAKE_${_sb_lang}_COMPILER_LOADED AND NOT (CMAKE_${_sb_lang}_COMPILER_ID STREQUAL "Clang" AND
                                                 CMAKE_${_sb_lang}_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC"))
        message(STATUS "simpbuild: the ${_sb_lang} compiler is not clang-cl, building without simpbuild")
        return()
    endif()
endforeach()

# The worktree root. Cached objects name their sources relative to it (DESIGN.md §3), so links must say where it is.
file(TO_NATIVE_PATH "${CMAKE_SOURCE_DIR}" _sb_root)

set(_sb_launcher "${SIMPBUILD_EXE};cc;--root=${_sb_root}")
foreach(_sb_lang C CXX)
    if(CMAKE_${_sb_lang}_COMPILER_LAUNCHER AND NOT CMAKE_${_sb_lang}_COMPILER_LAUNCHER MATCHES "simpbuild")
        message(WARNING "simpbuild: CMAKE_${_sb_lang}_COMPILER_LAUNCHER is already "
                        "'${CMAKE_${_sb_lang}_COMPILER_LAUNCHER}'; leaving it")
    else()
        set(CMAKE_${_sb_lang}_COMPILER_LAUNCHER "${_sb_launcher}")
    endif()
endforeach()

# Links: lld-link resolves the root-relative source names in the PDB against /PDBSOURCEPATH. Exe / DLL links only
# (add_link_options never reaches static libraries).
set(_sb_note "")
if(CMAKE_LINKER_TYPE STREQUAL "LLD" OR CMAKE_CXX_COMPILER_LINKER_ID STREQUAL "LLD" OR
   CMAKE_C_COMPILER_LINKER_ID STREQUAL "LLD" OR CMAKE_LINKER MATCHES "lld-link")
    add_link_options("$<$<LINK_LANGUAGE:C,CXX>:/PDBSOURCEPATH:${_sb_root}>")
    set(_sb_note ", /PDBSOURCEPATH added to links")
else()
    message(WARNING "simpbuild: the linker is not lld-link; PDBs will name sources relative to the root "
                    "(add /PDBSOURCEPATH:<root> yourself if your linker supports it)")
endif()

# Links and archives run under one job slot too.
set_property(GLOBAL PROPERTY RULE_LAUNCH_LINK "\"${SIMPBUILD_EXE}\" run --")

message(STATUS "simpbuild: compiles via ${SIMPBUILD_EXE} cc (root ${_sb_root}), links via simpbuild run${_sb_note}")
