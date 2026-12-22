// =============================================================================
//  tests/wrapper_demo.cpp —— C++ 封装层（luacpp）自测
//  构建后运行: build\luacpp_demo.exe
// =============================================================================

#include <luacpp/luacpp.hpp>

#include <print>
#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

int main() {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif

    try {
        // 1) RAII: 构造即建 lua_State + 打开标准库；离开作用域自动 lua_close
        luacpp::State L;
        std::println("== luacpp 自测 | Lua {}.{}.{} | 宿主 C++23 ==",
                     LUA_VERSION_MAJOR, LUA_VERSION_MINOR, LUA_VERSION_RELEASE);

        // 2) 运行脚本（脚本里定义函数）
        L.runString(R"(
            print("  [Lua] 脚本已通过封装层执行")
            function square(x) return x * x end
            function concat(a, b) return a .. b end
        )");

        // 3) 把 C++ lambda 注册为 Lua 全局函数（三种签名）
        L.set("cpp_double", [](double x) { return x * 2.0; });   // R() 风格
        L.set("cpp_greet", [] { return "hello from C++23"; });   // R() 风格
        L.set("cpp_say", [](lua_State* L) {                      // 原生风格
            lua_pushstring(L, "raw style, full control");
            return 1;
        });

        // 4) C++ 调 Lua 函数并取回结果
        std::println("  [C++] square(7.0)      = {}", L.callValue<double>("square", 7.0));
        std::println("  [C++] concat('ab','c') = {}", L.callValue<std::string>("concat", "ab", "c"));

        // 5) Lua 反过来调 C++ 注册的函数
        L.runString(R"(
            print("  [Lua] cpp_double(21) =", cpp_double(21))
            print("  [Lua] cpp_greet()    =", cpp_greet())
            print("  [Lua] cpp_say()      =", cpp_say())
        )");

        // 6) Lua 错误 -> C++ 异常（longjmp 不跨 C++ 栈帧）
        try {
            L.runString("error('故意的错误')");
        } catch (const luacpp::Error& e) {
            std::println("  [C++] 捕获 Lua 错误: {}", e.what());
        }

        // 7) 可移动性: State 可以被移动（所有权转移）
        luacpp::State moved = std::move(L);
        moved.call("print", "  [Lua] State 移动后依然可用");

        std::println("== 封装层自测通过 ==");
        return 0;
    } catch (const std::exception& e) {
        std::println(stderr, "未捕获异常: {}", e.what());
        return 1;
    }
}
