# =============================================================================
#  Capella — Lua 5.4.9 解释器沙箱（C++23 宿主）
#
#  构建:
#    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
#    cmake --build build
#  (MSVC 环境需先运行 vcvarsall.bat x64，或改用 "Visual Studio 17 2022" 生成器)
#
#  运行:
#    build\sandbox.exe                  # 交互式 REPL
#    build\sandbox.exe sandbox\demo.lua # 运行脚本
#    build\sandbox.exe -e "print(1+1)"  # 执行一段代码
# =============================================================================

cmake_minimum_required(VERSION 3.24)

project(CapellaSandbox
    VERSION     0.1.0
    DESCRIPTION "Lua 5.4.9 interpreter sandbox with C++23 host API bindings"
    LANGUAGES   C CXX
)

# ---- 全局标准设置 ----------------------------------------------------------
# 宿主程序使用 C++23；Lua 核心是 C99（见 lua/CMakeLists.txt）
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 生成 compile_commands.json，方便 CLion / clangd
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ---- Lua 5.4.9 静态库（源码: lua-compiler/ 官方仓库 clone）---------------------
add_subdirectory(lua-compiler)

# ---- WAMR（wasm-micro-runtime）解释器核心静态库 -------------------------------
# 嵌入模式（官方 runtime_lib.cmake 路径）: 只开经典解释器 + 内建 libc，
# 不开 AOT/JIT/WASI（脚本沙箱不需要系统调用面）。
set(WAMR_ROOT_DIR ${CMAKE_SOURCE_DIR}/wasm/wasm-micro-runtime)
set(WAMR_BUILD_INTERP 1)          # 解释器核心（默认关闭，必须显式开启）
set(WAMR_BUILD_FAST_INTERP 1)      # 快速解释器: native 调用走寄存器实参约定
set(WAMR_BUILD_AOT 0)
set(WAMR_BUILD_JIT 0)
set(WAMR_BUILD_FAST_JIT 0)
set(WAMR_BUILD_LIBC_BUILTIN 1)    # wasm 侧内建 libc（Zig freestanding 不用，但保留）
set(WAMR_BUILD_LIBC_WASI 0)
set(WAMR_BUILD_REF_TYPES 1)      # Zig 0.17 输出带 element/table 段（Wasm 2.0）
set(WAMR_BUILD_PLATFORM windows)
list(APPEND CMAKE_MODULE_PATH ${WAMR_ROOT_DIR}/build-scripts)
include(${WAMR_ROOT_DIR}/build-scripts/runtime_lib.cmake)
add_library(capella_wamr STATIC ${WAMR_RUNTIME_LIB_SOURCE})
target_include_directories(capella_wamr PUBLIC ${WAMR_ROOT_DIR}/core/iwasm/include)
add_library(capella::wamr ALIAS capella_wamr)
if(MSVC)
    target_compile_definitions(capella_wamr PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()

# ---- sandbox 可执行文件（完整宿主程序，入口 sandbox/main.cpp）----------------
add_executable(sandbox sandbox/Main.cpp)
# luacpp: header-only 封装层（LuaVM/桥接层使用其 push/check/wrap_callable）
target_link_libraries(sandbox PRIVATE capella::lua capella::luacpp capella::wamr)
# <infra/...> 以仓库根为 include 根; <LuaVM.hpp> 在 lua-compiler/ 根目录
target_include_directories(sandbox PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/lua-compiler
)

if(MSVC)
    # 注: 本工具链 (cl 19.5x) 没有独立的 /std:c++23 开关，C++23 通过 /std:c++latest 提供
    # （CMake 的 cxx_std_23 会自动映射为 -std:c++latest），此处显式声明以保证意图清晰
    # /Zc:preprocessor: infra::reflect 的注册宏(PP_MAP/__VA_OPT__)依赖一致预处理器
    target_compile_options(sandbox PRIVATE /W4 /EHsc /utf-8 /std:c++latest /Zc:preprocessor)
    target_compile_definitions(sandbox PRIVATE
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
else()
    target_compile_options(sandbox PRIVATE -Wall -Wextra -Wpedantic -std=c++23)
endif()
