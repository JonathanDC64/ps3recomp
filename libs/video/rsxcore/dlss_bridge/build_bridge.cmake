# Builds des_dlss_bridge.dll (bridge.c, shims.c): the DLL the renderer loads for
# RSX_AA=5 (DLAA, rsxc_dlss.inc). This source is ours (MIT); the DLL built from it
# also contains NVIDIA's NGX library under NVIDIA's licence, so it is built on the
# player's PC and never shipped. Written once, here: the CMake target
# (PS3RECOMP_DLSS_SDK) and a player's setup both run exactly this.
#
#   cmake -DSDK=<NGX SDK folder: include/ and lib/> -DOUT=<output folder>
#         [-DLLVM_BIN=<folder with clang-cl and lld-link>] -P build_bridge.cmake
#
# NVIDIA's files are only read from SDK (the headers, and nvsdk_ngx_d.lib from
# lib/Windows_x86_64/x64): nothing of theirs is copied into this tree or into
# OUT. OUT gets des_dlss_bridge.dll; nvngx_dlss.dll, the model, goes beside it
# (copied from the SDK on a dev PC, fetched on a player's).
#
# No Visual C++ or Windows SDK is needed to build, and no static C runtime is
# linked: clang-cl compiles (/X /Zl /GS-, no standard include folders), lld-link
# links with /nodefaultlib against the import libraries made here from defs/*.def,
# and shims.c stands in for what the static runtime would give the NGX library.
# The DLL imports the system's ucrtbase and the VC++ runtime DLLs (vcruntime140,
# msvcp140), so the Microsoft Visual C++ 2015-2022 runtime (x64) must be installed.

if(NOT SDK OR NOT OUT)
    message(FATAL_ERROR "build_bridge.cmake: -DSDK=<folder> and -DOUT=<folder> are needed")
endif()
set(HERE "${CMAKE_CURRENT_LIST_DIR}")
find_program(CLANG_CL clang-cl HINTS "${LLVM_BIN}" ENV LLVM_BIN "$ENV{ProgramFiles}/LLVM/bin")
find_program(LLD_LINK lld-link HINTS "${LLVM_BIN}" ENV LLVM_BIN "$ENV{ProgramFiles}/LLVM/bin")
if(NOT CLANG_CL OR NOT LLD_LINK)
    message(FATAL_ERROR "build_bridge.cmake: clang-cl and lld-link are not found (-DLLVM_BIN=<folder>)")
endif()
set(NGX_LIB "${SDK}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib")
if(NOT EXISTS "${NGX_LIB}" OR NOT EXISTS "${SDK}/include/nvsdk_ngx.h")
    message(FATAL_ERROR "build_bridge.cmake: no NGX SDK in ${SDK}")
endif()

set(OBJ "${OUT}/obj")
file(MAKE_DIRECTORY "${OBJ}")
function(run)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "build_bridge.cmake: ${ARGV0} failed:\n${out}")
    endif()
endfunction()

# the import libraries (the DLLs' names the NGX library and shims.c call)
set(IMPLIBS "")
foreach(d kernel32 user32 advapi32 msvcp140 ucrtbase vcruntime140)
    run("${LLD_LINK}" /lib /nologo "/def:${HERE}/defs/${d}.def" "/out:${OBJ}/${d}.lib" /machine:x64)
    list(APPEND IMPLIBS "${OBJ}/${d}.lib")
endforeach()

set(CF /nologo /c /O2 /GS- /X /Zl /std:c17 "/I${HERE}/inc" "/I${HERE}" "/I${SDK}/include" -Wno-everything)
run("${CLANG_CL}" ${CF} "/Fo${OBJ}/shims.obj" "${HERE}/shims.c")
run("${CLANG_CL}" ${CF} "/Fo${OBJ}/bridge.obj" "${HERE}/bridge.c")
run("${LLD_LINK}" /nologo /dll "/out:${OUT}/des_dlss_bridge.dll" /entry:bridge_main /nodefaultlib /machine:x64
    /manifest:no /merge:.CRT=.rdata /opt:ref /opt:icf "${OBJ}/shims.obj" "${OBJ}/bridge.obj" "${NGX_LIB}" ${IMPLIBS})
message(STATUS "des_dlss_bridge.dll built in ${OUT}")
