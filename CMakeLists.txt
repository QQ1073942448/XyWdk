# =============================================================================
# XyWdk v2.3.0 — XyOS Ring-0 驱动开发套件 (纯源码一体化构建)
# 包含:
#   1. XyWdk::Core        — 由 Xyddk.def 自动生成的内核导入库 (libXyOSCore.a / XyOSCore.lib)
#   2. XyWdk::Wdk         — XyWdk 核心封装静态库 (xyddk.cpp)
#   3. XyWdk::CRT         — XyOS 裸机 C 运行时 (printf.c + CRT.cpp + Asm.nasm / Asm.asm)
#   4. XyWdk::CppRuntime  — XyOS 裸机 C++ 运行时 bstd (Boot_Memory.cpp + Stl_Seh.nasm / Stl_Seh.asm)
#   5. XyWdk::Driver      — 第三方驱动一键链接接口目标 (自动附带上述 4 个库 + 裸机编译/链接参数)
#
# 主力工具链: MinGW-w64 GCC/G++ + dlltool + NASM (完美契合 XyOsStudio IDE & GitHub 拉取)
# 同时兼容:   MSVC x64 (lib.exe + ml64.exe)
# =============================================================================
cmake_minimum_required(VERSION 3.18)

project(XyWdk
    VERSION 2.3.0
    DESCRIPTION "XyOS Bare-Metal Microkernel Ring-0 WDK + C/C++ Runtime"
    LANGUAGES C CXX
)

option(XYWDK_BUILD_CRT         "Build XyOS bare-metal C runtime (XyCRT)" ON)
option(XYWDK_BUILD_CPPRUNTIME  "Build XyOS bare-metal C++ runtime (bstd)" ON)
option(XYWDK_BUILD_EXAMPLES    "Build example Ring-0 driver (examples/hello_driver)" OFF)
option(XYWDK_COPY_TO_LIB_DIR   "Copy built static/import libs into <source>/lib" OFF)

set(XYWDK_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/include")
set(XYWDK_BSTD_DIR    "${CMAKE_CURRENT_SOURCE_DIR}/include/bstd")
set(XYWDK_GEN_DIR     "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${XYWDK_GEN_DIR}")

# -----------------------------------------------------------------------------
# 0. 工具链与汇编器探测 (GCC 走 NASM win64; MSVC 走 MASM)
# -----------------------------------------------------------------------------
if(MSVC)
    enable_language(ASM_MASM)
    find_program(XYWDK_LIB_TOOL NAMES lib.exe lib REQUIRED)
else()
    find_program(XYWDK_NASM NAMES nasm nasm.exe REQUIRED)
    find_program(XYWDK_DLLTOOL
        NAMES x86_64-w64-mingw32-dlltool dlltool x86_64-w64-mingw32-dlltool.exe dlltool.exe
        HINTS "${CMAKE_C_COMPILER_DIR}"
        REQUIRED
    )
    message(STATUS "[XyWdk] GCC 模式就绪 | NASM=${XYWDK_NASM} | dlltool=${XYWDK_DLLTOOL}")
endif()

# 辅助函数: 用 NASM 将 .nasm 汇编为 Windows x64 COFF (.obj)
function(xywdk_add_nasm_object OUT_OBJ_VAR NASM_SRC)
    get_filename_component(_base "${NASM_SRC}" NAME_WE)
    set(_obj "${XYWDK_GEN_DIR}/${_base}_nasm.obj")
    add_custom_command(
        OUTPUT "${_obj}"
        COMMAND "${XYWDK_NASM}" -f win64 -o "${_obj}" "${NASM_SRC}"
        DEPENDS "${NASM_SRC}"
        COMMENT "[XyWdk/NASM] 汇编 ${_base}.nasm -> win64 COFF"
        VERBATIM
    )
    set(${OUT_OBJ_VAR} "${_obj}" PARENT_SCOPE)
endfunction()

# 统一裸机编译选项
if(MSVC)
    set(XYWDK_BARE_C_FLAGS   /O2 /Oi- /GS- /sdl- /utf-8)
    set(XYWDK_BARE_CXX_FLAGS /O2 /Oi- /GS- /sdl- /utf-8 /EHs-c- /GR- /Zc:threadSafeInit-)
else()
    set(XYWDK_BARE_C_FLAGS
        -O2
        -ffreestanding
        -fno-builtin
        -fno-stack-protector
        -mno-stack-arg-probe
        -fno-asynchronous-unwind-tables
    )
    set(XYWDK_BARE_CXX_FLAGS
        ${XYWDK_BARE_C_FLAGS}
        -fno-exceptions
        -fno-rtti
        -fno-threadsafe-statics
    )
endif()

# -----------------------------------------------------------------------------
# 1. 从 Xyddk.def 生成内核符号导入库 XyWdk::Core (libXyOSCore.a / XyOSCore.lib)
# -----------------------------------------------------------------------------
set(XYWDK_CORE_DEF "${CMAKE_CURRENT_SOURCE_DIR}/Xyddk.def")

if(MSVC)
    set(XYOS_CORE_IMPLIB "${XYWDK_GEN_DIR}/XyOSCore.lib")
    add_custom_command(
        OUTPUT "${XYOS_CORE_IMPLIB}"
        COMMAND "${XYWDK_LIB_TOOL}" /NOLOGO /MACHINE:X64 "/DEF:${XYWDK_CORE_DEF}" "/OUT:${XYOS_CORE_IMPLIB}"
        DEPENDS "${XYWDK_CORE_DEF}"
        COMMENT "[XyWdk] 使用 MSVC lib.exe 生成 XyOSCore.lib"
        VERBATIM
    )
else()
    # 纯 CMake 脚本清洗 Xyddk.def 的 UTF-8 BOM 与中文注释，避免 dlltool 报错
    set(XYWDK_SANITIZE_SCRIPT "${XYWDK_GEN_DIR}/sanitize_def.cmake")
    file(WRITE "${XYWDK_SANITIZE_SCRIPT}" [=[
file(READ "${INPUT_DEF}" RAW_TEXT)
string(REGEX REPLACE "^\xEF\xBB\xBF" "" RAW_TEXT "${RAW_TEXT}")
string(REPLACE "\r\n" "\n" RAW_TEXT "${RAW_TEXT}")
string(REPLACE "\r" "\n" RAW_TEXT "${RAW_TEXT}")
string(REPLACE "\n" ";" LINES "${RAW_TEXT}")
set(OUT_LINES "")
foreach(LINE IN LISTS LINES)
    string(REGEX REPLACE ";.*$" "" CLEAN "${LINE}")
    string(STRIP "${CLEAN}" CLEAN)
    if(NOT CLEAN STREQUAL "")
        if(CLEAN MATCHES "^[A-Za-z0-9_\\.@= \t\"-]+$")
            list(APPEND OUT_LINES "${CLEAN}")
        endif()
    endif()
endforeach()
string(JOIN "\n" FINAL_TEXT ${OUT_LINES})
file(WRITE "${OUTPUT_DEF}" "${FINAL_TEXT}\n")
]=])

    set(XYWDK_ASCII_DEF "${XYWDK_GEN_DIR}/Xyddk_ascii.def")
    set(XYOS_CORE_IMPLIB "${XYWDK_GEN_DIR}/libXyOSCore.a")

    add_custom_command(
        OUTPUT "${XYWDK_ASCII_DEF}"
        COMMAND "${CMAKE_COMMAND}"
            "-DINPUT_DEF=${XYWDK_CORE_DEF}"
            "-DOUTPUT_DEF=${XYWDK_ASCII_DEF}"
            -P "${XYWDK_SANITIZE_SCRIPT}"
        DEPENDS "${XYWDK_CORE_DEF}" "${XYWDK_SANITIZE_SCRIPT}"
        COMMENT "[XyWdk] 清洗 Xyddk.def -> Xyddk_ascii.def"
        VERBATIM
    )
    add_custom_command(
        OUTPUT "${XYOS_CORE_IMPLIB}"
        COMMAND "${XYWDK_DLLTOOL}" -m i386:x86-64 -d "${XYWDK_ASCII_DEF}" -l "${XYOS_CORE_IMPLIB}"
        DEPENDS "${XYWDK_ASCII_DEF}"
        COMMENT "[XyWdk] 使用 dlltool 生成内核导入库 libXyOSCore.a"
        VERBATIM
    )
endif()

add_custom_target(XyOSCore_Gen DEPENDS "${XYOS_CORE_IMPLIB}")
add_library(XyOSCore STATIC IMPORTED GLOBAL)
set_target_properties(XyOSCore PROPERTIES IMPORTED_LOCATION "${XYOS_CORE_IMPLIB}")
add_dependencies(XyOSCore XyOSCore_Gen)
add_library(XyWdk::Core ALIAS XyOSCore)

# -----------------------------------------------------------------------------
# 2. 编译 XyWdk 核心封装静态库 (xyddk.cpp -> libXyWdk.a / XyWdk.lib)
# -----------------------------------------------------------------------------
add_library(XyWdk STATIC "${CMAKE_CURRENT_SOURCE_DIR}/xyddk.cpp")
add_library(XyWdk::Wdk ALIAS XyWdk)
add_dependencies(XyWdk XyOSCore_Gen)

target_include_directories(XyWdk PUBLIC
    "${XYWDK_INCLUDE_DIR}"
    "${XYWDK_BSTD_DIR}"
)
target_compile_definitions(XyWdk PUBLIC XYOS_WDK_SDK=1)
target_compile_features(XyWdk PUBLIC cxx_std_17)
target_compile_options(XyWdk PRIVATE ${XYWDK_BARE_CXX_FLAGS})

# -----------------------------------------------------------------------------
# 3. 编译 XyCRT 裸机 C 运行时 (printf.c + CRT.cpp + Asm.nasm)
# -----------------------------------------------------------------------------
if(XYWDK_BUILD_CRT)
    set(XYCRT_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/c/printf.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/c/CRT.cpp"
    )
    if(MSVC)
        list(APPEND XYCRT_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/runtime/c/Asm.asm")
        set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/runtime/c/Asm.asm" PROPERTIES LANGUAGE ASM_MASM)
    else()
        xywdk_add_nasm_object(XYCRT_ASM_OBJ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/c/Asm.nasm")
        list(APPEND XYCRT_SOURCES "${XYCRT_ASM_OBJ}")
    endif()

    add_library(XyCRT STATIC ${XYCRT_SOURCES})
    add_library(XyWdk::CRT ALIAS XyCRT)
    target_include_directories(XyCRT PUBLIC "${XYWDK_INCLUDE_DIR}")
    target_compile_features(XyCRT PUBLIC c_std_11 cxx_std_17)
    target_compile_options(XyCRT PRIVATE
        "$<$<COMPILE_LANGUAGE:C>:${XYWDK_BARE_C_FLAGS}>"
        "$<$<COMPILE_LANGUAGE:CXX>:${XYWDK_BARE_CXX_FLAGS}>"
    )
endif()

# -----------------------------------------------------------------------------
# 4. 编译 XyCppRuntime 裸机 C++ 运行时 (Boot_Memory.cpp + Stl_Seh.nasm)
#    说明: Boot_Memory.cpp 调用 XyAllocatePool / XyFreePool / XyAllocateAlignedPool，
#          通过 XyWdk 自动路由到 XyOSCore.exe IAT，无需修改内核总线！
# -----------------------------------------------------------------------------
if(XYWDK_BUILD_CPPRUNTIME)
    set(XYCPP_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/cpp/Boot_Memory.cpp"
    )
    if(MSVC)
        list(APPEND XYCPP_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/runtime/cpp/Stl_Seh.asm")
        set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/runtime/cpp/Stl_Seh.asm" PROPERTIES LANGUAGE ASM_MASM)
    else()
        xywdk_add_nasm_object(XYCPP_SEH_OBJ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/cpp/Stl_Seh.nasm")
        list(APPEND XYCPP_SOURCES "${XYCPP_SEH_OBJ}")
    endif()

    add_library(XyCppRuntime STATIC ${XYCPP_SOURCES})
    add_library(XyWdk::CppRuntime ALIAS XyCppRuntime)
    target_include_directories(XyCppRuntime PUBLIC
        "${XYWDK_INCLUDE_DIR}"
        "${XYWDK_BSTD_DIR}"
    )
    target_compile_definitions(XyCppRuntime PUBLIC XYOS_WDK_SDK=1)
    target_compile_features(XyCppRuntime PUBLIC cxx_std_17)
    target_compile_options(XyCppRuntime PRIVATE ${XYWDK_BARE_CXX_FLAGS})
    target_link_libraries(XyCppRuntime PUBLIC XyWdk)
    if(XYWDK_BUILD_CRT)
        target_link_libraries(XyCppRuntime PUBLIC XyCRT)
    endif()
endif()

# 可选: 同步产物到 lib/ 目录以兼容旧版预编译路径
if(XYWDK_COPY_TO_LIB_DIR)
    add_custom_target(XyWdk_SyncLib ALL
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_SOURCE_DIR}/lib"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:XyWdk>" "${CMAKE_CURRENT_SOURCE_DIR}/lib/XyWdk.lib"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${XYOS_CORE_IMPLIB}" "${CMAKE_CURRENT_SOURCE_DIR}/lib/XyOSCore.lib"
        DEPENDS XyWdk XyOSCore_Gen
        COMMENT "[XyWdk] 同步静态库产物到 lib/"
    )
endif()

# -----------------------------------------------------------------------------
# 5. XyWdk::Driver 一体化接口目标（供第三方驱动一键 target_link_libraries）
# -----------------------------------------------------------------------------
add_library(XyWdkDriver INTERFACE)
add_library(XyWdk::Driver ALIAS XyWdkDriver)

target_include_directories(XyWdkDriver INTERFACE
    "${XYWDK_INCLUDE_DIR}"
    "${XYWDK_BSTD_DIR}"
)
target_compile_definitions(XyWdkDriver INTERFACE XYOS_WDK_SDK=1)

set(_XYWDK_LINK_GROUP XyWdk XyOSCore)
if(XYWDK_BUILD_CPPRUNTIME)
    list(PREPEND _XYWDK_LINK_GROUP XyCppRuntime)
endif()
if(XYWDK_BUILD_CRT)
    list(APPEND _XYWDK_LINK_GROUP XyCRT)
endif()

if(MSVC)
    target_compile_options(XyWdkDriver INTERFACE
        "$<$<COMPILE_LANGUAGE:C>:/Oi-;/GS-;/sdl-;/utf-8>"
        "$<$<COMPILE_LANGUAGE:CXX>:/Oi-;/GS-;/sdl-;/utf-8;/EHs-c-;/GR-;/Zc:threadSafeInit->"
    )
    target_link_options(XyWdkDriver INTERFACE
        /NODEFAULTLIB /DLL /NOENTRY /DYNAMICBASE /INCLUDE:GsXyDriverEntry
    )
    target_link_libraries(XyWdkDriver INTERFACE ${_XYWDK_LINK_GROUP})
else()
    target_compile_options(XyWdkDriver INTERFACE
        "$<$<COMPILE_LANGUAGE:C>:-ffreestanding;-fno-builtin;-fno-stack-protector;-mno-stack-arg-probe;-fno-asynchronous-unwind-tables>"
        "$<$<COMPILE_LANGUAGE:CXX>:-ffreestanding;-fno-builtin;-fno-stack-protector;-mno-stack-arg-probe;-fno-asynchronous-unwind-tables;-fno-exceptions;-fno-rtti;-fno-threadsafe-statics>"
    )
    target_link_options(XyWdkDriver INTERFACE
        -nostdlib
        -shared
        -Wl,--entry=0
        -Wl,--dynamicbase
        -Wl,-u,GsXyDriverEntry
    )
    # --start-group / --end-group 彻底消除 CppRuntime -> Wdk -> Core / CRT 之间的循环依赖
    target_link_libraries(XyWdkDriver INTERFACE
        -Wl,--start-group
        ${_XYWDK_LINK_GROUP}
        -Wl,--end-group
    )
endif()

# -----------------------------------------------------------------------------
# 6. 便捷宏: 3 行定义一个 XyOS Ring-0 驱动目标（自动支持 .cpp / .c / .nasm）
#    示例:
#      add_subdirectory(XyWdk)
#      xyos_add_driver(my_driver SOURCES src/Driver.cpp asm/hook.nasm)
# -----------------------------------------------------------------------------
function(xyos_add_driver TARGET_NAME)
    cmake_parse_arguments(ARG "" "SUFFIX" "SOURCES;INCLUDES;DEFINES" ${ARGN})
    if(NOT ARG_SOURCES)
        message(FATAL_ERROR "[xyos_add_driver] 必须通过 SOURCES 提供至少一个源文件。")
    endif()
    if(NOT ARG_SUFFIX)
        set(ARG_SUFFIX ".sys")
    endif()

    set(_RESOLVED_SRCS "")
    foreach(_src IN LISTS ARG_SOURCES)
        get_filename_component(_ext "${_src}" EXT)
        if(_ext STREQUAL ".nasm" AND NOT MSVC)
            get_filename_component(_abs "${_src}" ABSOLUTE)
            xywdk_add_nasm_object(_nasm_obj "${_abs}")
            list(APPEND _RESOLVED_SRCS "${_nasm_obj}")
        else()
            list(APPEND _RESOLVED_SRCS "${_src}")
        endif()
    endforeach()

    add_library(${TARGET_NAME} SHARED ${_RESOLVED_SRCS})
    target_link_libraries(${TARGET_NAME} PRIVATE XyWdk::Driver)
    if(ARG_INCLUDES)
        target_include_directories(${TARGET_NAME} PRIVATE ${ARG_INCLUDES})
    endif()
    if(ARG_DEFINES)
        target_compile_definitions(${TARGET_NAME} PRIVATE ${ARG_DEFINES})
    endif()
    set_target_properties(${TARGET_NAME} PROPERTIES
        PREFIX ""
        SUFFIX "${ARG_SUFFIX}"
    )
endfunction()

if(XYWDK_BUILD_EXAMPLES)
    add_subdirectory(examples/hello_driver)
endif()
