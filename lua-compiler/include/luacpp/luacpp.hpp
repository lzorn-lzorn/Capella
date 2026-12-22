// =============================================================================
//  luacpp.hpp —— Lua 5.4.9 的 C++ 风格封装层（header-only）
//
//  设计目标（与 sandbox/main.cpp 的"裸 C API"形成对照）:
//    * State        : RAII 管理 lua_State 生命周期（构造开库、析构关闭、可移动）
//    * Error        : Lua 错误 -> C++ 异常。所有执行都走 lua_pcall，
//                     longjmp 不会越过 C++ 栈帧，RAII 对象析构安全
//    * set()        : 把 C++ 可调用对象（lambda/函数指针）注册为全局 Lua 函数，
//                     按 C++ 签名自动读参数、压返回值
//    * push()/check(): 常用类型的便捷入栈/出栈
//    * call()/callValue(): 从 C++ 调用 Lua 全局函数并取回结果
//
//  对象（userdata）注册不在此封装内，参见 sandbox/main.cpp 的 Vec3/Engine。
// =============================================================================

#pragma once

#include <lua.hpp>

#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace luacpp {

// ---------------------------------------------------------------------------
// 1. Error —— Lua 错误转成 C++ 异常
// ---------------------------------------------------------------------------
class Error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// 从栈顶取错误消息、弹出，然后抛 Error（用于 pcall 失败后的统一处理）
[[noreturn]] inline void throw_stack_error(lua_State* L, const char* what) {
    const char* msg = lua_tostring(L, -1);
    std::string text =
        std::string(what) + ": " + (msg != nullptr ? msg : "(无错误信息)");
    lua_pop(L, 1);
    throw Error(std::move(text));
}

// ---------------------------------------------------------------------------
// 2. push —— 把 C++ 值压入 Lua 栈
// ---------------------------------------------------------------------------
inline void push(lua_State* L, std::nullptr_t)       { lua_pushnil(L); }
inline void push(lua_State* L, bool b)               { lua_pushboolean(L, b); }
inline void push(lua_State* L, int i)                { lua_pushinteger(L, i); }
inline void push(lua_State* L, lua_Integer i)        { lua_pushinteger(L, i); }
inline void push(lua_State* L, double d)             { lua_pushnumber(L, d); }
inline void push(lua_State* L, unsigned long long v) { lua_pushinteger(L, static_cast<lua_Integer>(v)); }
inline void push(lua_State* L, const char* s)        { lua_pushstring(L, s); }
inline void push(lua_State* L, std::string_view s)   { lua_pushlstring(L, s.data(), s.size()); }
inline void push(lua_State* L, const std::string& s) { lua_pushlstring(L, s.data(), s.size()); }

// ---------------------------------------------------------------------------
// 3. check —— 从 Lua 栈取出 C++ 值（类型不符由 luaL_check* 抛 Lua 错误）
// ---------------------------------------------------------------------------
template <typename>
inline constexpr bool always_false = false;

template <typename T>
std::decay_t<T> check(lua_State* L, int idx) {
    using U = std::decay_t<T>;
    if constexpr (std::is_same_v<U, lua_Integer>) {
        return luaL_checkinteger(L, idx);
    } else if constexpr (std::is_same_v<U, int>) {
        return static_cast<int>(luaL_checkinteger(L, idx));
    } else if constexpr (std::is_same_v<U, double>) {
        return luaL_checknumber(L, idx);
    } else if constexpr (std::is_same_v<U, bool>) {
        return lua_toboolean(L, idx);
    } else if constexpr (std::is_same_v<U, std::string>) {
        std::size_t len = 0;
        const char* s = luaL_checklstring(L, idx, &len);
        return std::string(s, len);
    } else if constexpr (std::is_same_v<U, std::string_view>) {
        std::size_t len = 0;
        const char* s = luaL_checklstring(L, idx, &len);
        return std::string_view(s, len);
    } else {
        // 反射层扩展点: luacpp/reflection.hpp 为已注册的类类型提供定义
        return check_user<U>(L, idx);
    }
}

// 反射层扩展点声明（定义见 luacpp/reflection.hpp）:
// 把栈上"已注册类类型"的 userdata 拷贝为 C++ 值
template <typename U>
U check_user(lua_State* L, int idx);

// ---------------------------------------------------------------------------
// 4. 可调用对象的签名提取（供 State::set 自动读参/压返回值）
// ---------------------------------------------------------------------------
template <typename F>
struct FnTraits : FnTraits<decltype(&F::operator())> {};

template <typename R, typename... A>
struct FnTraits<R (A...)> {
    using ret  = R;
    using args = std::tuple<std::decay_t<A>...>;
};
template <typename R, typename... A>
struct FnTraits<R (*)(A...)> : FnTraits<R (A...)> {};
template <typename C, typename R, typename... A>
struct FnTraits<R (C::*)(A...) const> : FnTraits<R (A...)> {};
template <typename C, typename R, typename... A>
struct FnTraits<R (C::*)(A...)> : FnTraits<R (A...)> {};

// F 是否具有可提取的调用签名（泛型 lambda 等不可提取 -> false）
template <typename F>
concept HasFnTraits = requires { typename FnTraits<F>::ret; };

// 按声明签名调用: 从栈读参数 -> 调 f -> 压返回值（void 则只调用）
template <typename F, std::size_t... I>
int invoke_typed(lua_State* L, F& f, std::index_sequence<I...>) {
    using Args = typename FnTraits<F>::args;
    if constexpr (std::is_void_v<typename FnTraits<F>::ret>) {
        std::invoke(f, check<std::tuple_element_t<I, Args>>(
                           L, static_cast<int>(I) + 1)...);
        return 0;
    } else {
        push(L, std::invoke(f, check<std::tuple_element_t<I, Args>>(
                                   L, static_cast<int>(I) + 1)...));
        return 1;
    }
}
template <typename F>
int invoke_typed(lua_State* L, F& f) {
    return invoke_typed<F>(
        L, f, std::make_index_sequence<std::tuple_size_v<typename FnTraits<F>::args>>{});
}

// ---------------------------------------------------------------------------
// 5. 函数对象注册的内部实现 —— 函数对象存放在 userdata 里作为闭包 upvalue
//    （std::function 类型擦除 + __gc 自动析构）
// ---------------------------------------------------------------------------
inline constexpr char kFnMeta[] = "luacpp.function";

inline int fn_invoke(lua_State* L) {
    auto& fn = *static_cast<std::function<int(lua_State*)>*>(
        lua_touserdata(L, lua_upvalueindex(1)));
    return fn(L);
}
inline int fn_gc(lua_State* L) {
    std::destroy_at(
        static_cast<std::function<int(lua_State*)>*>(lua_touserdata(L, 1)));
    return 0;
}

// 把任意可调用对象包装成 std::function<int(lua_State*)>
// （State::set 与反射层的静态方法共用；签名规则同 State::set）
template <typename Fn>
std::function<int(lua_State*)> wrap_callable(Fn&& fn) {
    using F = std::decay_t<Fn>;
    if constexpr (std::is_invocable_r_v<int, F&, lua_State*>) {
        return std::forward<Fn>(fn);
    } else {
        static_assert(HasFnTraits<F>,
            "luacpp::wrap_callable 不支持的签名: 需为 int(lua_State*) 或 R(Args...)，"
            "参数类型需可被 luacpp::check 支持（bool/int/double/string 等），"
            "且不能是泛型 lambda");
        return [f = std::forward<Fn>(fn)](lua_State* L) mutable {
            try {
                if constexpr (HasFnTraits<F>) {
                    return invoke_typed<F>(L, f);
                } else {
                    return 0;  // static_assert 已给出诊断，此处仅为避免级联报错
                }
            } catch (const std::exception& e) {
                return luaL_error(L, "C++ 异常: %s", e.what());
            }
        };
    }
}

// 把包装好的 C++ 函数以 "userdata + 闭包 + __gc" 方式压栈
inline void push_function(lua_State* L, std::function<int(lua_State*)> fn) {
    auto* slot = static_cast<std::function<int(lua_State*)>*>(
        lua_newuserdatauv(L, sizeof(std::function<int(lua_State*)>), 0));
    std::construct_at(slot, std::move(fn));
    if (luaL_newmetatable(L, kFnMeta)) {  // 首次创建时才注册 __gc
        lua_pushcfunction(L, fn_gc);
        lua_setfield(L, -2, "__gc");
    }
    lua_setmetatable(L, -2);
    lua_pushcclosure(L, fn_invoke, 1);  // upvalue = 函数对象 userdata
}

// ---------------------------------------------------------------------------
// 6. State —— RAII 的 lua_State 包装
// ---------------------------------------------------------------------------
class State {
public:
    State()
        : L_(luaL_newstate()) {
        if (L_ == nullptr)
            throw Error("luacpp::State: 无法创建 lua_State");
        luaL_openlibs(L_);
    }
    ~State() {
        if (L_ != nullptr)
            lua_close(L_);
    }
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    State(State&& other) noexcept
        : L_(std::exchange(other.L_, nullptr)) {}
    State& operator=(State&& other) noexcept {
        if (this != &other) {
            if (L_ != nullptr)
                lua_close(L_);
            L_ = std::exchange(other.L_, nullptr);
        }
        return *this;
    }

    // 直接访问底层 C API（复杂操作仍可用原生 API）
    lua_State* handle() noexcept { return L_; }

    // ---- 执行 ----
    void runFile(std::string_view path) {
        if (luaL_loadfile(L_, path.data()) != LUA_OK)
            throw_stack_error(L_, "加载失败");
        pcall(0, 0);
    }
    void runString(std::string_view code,
                   std::string_view chunkname = "=(string)") {
        if (luaL_loadbuffer(L_, code.data(), code.size(), chunkname.data()) !=
            LUA_OK)
            throw_stack_error(L_, "编译失败");
        pcall(0, 0);
    }

    // 以 nargs 个栈顶参数执行一次 pcall；失败抛 Error
    void pcall(int nargs, int nresults) {
        if (lua_pcall(L_, nargs, nresults, 0) != LUA_OK)
            throw_stack_error(L_, "运行失败");
    }

    // ---- 调用 Lua 全局函数 ----
    // call: 只执行，忽略返回值（参数经 push 自动入栈）
    template <typename... Args>
    void call(std::string_view fn, Args&&... args) {
        lua_getglobal(L_, fn.data());
        check_global_is_function(fn);
        (push(L_, std::forward<Args>(args)), ...);
        pcall(static_cast<int>(sizeof...(Args)), 0);
    }
    // callValue: 执行并取回单个返回值
    template <typename T, typename... Args>
    T callValue(std::string_view fn, Args&&... args) {
        lua_getglobal(L_, fn.data());
        check_global_is_function(fn);
        (push(L_, std::forward<Args>(args)), ...);
        pcall(static_cast<int>(sizeof...(Args)), 1);
        T value = check<T>(L_, -1);
        lua_pop(L_, 1);
        return value;
    }

    // ---- 把 C++ 可调用对象注册为全局 Lua 函数 ----
    // 支持两种签名:
    //   * int(lua_State*)   原生风格: 自己读栈、压返回值并 return 个数
    //   * R(Args...)        泛型风格: 参数按声明签名自动从栈读取
    //                       (Args 需支持 luacpp::check: bool/int/double/string 等),
    //                       返回值 R 自动 push（R 为 void 则不返回）
    template <typename Fn>
    void set(std::string_view name, Fn&& fn) {
        push_function(L_, wrap_callable(std::forward<Fn>(fn)));
        lua_setglobal(L_, name.data());
    }

private:
    void check_global_is_function(std::string_view fn) const {
        if (!lua_isfunction(L_, -1)) {
            lua_pop(L_, 1);
            throw Error("luacpp: 全局 '" + std::string(fn) + "' 不是函数");
        }
    }

    lua_State* L_;
};

}  // namespace luacpp
