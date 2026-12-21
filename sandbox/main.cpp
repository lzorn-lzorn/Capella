#include <lua.hpp>
#include <LuaVM.hpp>

#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <expected>   // C++23
#include <format>     // C++20
#include <iostream>
#include <memory>
#include <print>      // C++23
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace capella {

// ---------------------------------------------------------------------------
// 1. Vec3 —— C++ 结构体注册为 Lua userdata
// ---------------------------------------------------------------------------
struct Vec3 {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;

    [[nodiscard]] Vec3 add(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    [[nodiscard]] Vec3 sub(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    [[nodiscard]] double dot(const Vec3& o) const { return x * o.x + y * o.y + z * o.z; }
    [[nodiscard]] Vec3 cross(const Vec3& o) const {
        return {y * o.z - z * o.y, z * o.x - x * o.z, x * o.y - y * o.x};
    }
    [[nodiscard]] double length() const { return std::sqrt(x * x + y * y + z * z); }
};

namespace {

constexpr char kVec3Meta[] = "Capella.Vec3";

Vec3* check_vec3(lua_State* L, int idx) {
    return static_cast<Vec3*>(luaL_checkudata(L, idx, kVec3Meta));
}

void push_vec3(lua_State* L, const Vec3& v) {
    auto* p = std::construct_at(
        static_cast<Vec3*>(lua_newuserdatauv(L, sizeof(Vec3), 0)), v);
    luaL_setmetatable(L, kVec3Meta);
    (void)p;
}

// ---- 方法（Lua 调用: v:add(w)）----
int v3_add(lua_State* L) {
    push_vec3(L, check_vec3(L, 1)->add(*check_vec3(L, 2)));
    return 1;
}
int v3_sub(lua_State* L) {
    push_vec3(L, check_vec3(L, 1)->sub(*check_vec3(L, 2)));
    return 1;
}
int v3_dot(lua_State* L) {
    lua_pushnumber(L, check_vec3(L, 1)->dot(*check_vec3(L, 2)));
    return 1;
}
int v3_cross(lua_State* L) {
    push_vec3(L, check_vec3(L, 1)->cross(*check_vec3(L, 2)));
    return 1;
}
int v3_length(lua_State* L) {
    lua_pushnumber(L, check_vec3(L, 1)->length());
    return 1;
}
int v3_clone(lua_State* L) {
    push_vec3(L, *check_vec3(L, 1));
    return 1;
}

// ---- 构造器（Lua 调用: Vec3.new(x, y, z) / Vec3.origin()）----
int v3_new(lua_State* L) {
    push_vec3(L, {luaL_optnumber(L, 1, 0.0),
                  luaL_optnumber(L, 2, 0.0),
                  luaL_optnumber(L, 3, 0.0)});
    return 1;
}
int v3_origin(lua_State* L) {
    push_vec3(L, {});
    return 1;
}

// ---- 元方法 ----
int v3_meta_add(lua_State* L) {  // __add : a + b
    push_vec3(L, check_vec3(L, 1)->add(*check_vec3(L, 2)));
    return 1;
}
int v3_meta_sub(lua_State* L) {  // __sub : a - b
    push_vec3(L, check_vec3(L, 1)->sub(*check_vec3(L, 2)));
    return 1;
}
int v3_meta_tostring(lua_State* L) {  // __tostring
    const Vec3& v = *check_vec3(L, 1);
    // 注意: lua_pushfstring 使用 Lua 自己的格式语法（不支持精度），
    // 这里用 C++ std::format 生成字符串再推入 Lua
    const std::string s = std::format("Vec3({:.4g}, {:.4g}, {:.4g})", v.x, v.y, v.z);
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}
// __index : 先查字段 x/y/z，再查方法表（存于元表的 __methods 字段）
int v3_meta_index(lua_State* L) {
    const Vec3& v = *check_vec3(L, 1);
    std::string_view key = luaL_checkstring(L, 2);
    if (key == "x") { lua_pushnumber(L, v.x); return 1; }
    if (key == "y") { lua_pushnumber(L, v.y); return 1; }
    if (key == "z") { lua_pushnumber(L, v.z); return 1; }
    luaL_getmetafield(L, 1, "__methods");
    lua_pushvalue(L, 2);
    lua_rawget(L, -2);
    if (lua_isnil(L, -1))
        return luaL_error(L, "Vec3 没有成员 '%s'", lua_tostring(L, 2));
    return 1;
}

const luaL_Reg kVec3Methods[] = {
    {"add",    v3_add},
    {"sub",    v3_sub},
    {"dot",    v3_dot},
    {"cross",  v3_cross},
    {"length", v3_length},
    {"clone",  v3_clone},
    {nullptr,  nullptr},
};

void open_vec3(lua_State* L) {
    luaL_newlib(L, kVec3Methods);        // [methods]

    luaL_newmetatable(L, kVec3Meta);     // [methods, mt]（mt 同时留在注册表）
    lua_pushvalue(L, -2);
    lua_setfield(L, -2, "__methods");    // mt.__methods = methods
    lua_pushcfunction(L, v3_meta_index);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, v3_meta_add);
    lua_setfield(L, -2, "__add");
    lua_pushcfunction(L, v3_meta_sub);
    lua_setfield(L, -2, "__sub");
    lua_pushcfunction(L, v3_meta_tostring);
    lua_setfield(L, -2, "__tostring");
    lua_pop(L, 1);                       // [methods]

    lua_newtable(L);                     // [methods, Vec3 构造器表]
    lua_pushcfunction(L, v3_new);
    lua_setfield(L, -2, "new");
    lua_pushcfunction(L, v3_origin);
    lua_setfield(L, -2, "origin");
    lua_setglobal(L, "Vec3");            // [methods]
    lua_pop(L, 1);
}

// ---------------------------------------------------------------------------
// 2. Counter —— 有状态 C++ 对象 -> userdata
// ---------------------------------------------------------------------------
struct Counter {
    long long value = 0;
};

constexpr char kCounterMeta[] = "Capella.Counter";

Counter* check_counter(lua_State* L, int idx) {
    return static_cast<Counter*>(luaL_checkudata(L, idx, kCounterMeta));
}

int counter_new(lua_State* L) {
    auto* c = std::construct_at(
        static_cast<Counter*>(lua_newuserdatauv(L, sizeof(Counter), 0)),
        Counter{static_cast<long long>(luaL_optinteger(L, 1, 0))});
    luaL_setmetatable(L, kCounterMeta);
    (void)c;
    return 1;
}
int counter_inc(lua_State* L) {
    check_counter(L, 1)->value += static_cast<long long>(luaL_optinteger(L, 2, 1));
    return 0;
}
int counter_dec(lua_State* L) {
    check_counter(L, 1)->value -= static_cast<long long>(luaL_optinteger(L, 2, 1));
    return 0;
}
int counter_get(lua_State* L) {
    lua_pushinteger(L, check_counter(L, 1)->value);
    return 1;
}
int counter_reset(lua_State* L) {
    check_counter(L, 1)->value = 0;
    return 0;
}
int counter_tostring(lua_State* L) {
    const std::string s = std::format("Counter({})", check_counter(L, 1)->value);
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}

const luaL_Reg kCounterMethods[] = {
    {"inc",    counter_inc},
    {"dec",    counter_dec},
    {"get",    counter_get},
    {"reset",  counter_reset},
    {nullptr,  nullptr},
};

void open_counter(lua_State* L) {
    luaL_newmetatable(L, kCounterMeta);
    luaL_setfuncs(L, kCounterMethods, 0);
    lua_pushvalue(L, -1);
    lua_setfield(L, -2, "__index");      // 经典手法: mt.__index = mt 自身
    lua_pushcfunction(L, counter_tostring);
    lua_setfield(L, -2, "__tostring");
    lua_pop(L, 1);

    lua_newtable(L);
    lua_pushcfunction(L, counter_new);
    lua_setfield(L, -2, "new");
    lua_setglobal(L, "Counter");
}

// ---------------------------------------------------------------------------
// 3. cpp 模块 —— C++ 侧工具函数
// ---------------------------------------------------------------------------
int cpp_standard(lua_State* L) {
    lua_pushstring(L, "C++23");
    return 1;
}
int cpp_compiler(lua_State* L) {
#if defined(_MSC_VER)
    lua_pushfstring(L, "MSVC %d.%d", _MSC_VER / 100, _MSC_VER % 100);
#elif defined(__clang__)
    lua_pushstring(L, "Clang");
#elif defined(__GNUC__)
    lua_pushstring(L, "GCC");
#else
    lua_pushstring(L, "unknown");
#endif
    return 1;
}
int cpp_add(lua_State* L) {
    lua_pushnumber(L, luaL_checknumber(L, 1) + luaL_checknumber(L, 2));
    return 1;
}
int cpp_concat(lua_State* L) {
    lua_pushfstring(L, "%s%s", luaL_checkstring(L, 1), luaL_checkstring(L, 2));
    return 1;
}

const luaL_Reg kCppLib[] = {
    {"standard", cpp_standard},
    {"compiler", cpp_compiler},
    {"add",      cpp_add},
    {"concat",   cpp_concat},
    {nullptr,    nullptr},
};

// ---------------------------------------------------------------------------
// 4. Engine —— Lua 访问 C++ 侧"已有"的对象
//    方式 B: userdata 里只存指针（引用型，宿主拥有对象，无 __gc）
//    方式 C: userdata 里放 shared_ptr 拷贝（共享所有权，__gc 释放计数）
// ---------------------------------------------------------------------------
struct Engine {
    std::string name;
    int count = 0;

    void tick() { ++count; }
    void reset() { count = 0; }
};

// 宿主拥有的对象：shared_ptr 兜底 + 裸引用（两种视角指向同一个对象）
std::shared_ptr<Engine> g_engine_sp = std::make_shared<Engine>("Capella");
Engine& g_engine = *g_engine_sp;

constexpr char kEngineMeta[]   = "Capella.Engine";        // 方式 B 元表
constexpr char kEngineSpMeta[] = "Capella.EngineShared";  // 方式 C 元表

// 两种 userdata 都能取回 Engine*（先试 shared 型，再用 check 兜底报错）
Engine* check_engine_any(lua_State* L, int idx) {
    if (void* ud = luaL_testudata(L, idx, kEngineSpMeta)) {
        auto& sp = *static_cast<std::shared_ptr<Engine>*>(ud);
        return sp.get();
    }
    return *static_cast<Engine**>(luaL_checkudata(L, idx, kEngineMeta));
}

// ---- 方法（两种 userdata 共用）----
int engine_get_name(lua_State* L) {
    lua_pushstring(L, check_engine_any(L, 1)->name.c_str());
    return 1;
}
int engine_tick(lua_State* L) {
    check_engine_any(L, 1)->tick();
    return 0;
}
int engine_get_count(lua_State* L) {
    lua_pushinteger(L, check_engine_any(L, 1)->count);
    return 1;
}
int engine_reset(lua_State* L) {
    check_engine_any(L, 1)->reset();
    return 0;
}
int engine_tostring(lua_State* L) {
    const Engine& e = *check_engine_any(L, 1);
    const std::string s =
        std::format("Engine(name='{}', count={})", e.name, e.count);
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}
// __index : 字段 name/count 优先，其次查方法表
int engine_index(lua_State* L) {
    const Engine& e = *check_engine_any(L, 1);
    std::string_view key = luaL_checkstring(L, 2);
    if (key == "name") { lua_pushstring(L, e.name.c_str()); return 1; }
    if (key == "count") { lua_pushinteger(L, e.count); return 1; }
    luaL_getmetafield(L, 1, "__methods");
    lua_pushvalue(L, 2);
    lua_rawget(L, -2);
    if (lua_isnil(L, -1))
        return luaL_error(L, "Engine 没有成员 '%s'", lua_tostring(L, 2));
    return 1;
}

const luaL_Reg kEngineMethods[] = {
    {"get_name",  engine_get_name},
    {"tick",      engine_tick},
    {"get_count", engine_get_count},
    {"reset",     engine_reset},
    {nullptr,     nullptr},
};

// 方式 C 的 __gc : 释放 userdata 里的 shared_ptr 拷贝 → 引用计数 -1
int engine_sp_gc(lua_State* L) {
    std::destroy_at(static_cast<std::shared_ptr<Engine>*>(lua_touserdata(L, 1)));
    return 0;
}

void open_engine(lua_State* L) {
    luaL_newlib(L, kEngineMethods);              // [methods]

    // 方式 B: 引用型 userdata —— 元表只有方法，没有 __gc（对象归宿主）
    luaL_newmetatable(L, kEngineMeta);           // [methods, mtB]
    lua_pushvalue(L, -2);
    lua_setfield(L, -2, "__methods");
    lua_pushcfunction(L, engine_index);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, engine_tostring);
    lua_setfield(L, -2, "__tostring");
    lua_pop(L, 1);                               // [methods]

    // 方式 C: shared_ptr userdata —— __gc 释放引用计数
    luaL_newmetatable(L, kEngineSpMeta);         // [methods, mtC]
    lua_pushvalue(L, -2);
    lua_setfield(L, -2, "__methods");
    lua_pushcfunction(L, engine_index);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, engine_tostring);
    lua_setfield(L, -2, "__tostring");
    lua_pushcfunction(L, engine_sp_gc);
    lua_setfield(L, -2, "__gc");
    lua_pop(L, 2);                               // []
}

// 方式 B: userdata 里只存指针 —— sizeof(Engine*)，绝不构造/析构 Engine
int host_get_engine(lua_State* L) {
    auto** pp = static_cast<Engine**>(lua_newuserdatauv(L, sizeof(Engine*), 0));
    *pp = &g_engine;
    luaL_setmetatable(L, kEngineMeta);
    return 1;
}
// 方式 C: userdata 里放 shared_ptr 拷贝 —— 引用计数 +1，__gc 时 -1
int host_get_engine_shared(lua_State* L) {
    auto* slot = static_cast<std::shared_ptr<Engine>*>(
        lua_newuserdatauv(L, sizeof(std::shared_ptr<Engine>), 0));
    std::construct_at(slot, g_engine_sp);
    luaL_setmetatable(L, kEngineSpMeta);
    return 1;
}

// ---------------------------------------------------------------------------
// 5. 反射注入示例 —— 基于 infra::reflect 的"任意 C++ 对象 -> Lua"工业级流程
//    类型侧: REFLECT_EXPORT/REFLECT_MEMBERS/REFLECT_ENUM/REFLECT_MODULE 静态登记
//    宿主侧: bootstrap() → LuaReflectBridge::bake() → push_ref 注入
//    覆盖: 值对象构造 / 字段读写 / 方法(反射类型参数与返回) / 属性 /
//          枚举 / 模块自由函数 / 引用注入 / 借用返回 + 保活锚
// ---------------------------------------------------------------------------
namespace sandbox {

struct Point {
    double x = 0, y = 0;
    double length() const { return std::sqrt(x * x + y * y); }
    Point add(const Point& o) const { return {x + o.x, y + o.y}; }
    std::string to_string() const {
        return std::format("Point({:.4g}, {:.4g})", x, y);
    }
    REFLECT_EXPORT(Point, ::infra::ReflectNullBase, "sandbox", ())
    REFLECT_MEMBERS(
        (REFLECT_FIELD("x", &Point::x, ())),
        (REFLECT_FIELD("y", &Point::y, ())),
        (REFLECT_METHOD("length", &Point::length, ())),
        (REFLECT_METHOD("add", &Point::add, ())),
        (REFLECT_CTOR((double, double), "new", ()))
    )
};

struct Line {
    Point a{}, b{};
    Line(double x1, double y1, double x2, double y2) : a{x1, y1}, b{x2, y2} {}
    double length() const {
        const double dx = b.x - a.x, dy = b.y - a.y;
        return std::sqrt(dx * dx + dy * dy);
    }
    Point midpoint() const { return {(a.x + b.x) / 2, (a.y + b.y) / 2}; }
    std::string to_string() const {
        return std::format("Line({:.4g},{:.4g} -> {:.4g},{:.4g})",
                           a.x, a.y, b.x, b.y);
    }
    REFLECT_EXPORT(Line, ::infra::ReflectNullBase, "sandbox", ())
    REFLECT_MEMBERS(
        (REFLECT_FIELD("a", &Line::a, ())),
        (REFLECT_FIELD("b", &Line::b, ())),
        (REFLECT_METHOD("length", &Line::length, ())),
        (REFLECT_METHOD("midpoint", &Line::midpoint, ())),
        (REFLECT_CTOR((double, double, double, double), "new", ()))
    )
};

struct Thermometer {
    double celsius = 0;
    double get_fahrenheit() const { return celsius * 9 / 5 + 32; }
    void set_fahrenheit(double f) { celsius = (f - 32) * 5 / 9; }
    std::string to_string() const {
        return std::format("Thermometer({:.4g} °C)", celsius);
    }
    REFLECT_EXPORT(Thermometer, ::infra::ReflectNullBase, "sandbox", ())
    REFLECT_MEMBERS(
        (REFLECT_FIELD("celsius", &Thermometer::celsius, ())),
        (REFLECT_METHOD("get_fahrenheit", &Thermometer::get_fahrenheit, ())),
        (REFLECT_METHOD("set_fahrenheit", &Thermometer::set_fahrenheit, ())),
        (REFLECT_PROPERTY("fahrenheit", "get_fahrenheit", "set_fahrenheit", ())),
        (REFLECT_CTOR((double), "new", ()))
    )
};

struct GameConfig {
    int width = 800;
    int height = 600;
    std::string title = "Capella";
    std::string to_string() const {
        return std::format("GameConfig({}x{}, '{}')", width, height, title);
    }
    REFLECT_EXPORT(GameConfig, ::infra::ReflectNullBase, "sandbox", ())
    REFLECT_MEMBERS(
        (REFLECT_FIELD("width", &GameConfig::width, ())),
        (REFLECT_FIELD("height", &GameConfig::height, ())),
        (REFLECT_FIELD("title", &GameConfig::title, ()))
    )
};

struct Database {
    std::string name;
    std::vector<std::string> logs;
    void add_log(std::string s) { logs.push_back(std::move(s)); }
    std::size_t size() const { return logs.size(); }
    const std::string& at(int i) const { return logs.at(static_cast<std::size_t>(i)); }
    REFLECT_EXPORT(Database, ::infra::ReflectNullBase, "sandbox", ())
    REFLECT_MEMBERS(
        (REFLECT_FIELD("name", &Database::name, ())),
        (REFLECT_METHOD("add_log", &Database::add_log, ())),
        (REFLECT_METHOD("size", &Database::size, ())),
        (REFLECT_METHOD("at", &Database::at, ()))
    )
};

// 枚举: REFLECT_ENUM 于命名空间作用域（Lua 侧为常量表）
enum class Color : int32_t { Red = 0, Green = 1, Blue = 2 };
REFLECT_ENUM(Color, int32_t, "sandbox", (), (Red, 0), (Green, 1), (Blue, 2))

// 模块自由函数: REFLECT_MODULE 于命名空间作用域（Lua 侧为函数表）
long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
double clamp(double v, double lo, double hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}
REFLECT_MODULE(sandbox_utils, "sandbox_utils", (),
    (REFLECT_FUNCTION("now_ms", &sandbox::now_ms, ())),
    (REFLECT_FUNCTION("clamp", &sandbox::clamp, ()))
)

}  // namespace sandbox

// 宿主拥有的对象（引用注入的目标）
sandbox::GameConfig g_config;
std::shared_ptr<sandbox::Database> g_database =
    std::make_shared<sandbox::Database>(sandbox::Database{"main", {}});

// C++ 侧视角: 印证 Lua 修改的正是宿主对象
int host_report(lua_State* L) {
    (void)L;  // 签名由 luaL_Reg 决定; 本实现只读宿主全局
    std::println("[C++] 宿主视角: config.width={} height={} title='{}'",
                 g_config.width, g_config.height, g_config.title);
    std::println("[C++] 宿主视角: database.size()={} last='{}'",
                 g_database->size(),
                 g_database->size() == 0
                     ? "<空>"
                     : g_database->at(static_cast<int>(g_database->size() - 1)));
    return 0;
}

// ---------------------------------------------------------------------------
// 6. host 模块 —— 宿主信息与高级绑定
// ---------------------------------------------------------------------------
const auto g_program_start = std::chrono::steady_clock::now();

// C++23: std::expected + std::from_chars 实现严格数字解析
std::expected<double, std::string> parse_number(std::string_view s) {
    const auto is_blank = [](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    while (!s.empty() && is_blank(s.front())) s.remove_prefix(1);
    while (!s.empty() && is_blank(s.back())) s.remove_suffix(1);
    if (s.empty()) return std::unexpected(std::string("输入为空"));

    double value = 0.0;
    const auto [ptr, ec] =
        std::from_chars(s.data(), s.data() + s.size(), value);
    if (ec != std::errc{} || ptr != s.data() + s.size())
        return std::unexpected(std::string("不是合法数字: ") + std::string(s));
    return value;
}

int host_name(lua_State* L) {
    lua_pushstring(L, "Capella sandbox");
    return 1;
}
int host_uptime_ms(lua_State* L) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - g_program_start)
                        .count();
    lua_pushinteger(L, static_cast<lua_Integer>(ms));
    return 1;
}
// 返回 (值) 或 (nil, 错误信息) —— Lua 惯例
int host_parse_number(lua_State* L) {
    auto result = parse_number(luaL_checkstring(L, 1));
    if (result) {
        lua_pushnumber(L, *result);
        return 1;
    }
    lua_pushnil(L);
    lua_pushstring(L, result.error().c_str());
    return 2;
}

// 闭包持有 C++ 状态: userdata 作为 upvalue，闭包被回收时 __gc 析构 C++ 对象
struct Accumulator {
    long long total = 0;
};

constexpr char kAccMeta[] = "Capella.Accumulator";

int acc_gc(lua_State* L) {
    std::destroy_at(static_cast<Accumulator*>(lua_touserdata(L, 1)));
    return 0;
}
int acc_call(lua_State* L) {
    auto* st = static_cast<Accumulator*>(lua_touserdata(L, lua_upvalueindex(1)));
    st->total += static_cast<long long>(luaL_optinteger(L, 1, 0));
    lua_pushinteger(L, st->total);
    return 1;
}
int host_make_accumulator(lua_State* L) {
    auto* p = lua_newuserdatauv(L, sizeof(Accumulator), 0);   // [ud]
    std::construct_at(static_cast<Accumulator*>(p),
                      Accumulator{static_cast<long long>(luaL_optinteger(L, 1, 0))});
    if (luaL_newmetatable(L, kAccMeta) != 0) {                // [ud, mt]（首次注册 __gc）
        lua_pushcfunction(L, acc_gc);
        lua_setfield(L, -2, "__gc");
    }
    lua_setmetatable(L, -2);                                  // [ud]
    lua_pushcclosure(L, acc_call, 1);                         // [closure(upvalue=ud)]
    return 1;
}

const luaL_Reg kHostLib[] = {
    {"name",              host_name},
    {"uptime_ms",         host_uptime_ms},
    {"parse_number",      host_parse_number},
    {"make_accumulator",  host_make_accumulator},
    {"get_engine",        host_get_engine},
    {"get_engine_shared", host_get_engine_shared},
    {"report",            host_report},
    {nullptr,             nullptr},
};

// ---------------------------------------------------------------------------
// 7. 统一注册所有 C++ API
// ---------------------------------------------------------------------------
void open_cpp_api(lua_State* L) {
    open_vec3(L);
    open_counter(L);
    open_engine(L);

    luaL_newlib(L, kCppLib);
    lua_setglobal(L, "cpp");

    luaL_newlib(L, kHostLib);
    lua_setglobal(L, "host");
}

}  // namespace

}  // namespace capella

// ---------------------------------------------------------------------------
// 宿主程序主体 —— 基于 LuaVM 封装
// ---------------------------------------------------------------------------
namespace {

void print_usage(std::string_view program) {
    std::println("用法:");
    std::println("  {}                     交互式 REPL", program);
    std::println("  {} <script.lua> [args] 运行 Lua 脚本（脚本内可用 arg 表）", program);
    std::println("  {} -e \"<代码>\"          直接执行一段代码", program);
    std::println("  {} --call <脚本> <函数> [参数...]  运行时加载脚本并调用其中函数", program);
}

}  // namespace

int main(int argc, char* argv[]) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);   // 控制台使用 UTF-8，保证中文输出正常
    SetConsoleCP(CP_UTF8);
#endif

    const std::span<char*> args{argv, static_cast<std::size_t>(argc)};

    try {
        // 1) 构造 VM（RAII: 开标准库 / 析构关闭）
        capella::LuaVM vm;

        // 2) 反射管线: 内置类型 → bootstrap(declare/define/resolve/发布) → bake
        vm.bootReflection();

        // 3) 手工绑定（裸 C API 对照示例: Vec3/Counter/Engine/cpp/host）
        capella::open_cpp_api(vm.handle());

        // 4) 模块安装 + 宿主对象注入（引用 / shared_ptr 保活锚）
        vm.installModule("sandbox_utils");
        vm.pushGlobalRef("config", &capella::g_config);
        vm.pushGlobalShared("database", capella::g_database);

        std::println("Capella sandbox | Lua {}.{}.{} | 宿主 C++23",
                     LUA_VERSION_MAJOR, LUA_VERSION_MINOR, LUA_VERSION_RELEASE);
        std::println("C++ API 已注册: Vec3, Counter, cpp, host (Engine/反射注入示例)");

        // 5) 命令分发
        int status = EXIT_SUCCESS;
        if (args.size() > 1) {
            const std::string_view first = args[1];
            if (first == "-e") {
                if (args.size() < 3) {
                    print_usage(args[0]);
                    status = EXIT_FAILURE;
                } else {
                    vm.runString(args[2], "=cmdline");
                }
            } else if (first == "--call") {
                if (args.size() < 4) {
                    std::println(stderr, "用法: {} --call <script.lua> <函数名> [参数...]", args[0]);
                    status = EXIT_FAILURE;
                } else {
                    vm.runCallScript(args[2], args[3], args.subspan(4));
                }
            } else if (first == "-h" || first == "--help") {
                print_usage(args[0]);
            } else {
                vm.runScript(args[1], args.subspan(2));
            }
        } else {
            vm.runRepl();
        }
        return status;
    } catch (const std::exception& e) {
        std::println(stderr, "未捕获异常: {}", e.what());
        return EXIT_FAILURE;
    }
}
