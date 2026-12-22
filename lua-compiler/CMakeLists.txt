# =============================================================================
#  lua-compiler/ —— Lua 5.4.9 构建集成 + C++ 风格封装
#
#  目录:
#    lua/            官方 C 源码（github.com/lua/lua clone 的全部 *.c/*.h）
#    include/luacpp/ C++ 封装层（header-only，RAII + 异常 + 泛型注册）
#    tests/          封装层自测
#
#  目标:
#    lua         Lua C 静态库（别名 capella::lua）
#    luacpp      C++ 封装接口库（别名 capella::luacpp）
#    luacpp_demo 封装层自测可执行文件
#
#  排除构建: lua/lua.c（独立解释器, 含 main）、lua/ltests.c（内部测试）、
#            lua/onelua.c（融合构建）；上游 makefile 不使用（本工程用 CMake）。
# =============================================================================

set(LUA_CORE_SOURCES
    lua/lapi.c
    lua/lauxlib.c
    lua/lbaselib.c
    lua/lcode.c
    lua/lcorolib.c
    lua/lctype.c
    lua/ldblib.c
    lua/ldebug.c
    lua/ldo.c
    lua/ldump.c
    lua/lfunc.c
    lua/lgc.c
    lua/linit.c
    lua/liolib.c
    lua/llex.c
    lua/lmathlib.c
    lua/lmem.c
    lua/loadlib.c
    lua/lobject.c
    lua/lopcodes.c
    lua/loslib.c
    lua/lparser.c
    lua/lstate.c
    lua/lstring.c
    lua/lstrlib.c
    lua/ltable.c
    lua/ltablib.c
    lua/ltm.c
    lua/lundump.c
    lua/lutf8lib.c
    lua/lvm.c
    lua/lzio.c
)

# ---- 1) Lua C 静态库 ----
add_library(lua STATIC ${LUA_CORE_SOURCES})
add_library(capella::lua ALIAS lua)

# 头文件（lua.h / lauxlib.h / lualib.h / lua.hpp）在 lua/ 目录
target_include_directories(lua PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/lua)

set_target_properties(lua PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)

if(MSVC)
    target_compile_options(lua PRIVATE /W3)
    target_compile_definitions(lua PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# ---- 2) C++ 风格封装层（header-only）----
add_library(luacpp INTERFACE)
add_library(capella::luacpp ALIAS luacpp)
target_include_directories(luacpp INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(luacpp INTERFACE capella::lua)

# ---- 3) 封装层自测 ----
add_executable(luacpp_demo tests/wrapper_demo.cpp)
target_link_libraries(luacpp_demo PRIVATE capella::luacpp)
set_target_properties(luacpp_demo PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
if(MSVC)
    target_compile_options(luacpp_demo PRIVATE /W4 /EHsc /utf-8)
endif()
