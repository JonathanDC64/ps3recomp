# Builds the DLSS bridge the renderer loads for DLSS / DLAA (RSX_AA=5, rsxc_dlss.inc):
#   Windows  des_dlss_bridge.dll: the D3D12 half (bridge.c, des_dlss_bridge.h) and the Vulkan half (bridge_vk.c,
#            des_dlss_vk.h), with shims.c
#   Linux    des_dlss_bridge.so: the Vulkan half alone
# This source is ours (MIT); the bridge built from it also contains NVIDIA's NGX library under NVIDIA's licence,
# so it is built on the player's PC and never shipped. Written once, here: the CMake target (PS3RECOMP_DLSS_SDK)
# runs it, and a player's setup (tools/setup/des_setup/dlss.py) runs the same commands.
#
#   cmake -DSDK=<NGX SDK folder: include/ and lib/> -DVULKAN=<Vulkan-Headers' include folder> -DOUT=<output folder>
#         [-DLLVM_BIN=<folder with clang-cl and lld-link, or clang and ld.lld>] -P build_bridge.cmake
#
# NVIDIA's files are only read from SDK (the headers, and NGX's library: nvsdk_ngx_d.lib from
# lib/Windows_x86_64/x64, libnvsdk_ngx.a from lib/Linux_x86_64): nothing of theirs is copied into this tree or
# into OUT. The models (nvngx_dlss.dll / libnvidia-ngx-dlss.so.<version>) go beside the bridge: copied from the
# SDK on a dev PC, fetched on a player's. The Khronos Vulkan headers (VULKAN) are needed for NGX's Vulkan header.
#
# Windows: no Visual C++ or Windows SDK is needed, and no static C runtime is linked: clang-cl compiles (/X /Zl
# /GS-, no standard include folders), lld-link links with /nodefaultlib against the import libraries made here
# from defs/*.def, and shims.c stands in for what the static runtime would give the NGX library. The DLL imports
# the system's ucrtbase and the VC++ runtime DLLs (vcruntime140, msvcp140), so the Microsoft Visual C++ 2015-2022
# runtime (x64) must be installed.
#
# Linux: no compiler package or development files are needed either: clang compiles freestanding (no system
# include folders; inc/ has the one header NGX's want), and the link (clang driving ld.lld, -nostdlib) names the
# system's own libstdc++.so.6, libc.so.6 and ld-linux-x86-64.so.2 by their paths, the three NGX's library calls
# into, so the bridge needs them and nothing else. bridge_vk.c gives __dso_handle, which the C runtime's start
# files would. Only the bridge's calls are exported (--exclude-libs hides NGX's own).

if(NOT SDK OR NOT OUT OR NOT VULKAN)
    message(FATAL_ERROR "build_bridge.cmake: -DSDK=<folder>, -DVULKAN=<folder> and -DOUT=<folder> are needed")
endif()
set(HERE "${CMAKE_CURRENT_LIST_DIR}")
if(NOT EXISTS "${SDK}/include/nvsdk_ngx_vk.h")
    message(FATAL_ERROR "build_bridge.cmake: no NGX SDK in ${SDK}")
endif()
if(NOT EXISTS "${VULKAN}/vulkan/vulkan.h")
    message(FATAL_ERROR "build_bridge.cmake: no Vulkan headers in ${VULKAN}")
endif()

set(OBJ "${OUT}/obj")
file(MAKE_DIRECTORY "${OBJ}")
function(run)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "build_bridge.cmake: ${ARGV0} failed:\n${out}")
    endif()
endfunction()

if(CMAKE_HOST_WIN32)
    find_program(CLANG_CL clang-cl HINTS "${LLVM_BIN}" ENV LLVM_BIN "$ENV{ProgramFiles}/LLVM/bin")
    find_program(LLD_LINK lld-link HINTS "${LLVM_BIN}" ENV LLVM_BIN "$ENV{ProgramFiles}/LLVM/bin")
    if(NOT CLANG_CL OR NOT LLD_LINK)
        message(FATAL_ERROR "build_bridge.cmake: clang-cl and lld-link are not found (-DLLVM_BIN=<folder>)")
    endif()
    set(NGX_LIB "${SDK}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib")
    if(NOT EXISTS "${NGX_LIB}")
        message(FATAL_ERROR "build_bridge.cmake: no ${NGX_LIB}")
    endif()

    # the import libraries (the DLLs' names the NGX library and shims.c call)
    set(IMPLIBS "")
    foreach(d kernel32 user32 advapi32 msvcp140 ucrtbase vcruntime140)
        run("${LLD_LINK}" /lib /nologo "/def:${HERE}/defs/${d}.def" "/out:${OBJ}/${d}.lib" /machine:x64)
        list(APPEND IMPLIBS "${OBJ}/${d}.lib")
    endforeach()

    set(CF /nologo /c /O2 /GS- /X /Zl /std:c17 "/I${HERE}/inc" "/I${HERE}" "/I${SDK}/include" "/I${VULKAN}"
        -Wno-everything)
    foreach(name shims bridge bridge_vk)
        run("${CLANG_CL}" ${CF} "/Fo${OBJ}/${name}.obj" "${HERE}/${name}.c")
    endforeach()
    run("${LLD_LINK}" /nologo /dll "/out:${OUT}/des_dlss_bridge.dll" /entry:bridge_main /nodefaultlib /machine:x64
        /manifest:no /merge:.CRT=.rdata /opt:ref /opt:icf "${OBJ}/shims.obj" "${OBJ}/bridge.obj"
        "${OBJ}/bridge_vk.obj" "${NGX_LIB}" ${IMPLIBS})
    message(STATUS "des_dlss_bridge.dll built in ${OUT}")
else()
    find_program(CLANG clang HINTS "${LLVM_BIN}" ENV LLVM_BIN)
    if(NOT CLANG)
        message(FATAL_ERROR "build_bridge.cmake: clang is not found (-DLLVM_BIN=<folder>)")
    endif()
    set(NGX_LIB "${SDK}/lib/Linux_x86_64/libnvsdk_ngx.a")
    if(NOT EXISTS "${NGX_LIB}")
        message(FATAL_ERROR "build_bridge.cmake: no ${NGX_LIB}")
    endif()
    # the system's libraries by name (dlss.py's system_libraries looks in the same folders, in the same order)
    set(SYSLIBS "")
    foreach(lib libstdc++.so.6 libc.so.6 ld-linux-x86-64.so.2)
        unset(found)
        foreach(dir /lib/x86_64-linux-gnu /usr/lib/x86_64-linux-gnu /lib64 /usr/lib64 /usr/lib /lib)
            if(NOT found AND EXISTS "${dir}/${lib}")
                set(found "${dir}/${lib}")
            endif()
        endforeach()
        if(NOT found)
            message(FATAL_ERROR "build_bridge.cmake: ${lib} is not found")
        endif()
        list(APPEND SYSLIBS "${found}")
    endforeach()

    run("${CLANG}" -c -O2 -fPIC -fvisibility=hidden -ffreestanding -nostdlibinc -std=c17 -w "-I${HERE}/inc"
        "-I${HERE}" "-I${SDK}/include" "-I${VULKAN}" -o "${OBJ}/bridge_vk.o" "${HERE}/bridge_vk.c")
    run("${CLANG}" -shared -fuse-ld=lld -nostdlib -Wl,-soname,des_dlss_bridge.so -Wl,-z,defs -Wl,-z,now
        -Wl,--exclude-libs,ALL -Wl,--gc-sections -o "${OUT}/des_dlss_bridge.so" "${OBJ}/bridge_vk.o" "${NGX_LIB}"
        ${SYSLIBS})
    message(STATUS "des_dlss_bridge.so built in ${OUT}")
endif()
