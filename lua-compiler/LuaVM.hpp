#pragma once
// =============================================================================
//  LuaVM.hpp —— 基于 infra::reflect 注入流程的完整 LuaVM 封装
//  （lua-compiler 封装层: Lua 5.4.9 + luacpp 泛型件 + 反射桥接）
//
//  LuaVM 把一个 Lua 虚拟机所需的一切收拢成单一 RAII 类型:
//
//   生命周期 : 构造 luaL_newstate + openlibs, 析构 lua_close, 可移动
//   反射管线 : bootReflection() = registerBuiltins → bootstrap(三阶段
//              注册/校验/拓扑/发布) → bake(元表/字段/属性/方法组/构造器/
//              枚举) → installModule(自由函数模块)
//   注入     : pushGlobalRef(引用+保活锚) / pushGlobalValue(拷贝) /
//              pushGlobalShared(shared_ptr 锚) / setGlobalFunction(泛型)
//   执行     : runString / runFile / runScript(arg 表) / call / callValue /
//              runCallScript(--call 模式) / runRepl(多行续行 + BOM 兼容)
//   错误     : 所有 Lua 错误 → LuaVM::Error 异常; 执行全走 lua_pcall,
//              longjmp 不跨 C++ 栈帧; 反射调用的 C++ 异常在桥层已转
//              luaL_error
// =============================================================================

#include <lua.hpp>
#include <luacpp/luacpp.hpp>
#include <luacpp/reflect_lua.hpp>

#include <charconv>
#include <cstdio>
#include <iostream>
#include <memory>
#include <print>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace capella {

class LuaVM {
public:
    class Error : public std::runtime_error {
    public:
        using std::runtime_error::runtime_error;
    };

    LuaVM()
        : L(luaL_newstate()) {
        if (L == nullptr)
            throw Error("LuaVM: 无法创建 lua_State");
        luaL_openlibs(L);
    }
    ~LuaVM() {
        if (L != nullptr) {
            lua_close(L);
            L = nullptr;
        }
    }
    LuaVM(const LuaVM&) = delete;
    LuaVM& operator=(const LuaVM&) = delete;
    LuaVM(LuaVM&& Other) noexcept
        : L(std::exchange(Other.L, nullptr)), Bridge(std::move(Other.Bridge)) {}
    LuaVM& operator=(LuaVM&& Other) noexcept {
        if (this != &Other) {
            if (L != nullptr)
                lua_close(L);
            L = std::exchange(Other.L, nullptr);
            Bridge = std::move(Other.Bridge);
        }
        return *this;
    }

    // 原生 C API 逃生舱（手工绑定等仍可直用 lua_State）
    lua_State* handle() noexcept { return L; }
    const LuaReflectBridge& bridge() const noexcept { return Bridge; }

    // ================= 反射管线 =================
    void bootReflection() {
        LuaReflectBridge::registerBuiltins();
        const infra::ResolveReport Report = infra::TypeRegistry::instance().bootstrap();
        for (const infra::TypeMeta* Meta : Report.Published) {
            for (const std::string& Err : Meta->ValidationErrors) {
                std::println(stderr, "reflect 校验: [{}] {}", Meta->Id.QualifiedName, Err);
            }
        }
        if (!Report.Published.empty()) {
            std::println("reflect: 发布 {} 个类型 (epoch {})", Report.Published.size(), Report.Epoch);
        }

        Bridge.bake(L);
    }
    void installModule(std::string_view Name) {
        if (const auto* Mod = infra::TypeRegistry::instance().findModule(Name))
            Bridge.installModule(L, *Mod);
        else
            throw Error("LuaVM: 模块未注册: " + std::string(Name));
    }

    // ================= 注入 =================
    // 引用注入: 宿主拥有对象, Lua 持借用视图; keepalive 为保活锚
    template <typename T>
    void pushGlobalRef(std::string_view Name, T* Obj,
                       infra::Anchor KeepAlive = {}) {
        const infra::TypeMeta* Meta = infra::metaOf<T>();
        if (Meta == nullptr)
            throw Error("LuaVM: 类型未注册, 无法引用注入 '" +
                        std::string(Name) + "'");
        Bridge.push_ref(L, Meta, Obj, std::move(KeepAlive));
        lua_setglobal(L, Name.data());
    }
    // 拷贝注入: Lua 拥有副本
    template <typename T>
    void pushGlobalValue(std::string_view Name, const T& Obj) {
        const infra::TypeMeta* Meta = infra::metaOf<T>();
        if (Meta == nullptr)
            throw Error("LuaVM: 类型未注册, 无法拷贝注入 '" +
                        std::string(Name) + "'");
        Bridge.push_value(L, Meta, std::addressof(Obj));
        lua_setglobal(L, Name.data());
    }
    // 共享注入: shared_ptr 保活锚与宿主共享所有权
    template <typename T>
    void pushGlobalShared(std::string_view Name, std::shared_ptr<T> Sp) {
        // 注意实参求值顺序: 先取裸指针, 再移动 shared_ptr 进锚,
        // 否则右往左求值(MSVC)会先移空 Sp, 导致注入空引用
        T* Raw = Sp.get();
        pushGlobalRef<T>(Name, Raw,
                         std::static_pointer_cast<const void>(std::move(Sp)));
    }
    // 把 C++ 可调用对象注册为全局函数（签名规则同 luacpp::wrap_callable）
    template <typename Fn>
    void setGlobalFunction(std::string_view Name, Fn&& Fn_) {
        luacpp::push_function(L, luacpp::wrap_callable(std::forward<Fn>(Fn_)));
        lua_setglobal(L, Name.data());
    }

    // ================= 执行 =================
    void pcall(int NArgs, int NResults) {
        if (lua_pcall(L, NArgs, NResults, 0) != LUA_OK)
            luacpp::throw_stack_error(L, "运行失败");
    }
    void runString(std::string_view Code,
                   std::string_view ChunkName = "=(string)") {
        if (luaL_loadbuffer(L, Code.data(), Code.size(), ChunkName.data()) !=
            LUA_OK)
            luacpp::throw_stack_error(L, "编译失败");
        pcall(0, 0);
    }
    void runFile(std::string_view Path) {
        if (luaL_loadfile(L, Path.data()) != LUA_OK)
            luacpp::throw_stack_error(L, "加载失败");
        pcall(0, 0);
    }
    // 脚本模式: 构造标准 arg 表(arg[0]=路径, arg[1..]=参数)后运行
    void runScript(std::string_view Path, std::span<char*> Rest) {
        lua_createtable(L, static_cast<int>(Rest.size()), 1);
        lua_pushlstring(L, Path.data(), Path.size());
        lua_rawseti(L, -2, 0);
        for (std::size_t I = 0; I < Rest.size(); ++I) {
            lua_pushstring(L, Rest[I]);
            lua_rawseti(L, -2, static_cast<int>(I + 1));
        }
        lua_setglobal(L, "arg");
        runFile(Path);
    }

    // 调用 Lua 全局函数（忽略返回值; 参数经 luacpp::push 自动入栈）
    template <typename... Args>
    void call(std::string_view Fn, Args&&... Args_) {
        lua_getglobal(L, Fn.data());
        ensureFunction(Fn);
        (luacpp::push(L, std::forward<Args>(Args_)), ...);
        pcall(static_cast<int>(sizeof...(Args)), 0);
    }
    // 调用并取回单个返回值（反射类型也可, 经 check_user 扩展点拷贝）
    template <typename T, typename... Args>
    T callValue(std::string_view Fn, Args&&... Args_) {
        lua_getglobal(L, Fn.data());
        ensureFunction(Fn);
        (luacpp::push(L, std::forward<Args>(Args_)), ...);
        pcall(static_cast<int>(sizeof...(Args)), 1);
        T Value = luacpp::check<T>(L, -1);
        lua_pop(L, 1);
        return Value;
    }

    // --call 模式: 运行时加载脚本 → 取出其中全局函数 → 调用 → 回显返回值
    void runCallScript(std::string_view Path, std::string_view Fn,
                       std::span<char*> Rest) {
        runFile(Path);
        lua_getglobal(L, Fn.data());
        ensureFunction(Fn);
        for (std::size_t I = 0; I < Rest.size(); ++I)
            pushCliArg(Rest[I]);
        pcall(static_cast<int>(Rest.size()), LUA_MULTRET);
        printResults();
    }

    // 交互式 REPL（多行续行 + UTF-8 BOM 兼容 + 表达式结果回显）
    void runRepl() {
        std::println("交互模式（支持多行输入，Ctrl+Z 回车退出）");

        std::string Buffer;
        std::string Line;
        bool FirstLine = true;
        for (;;) {
            std::print("{}", Buffer.empty() ? "capella> " : "      >> ");
            std::fflush(stdout);

            if (!std::getline(std::cin, Line)) {
                if (!Buffer.empty())
                    std::println(stderr, "输入未结束（缺少 end 等）");
                std::println("");
                break;
            }
            Buffer += Line;
            Buffer += '\n';
            if (FirstLine) {  // 兼容管道/重定向输入时可能带有的 UTF-8 BOM
                FirstLine = false;
                if (Buffer.starts_with("\xEF\xBB\xBF"))
                    Buffer.erase(0, 3);
            }

            const int LoadRc =
                luaL_loadbuffer(L, Buffer.data(), Buffer.size(), "=stdin");
            if (LoadRc == LUA_OK) {
                if (lua_pcall(L, 0, LUA_MULTRET, 0) == LUA_OK) {
                    printResults();
                } else {
                    reportError("运行时错误");
                    lua_settop(L, 0);
                }
                Buffer.clear();
            } else {
                std::string Err =
                    lua_tostring(L, -1) ? lua_tostring(L, -1) : "?";
                lua_pop(L, 1);
                if (Err.ends_with("<eof>"))
                    continue;  // 与官方 lua.c 一致: 以 "<eof>" 结尾 = 未输入完
                std::println(stderr, "语法错误: {}", Err);
                Buffer.clear();
            }
        }
    }

private:
    void ensureFunction(std::string_view Fn) const {
        if (!lua_isfunction(L, -1)) {
            lua_pop(L, 1);
            throw Error("LuaVM: 全局 '" + std::string(Fn) + "' 不是函数");
        }
    }
    void reportError(const char* Where) {
        const char* Msg = lua_tostring(L, -1);
        std::println(stderr, "{}: {}", Where, Msg ? Msg : "(无错误信息)");
        lua_pop(L, 1);
    }
    // 命令行参数入栈: 能解析成数字就压 number, 否则压 string
    void pushCliArg(std::string_view S) {
        double V = 0;
        const auto [Ptr, Ec] = std::from_chars(S.data(), S.data() + S.size(), V);
        if (Ec == std::errc{} && Ptr == S.data() + S.size())
            lua_pushnumber(L, V);
        else
            lua_pushlstring(L, S.data(), S.size());
    }
    // 回显栈上全部返回值
    void printResults() {
        const int N = lua_gettop(L);
        for (int I = 1; I <= N; ++I) {
            if (const char* S = luaL_tolstring(L, I, nullptr))
                std::println("{}", S);
            lua_pop(L, 1);  // 弹出 luaL_tolstring 压入的字符串
        }
        lua_settop(L, 0);
    }

    lua_State* L = nullptr;
    LuaReflectBridge Bridge;
};

}  // namespace capella
