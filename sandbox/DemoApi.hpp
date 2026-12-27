#pragma once
// =============================================================================
//  DemoApi.hpp —— 演示用 C++ API(全部经 infra::reflect 注册, 供 WasmHostABI
//  烘焙成 C ABI 并注入 Zig 脚本)。
//
//  覆盖面(刻意做"复杂"):
//   * 值类型 + 字段 + 构造器重载 + 静态方法        (Vec3)
//   * 有状态计数器                                  (Counter)
//   * 枚举                                          (LogLevel)
//   * 字符串属性/字段、属性对(getter/setter)        (Entity)
//   * 宿主注入对象 + 借用返回 + 可空指针返回        (Engine)
//   * 方法重载 + 默认参数 + 静态方法                (Engine::log / spawn / version)
//   * 容器包装类 + 越界异常(错误通道)              (IntList)
//   * 自由函数模块(数值/字符串)                    (demo_math / demo_str / demo_log)
// =============================================================================

#include <infra/reflect/Reflect.hpp>

#include <cmath>
#include <cstdio>
#include <deque>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <sandbox/WasmHost.hpp>

// 注: 反射注册唯一入口是 REFL_TYPE(Type, Ns, 选项/条目任意混排):
//   * 命名空间固定第 2 参(纯字符串字面量, 严格可移植);
//   * 选项 tag: MODULE_NAME("demo") / BASE(B) / FN_PARAMS((...));
//   * 条目: CTOR / FIELD / FIELD_BIT / METHOD /
//           PROPERTY / FUNCTION(模块用), 与选项任意顺序混排。

namespace capella::demo {

// ───────────────────────── Vec3 ─────────────────────────

struct Vec3 {
    float x = 0;
    float y = 0;
    float z = 0;

    Vec3() = default;
    Vec3(float X_, float Y_, float Z_) : x(X_), y(Y_), z(Z_) {}

    static Vec3 origin() { return Vec3{}; }

    Vec3 add(const Vec3 &O) const { return Vec3{x + O.x, y + O.y, z + O.z}; }
    Vec3 sub(const Vec3 &O) const { return Vec3{x - O.x, y - O.y, z - O.z}; }
    float dot(const Vec3 &O) const { return x * O.x + y * O.y + z * O.z; }
    Vec3 cross(const Vec3 &O) const {
        return Vec3{y * O.z - z * O.y, z * O.x - x * O.z, x * O.y - y * O.x};
    }
    float length() const { return std::sqrt(x * x + y * y + z * z); }
    Vec3 scale(float K) const { return Vec3{x * K, y * K, z * K}; }
    Vec3 normalized() const {
        const float L = length();
        return L > 0 ? scale(1.0f / L) : Vec3{};
    }
    bool operator==(const Vec3 &) const = default;

    friend std::ostream &operator<<(std::ostream &S, const Vec3 &V) {
        S << "Vec3(" << V.x << ", " << V.y << ", " << V.z << ")";
        return S;
    }

    // 注册: 选项(模块)与条目同列表、任意顺序; 构造器形态由 tag 承载
    REFL_TYPE(Vec3, "capella::demo",
        MODULE_NAME("demo"),
        CTOR(CTOR_PARAMS((float, float, float))),
        CTOR(CTOR_NAME("zero")),
        FIELD(x),
        FIELD(y),
        FIELD(z),
        METHOD(origin),
        METHOD(add),
        METHOD(sub),
        METHOD(dot),
        METHOD(cross),
        METHOD(length),
        METHOD(scale),
        METHOD(normalized))
};

// ───────────────────────── Counter ─────────────────────────

struct Counter {
    int64_t Value = 0;

    Counter() = default;
    explicit Counter(int64_t Init) : Value(Init) {}

    void inc(int64_t Step) { Value += Step; }
    void dec(int64_t Step) { Value -= Step; }
    int64_t get() const { return Value; }
    void reset() { Value = 0; }

    REFL_TYPE(Counter, "capella::demo",
        MODULE_NAME("demo"),
        CTOR(CTOR_PARAMS((int64_t))),
        METHOD(inc),
        METHOD(dec),
        METHOD(get),
        METHOD(reset))
};

// ───────────────────────── LogLevel 枚举 ─────────────────────────

enum class LogLevel : int64_t { Debug = 0, Info = 1, Warn = 2, Error = 3 };

// 枚举注册(所在命名空间内, Type 写短名)
REFL_ENUM(LogLevel, int64_t, "capella::demo", "demo", (),
             (Debug, 0), (Info, 1), (Warn, 2), (Error, 3))

// ───────────────────────── Entity ─────────────────────────

class Entity {
public:
    Entity() = default;
    Entity(const std::string &Name, float Health, Vec3 Pos)
        : Name_(Name), Health_(Health), Pos_(Pos) {}

    const std::string &getName() const { return Name_; }
    void setName(const std::string &N) { Name_ = N; }
    float getHealth() const { return Health_; }
    void setHealth(float H) { Health_ = H; }
    const Vec3 &getPosition() const { return Pos_; }
    void setPosition(const Vec3 &P) { Pos_ = P; }
    float takeDamage(float Amount) {
        Health_ -= Amount;
        return Health_;
    }
    bool isAlive() const { return Health_ > 0; }

    REFL_TYPE(Entity, "capella::demo",
        MODULE_NAME("demo"),
        CTOR(CTOR_PARAMS((const std::string &, float, Vec3))),
        METHOD(getName),
        METHOD(setName),
        METHOD(getHealth),
        METHOD(setHealth),
        METHOD(getPosition),
        METHOD(setPosition),
        METHOD(takeDamage),
        METHOD(isAlive),
        PROPERTY(health, getHealth, setHealth),
        PROPERTY(name, getName, setName))

private:
    std::string Name_ = "unnamed";
    float Health_ = 100.0f;
    Vec3 Pos_{};
};

// ───────────────────────── Engine(宿主注入) ─────────────────────────

class Engine {
public:
    explicit Engine(const std::string &Name) : Name_(Name) {}

    const std::string &name() const { return Name_; }

    // 默认参数: spawn(name, hp=100)
    Entity &spawn(const std::string &Name, float Hp = 100.0f) {
        Entities_.emplace_back(Name, Hp, Vec3{});
        return Entities_.back();
    }

    // 可空借用返回: 找不到 → nullptr
    Entity *find(const std::string &Name) {
        for (Entity &E : Entities_) {
            if (E.getName() == Name)
                return &E;
        }
        return nullptr;
    }

    void tick() {
        for (Entity &E : Entities_)
            E.takeDamage(1.0f);
    }

    int64_t count() const { return static_cast<int64_t>(Entities_.size()); }
    float totalHealth() const {
        float Sum = 0;
        for (const Entity &E : Entities_)
            Sum += E.getHealth();
        return Sum;
    }
    void killAll() { Entities_.clear(); }

    static int64_t version() { return 42; }

    // 重载组: 演示同一方法名多个重载 → Zig 侧 _o2 后缀
    void log(const std::string &Msg) {
        std::printf("[engine] %s\n", Msg.c_str());
    }
    void log(LogLevel Level, const std::string &Msg) {
        static const char *Names[] = {"DEBUG", "INFO", "WARN", "ERROR"};
        const auto Idx = static_cast<int64_t>(Level);
        std::printf("[engine:%s] %s\n",
                    Idx >= 0 && Idx < 4 ? Names[Idx] : "?",
                    Msg.c_str());
    }
    std::string stats() const {
        std::ostringstream S;
        S << "entities=" << Entities_.size() << " totalHealth=" << totalHealth();
        return S.str();
    }

    REFL_TYPE(Engine, "capella::demo",
        MODULE_NAME("demo"),
        CTOR(CTOR_PARAMS((const std::string &))),
        METHOD(name),
        // 默认参数: 属性挂在方法条目上, 语义属于末参数
        METHOD(spawn, FN_PARAMS((DEFAULT_VALUE(100)))),
        METHOD(find),
        METHOD(tick),
        METHOD(count),
        METHOD(totalHealth),
        METHOD(killAll),
        METHOD(version),
        // 重载组: 语言歧义必须显式给指针(3 参形式, 无属性写 FN_PARAMS())
        METHOD("log",
            static_cast<void (reflect_self::*)(const std::string &)>(&reflect_self::log),
            FN_PARAMS()),
        METHOD("log",
            static_cast<void (reflect_self::*)(LogLevel, const std::string &)>(
                &reflect_self::log),
            FN_PARAMS()),
        METHOD(stats))

private:
    std::string Name_;
    std::deque<Entity> Entities_;   // deque: 借用指针在扩容时保持稳定
};

// ───────────────────────── IntList(容器包装) ─────────────────────────

class IntList {
public:
    IntList() = default;

    void push(int64_t V) { Data_.push_back(V); }
    int64_t at(int64_t Index) const {
        if (Index < 0 || static_cast<size_t>(Index) >= Data_.size()) {
            throw std::out_of_range("IntList index out of range");
        }
        return Data_[static_cast<size_t>(Index)];
    }
    int64_t size() const { return static_cast<int64_t>(Data_.size()); }
    int64_t sum() const {
        int64_t S = 0;
        for (int64_t V : Data_)
            S += V;
        return S;
    }
    void clear() { Data_.clear(); }

    REFL_TYPE(IntList, "capella::demo",
        MODULE_NAME("demo"),
        CTOR(),
        METHOD(push),
        METHOD(at),
        METHOD(size),
        METHOD(sum),
        METHOD(clear))

private:
    std::vector<int64_t> Data_;
};

// ───────────────────────── 自由函数模块 ─────────────────────────

namespace mathfn {

inline double clamp(double X, double Lo, double Hi) {
    return X < Lo ? Lo : (X > Hi ? Hi : X);
}

inline double lerp(double A, double B, double T) {
    return A + (B - A) * clamp(T, 0.0, 1.0);
}

inline int64_t factorial(int64_t N) {
    if (N < 0)
        throw std::invalid_argument("factorial of negative");
    int64_t R = 1;
    for (int64_t I = 2; I <= N; ++I)
        R *= I;
    return R;
}

} // namespace mathfn

namespace strfn {

inline std::string concat(const std::string &A, const std::string &B) {
    return A + B;
}

inline std::string repeat(const std::string &S, int64_t N) {
    std::string Out;
    for (int64_t I = 0; I < N; ++I)
        Out += S;
    return Out;
}

inline std::string upper(const std::string &S) {
    std::string Out = S;
    for (char &C : Out) {
        if (C >= 'a' && C <= 'z')
            C = static_cast<char>(C - 'a' + 'A');
    }
    return Out;
}

} // namespace strfn

// 日志模块: 枚举 + 字符串组合参数
inline void logMessage(LogLevel Level, const std::string &Msg) {
    static const char *Names[] = {"DEBUG", "INFO", "WARN", "ERROR"};
    const auto Idx = static_cast<int64_t>(Level);
    std::printf("[demo_log:%s] %s\n", Idx >= 0 && Idx < 4 ? Names[Idx] : "?", Msg.c_str());
}

} // namespace capella::demo

// ───────────────────────── 消歧演示: 不同命名空间的同名类/同名模块 ─────────────────────────
namespace capella::other {

// 与 capella::demo::Vec3 短名相同、命名空间不同 —— 注册表按限定名区分,
// Zig 绑定侧生成 other.Vec3 容器(与 demo.Vec3 互不冲突)。
struct Vec3 {
    float r = 0;   // 极坐标: 径向距离
    float t = 0;   // 极坐标: 角度(弧度)

    Vec3() = default;
    Vec3(float R_, float T_) : r(R_), t(T_) {}

    float length() const { return r; }

    REFL_TYPE(Vec3, "capella::other",
        MODULE_NAME("other"),
        CTOR(CTOR_PARAMS((float, float))),
        FIELD(r),
        FIELD(t),
        METHOD(length))
};

// 与 demo_math 同名的自由函数(注册进 capella::other::demo_math 模块)
inline double negate(double X) { return -X; }

} // namespace capella::other

// ───────────────────────── 模块注册(手写路径: 需要 ModuleMeta 指针做镜像) ─────────────────────────

namespace capella {

namespace impl {

template <typename Entry>
void fillWasmModuleFunction(std::vector<infra::OverloadGroup> &Groups,
                            const Entry &EntryValue) {
    if constexpr (Entry::IsLambda) {
        using L = typename Entry::Lambda;
        using Traits = typename infra::impl::LambdaSignature<L>::Traits;
        using Return = typename Traits::Return;
        infra::MethodMeta Method;
        Method.Params = infra::buildParamsFromTuple<typename Traits::Arguments>();
        Method.ReturnShape =
            infra::TypeRegistry::instance().internShape(infra::impl::GShapeNodeOf<Return>);
        Method.ReturnType = infra::impl::LeafTypeIdOf<Return>::make();
        Method.ReturnStorage = infra::impl::defaultStorageOf<Return>();
        Method.IsStatic = true;
        Method.IsNoexcept = Traits::IsNoexcept;
        Method.Attributes = EntryValue.Attributes;
        if (!Method.Params.empty())
            infra::impl::applyDefaultAttribute(Method.Params.back(), EntryValue.Attributes);
        Method.Invoke = infra::makeLambdaInvoker<L>();
        infra::mergeIntoGroup(Groups, EntryValue.Name, std::move(Method));
    } else if constexpr (Entry::IsFunction) {
        using Traits = infra::impl::FunctionTraits<std::remove_cv_t<decltype(Entry::Fn)>>;
        using Return = typename Traits::Return;
        infra::MethodMeta Method;
        Method.Params = infra::buildParamsFromTuple<typename Traits::Arguments>();
        Method.ReturnShape =
            infra::TypeRegistry::instance().internShape(infra::impl::GShapeNodeOf<Return>);
        Method.ReturnType = infra::impl::LeafTypeIdOf<Return>::make();
        Method.ReturnStorage = infra::impl::defaultStorageOf<Return>();
        Method.IsStatic = true;
        Method.IsNoexcept = Traits::IsNoexcept;
        Method.Attributes = EntryValue.Attributes;
        if (!Method.Params.empty())
            infra::impl::applyDefaultAttribute(Method.Params.back(), EntryValue.Attributes);
        constexpr auto FnValue = Entry::Fn;
        Method.Invoke = infra::makeFreeFunctionInvoker<FnValue>();
        infra::mergeIntoGroup(Groups, EntryValue.Name, std::move(Method));
    }
}

} // namespace impl

/**
 * @brief 注册自由函数模块并登记镜像(供 WasmHostABI 烘焙模块函数)
 * @param Namespace 模块所在 C++ 命名空间("capella::demo"; 空 = 全局)
 * @param Name 模块短名
 * @note 与 REFL_MODULES 语义一致, 但额外把 ModuleMeta 副本保留在稳定存储中
 */
template <typename... E>
void registerWasmModule(std::string_view Namespace, std::string Name, E... Entries) {
    static std::vector<infra::ModuleMeta> KeepAlive;
    infra::ModuleMeta M;
    M.Name = std::move(Name);
    M.Namespaces = infra::impl::splitQualified(Namespace);
    (impl::fillWasmModuleFunction(M.Functions, Entries), ...);
    // 注册表收一份拷贝; 镜像留底(稳定地址, 供 WasmHostABI 烘焙模块函数)
    infra::TypeRegistry::instance().registerModule(infra::ModuleMeta(M));
    KeepAlive.push_back(std::move(M));
    wasmHostRegisteredModules().push_back(&KeepAlive.back());
}

} // namespace capella
