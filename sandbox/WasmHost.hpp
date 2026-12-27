#pragma once
// =============================================================================
//  WasmHost.hpp —— infra::reflect → WebAssembly(WAMR) 宿主桥接层（消费者适配器）
//
//  核心思想: WASM 只有 C ABI(基本类型 + 线性内存), 而反射注册表里的 API 是
//  C++ 签名(类/引用/string/重载/默认参数)。本层在二者之间架一座"数据驱动的
//  调用桥":
//
//    1. bake()       : 遍历 TypeRegistry 已发布元数据, 把每个构造器/方法/
//                      字段/属性/自由函数/注入对象烘焙成一个 ApiEntry:
//                      { apiId, SlotPlan[](参数槽位布局), Invoker, 返回形态 }。
//                      —— 这就是"由反射自动生成 C API"的运行时形态。
//    2. C thunk 集   : 固定 9 个 extern "C" 函数 cap_dispatch0..8
//                      (env, fn, s0..s7), 签名统一 "($iI...I)I"。WASM 侧把
//                      所有实参压成 i64 槽位(f64 位重解释、字符串 = (addr,len)
//                      两槽、对象 = i64 句柄), 宿主按 SlotPlan 把槽位还原成
//                      ValueRef → CallFrame → Invoker, 再把结果压回 i64。
//    3. 句柄表       : i64 句柄 → {TypeMeta*, ValueBox/裸存储, refcount}。
//                      owned/borrow 两种语义, cap_release 释放。
//    4. Zig 绑定     : 同一份 ApiEntry 表驱动文本生成, 写出 script/binding/
//                      capella.zig(类型/枚举/包装函数/apiId 常量)。宿主与
//                      脚本两侧由同一数据源保证 ABI 一致。
//
//  安全边界: 每个 C thunk 是异常隔离墙(infra 异常绝不跨 C 帧); 线性内存访问
//  全部先 wasm_runtime_validate_app_addr 再 addr_app_to_native; 脚本只能触达
//  白名单 API 表, 无法构造任意宿主指针。
// =============================================================================

#include <infra/reflect/Reflect.hpp>
#include <wasm_export.h>

#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace capella {

// extern "C" thunk 前置声明(WAMR 按符号名注册; 定义在类后)
extern "C" uint64_t cap_dispatch0(wasm_exec_env_t, uint32_t);
extern "C" uint64_t cap_dispatch1(wasm_exec_env_t, uint32_t, uint64_t);
extern "C" uint64_t cap_dispatch2(wasm_exec_env_t, uint32_t, uint64_t, uint64_t);
extern "C" uint64_t cap_dispatch3(wasm_exec_env_t, uint32_t, uint64_t, uint64_t, uint64_t);
extern "C" uint64_t cap_dispatch4(wasm_exec_env_t, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t);
extern "C" uint64_t cap_dispatch5(wasm_exec_env_t, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
extern "C" uint64_t cap_dispatch6(wasm_exec_env_t, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
extern "C" uint64_t cap_dispatch7(wasm_exec_env_t, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
extern "C" uint64_t cap_dispatch8(wasm_exec_env_t, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
extern "C" void cap_release(wasm_exec_env_t, uint64_t);
extern "C" uint64_t cap_error_copy(wasm_exec_env_t, uint64_t, uint64_t);
extern "C" void cap_log(wasm_exec_env_t, uint64_t, uint64_t);

using infra::Anchor;
using infra::CallFrame;
using infra::ConstructorMeta;
using infra::ETraitFlag;
using infra::ETypeKind;
using infra::EStorageKind;
using infra::FieldMeta;
using infra::hasTrait;
using infra::Invoker;
using infra::MethodMeta;
using infra::ModuleMeta;
using infra::OverloadGroup;
using infra::PropertyMeta;
using infra::ScratchFrame;
using infra::TypeMeta;
using infra::TypeRegistry;
using infra::TypeShape;
using infra::ValueBox;
using infra::ValueRef;

// ───────────────────────────── 形状辅助 ─────────────────────────────

namespace wh_detail {

inline const TypeMeta *leafOf(uint32_t Shape) {
    if (Shape == infra::GNoShape)
        return nullptr;
    const TypeShape &S = TypeRegistry::instance().shape(Shape);
    if (S.Kind == ETypeKind::UserClass || S.Kind == ETypeKind::Enum)
        return TypeRegistry::instance().findByHash(S.LeafHash);
    if (S.Pointee != infra::GNoShape)
        return leafOf(S.Pointee);
    return nullptr;
}

// 下钻 Reference/Pointer, 取"值形状"(字符串引用/指针 → String 类; 对象引用/指针 → UserClass)
inline uint32_t valueShape(uint32_t Shape) {
    while (Shape != infra::GNoShape) {
        const TypeShape &S = TypeRegistry::instance().shape(Shape);
        if (S.Kind == ETypeKind::Reference || S.Kind == ETypeKind::Pointer) {
            Shape = S.Pointee;
            continue;
        }
        break;
    }
    return Shape;
}

// 顶层形状类别(决定 ABI 槽位策略)
enum class AbiKind : uint8_t {
    Void, Scalar,      // Bool/Int/UInt/Float/Enum → i64 值槽
    String,            // String/StringView/CString → (addr,len) 两槽 / 出参缓冲
    Handle,            // UserClass/Pointer/Reference → i64 句柄槽
    Unsupported,       // SmartPointer/Optional/Container/Function(ABI 层跳过)
};

inline AbiKind abiKindOf(uint32_t Shape) {
    const uint32_t VS = valueShape(Shape);
    if (VS == infra::GNoShape)
        return AbiKind::Void;
    const TypeShape &S = TypeRegistry::instance().shape(VS);
    switch (S.Kind) {
        case ETypeKind::Void:      return AbiKind::Void;
        case ETypeKind::Bool:
        case ETypeKind::Int:
        case ETypeKind::UInt:
        case ETypeKind::Float:
        case ETypeKind::Enum:      return AbiKind::Scalar;
        case ETypeKind::String:
        case ETypeKind::StringView:
        case ETypeKind::CString:   return AbiKind::String;
        case ETypeKind::UserClass: return AbiKind::Handle;
        default:                   return AbiKind::Unsupported;
    }
}

inline uint64_t scalarToSlot(const TypeShape &S, const void *Data) {
    switch (S.Kind) {
        case ETypeKind::Bool:   return *static_cast<const bool *>(Data) ? 1 : 0;
        case ETypeKind::Int:
            switch (S.Width) {
                case 1:  return static_cast<uint64_t>(static_cast<int64_t>(*static_cast<const int8_t *>(Data)));
                case 2:  return static_cast<uint64_t>(static_cast<int64_t>(*static_cast<const int16_t *>(Data)));
                case 4:  return static_cast<uint64_t>(static_cast<int64_t>(*static_cast<const int32_t *>(Data)));
                default: return *static_cast<const uint64_t *>(Data);
            }
        case ETypeKind::UInt:
            switch (S.Width) {
                case 1:  return *static_cast<const uint8_t *>(Data);
                case 2:  return *static_cast<const uint16_t *>(Data);
                case 4:  return *static_cast<const uint32_t *>(Data);
                default: return *static_cast<const uint64_t *>(Data);
            }
        case ETypeKind::Float:
            if (S.Width == 4)
                return static_cast<uint64_t>(std::bit_cast<uint32_t>(*static_cast<const float *>(Data)));
            return std::bit_cast<uint64_t>(*static_cast<const double *>(Data));
        case ETypeKind::Enum: {
            const TypeMeta *M = TypeRegistry::instance().findByHash(S.LeafHash);
            if (M && M->Ops.ToUnderlying)
                return static_cast<uint64_t>(M->Ops.ToUnderlying(Data));
            return 0;
        }
        default: return 0;
    }
}

inline void slotToScalar(uint64_t Slot, const TypeShape &S, void *Storage) {
    std::memset(Storage, 0, 8);
    switch (S.Kind) {
        case ETypeKind::Bool:  *static_cast<bool *>(Storage) = Slot != 0; break;
        case ETypeKind::Int:
            switch (S.Width) {
                case 1:  *static_cast<int8_t *>(Storage)  = static_cast<int8_t>(Slot); break;
                case 2:  *static_cast<int16_t *>(Storage) = static_cast<int16_t>(Slot); break;
                case 4:  *static_cast<int32_t *>(Storage) = static_cast<int32_t>(Slot); break;
                default: *static_cast<int64_t *>(Storage) = static_cast<int64_t>(Slot); break;
            }
            break;
        case ETypeKind::UInt:
            switch (S.Width) {
                case 1:  *static_cast<uint8_t *>(Storage)  = static_cast<uint8_t>(Slot); break;
                case 2:  *static_cast<uint16_t *>(Storage) = static_cast<uint16_t>(Slot); break;
                case 4:  *static_cast<uint32_t *>(Storage) = static_cast<uint32_t>(Slot); break;
                default: *static_cast<uint64_t *>(Storage) = Slot; break;
            }
            break;
        case ETypeKind::Float:
            if (S.Width == 4)
                *static_cast<float *>(Storage) = std::bit_cast<float>(static_cast<uint32_t>(Slot));
            else
                *static_cast<double *>(Storage) = std::bit_cast<double>(Slot);
            break;
        case ETypeKind::Enum: {
            const TypeMeta *M = TypeRegistry::instance().findByHash(S.LeafHash);
            if (M && M->Ops.FromUnderlying)
                M->Ops.FromUnderlying(Storage, static_cast<int64_t>(Slot));
            break;
        }
        default: break;
    }
}

} // namespace wh_detail

// ───────────────────────────── 句柄表 ─────────────────────────────

class HandleTable {
public:
    static constexpr uint64_t Magic = 0xCA9E11Aull;

    struct Lookup {
        const TypeMeta *Meta = nullptr;
        void *Data = nullptr;
        EStorageKind Kind = EStorageKind::Value;
        Anchor KeepAlive;
        bool IsConst = false;
    };

private:
    struct HandleEntry {
        const TypeMeta *Meta = nullptr;
        ValueBox Box;
        void *OwnedMem = nullptr;
        uint32_t RefCount = 0;
    };

public:
    [[nodiscard]] uint64_t create(const TypeMeta *Meta, ValueBox &&Box) {
        std::scoped_lock Lock(Mutex);
        HandleEntry E;
        E.Meta = Meta;
        E.Box = std::move(Box);
        E.RefCount = 1;
        return store(std::move(E));
    }

    // 构造器路径: 接管已构造的裸存储(析构 + aligned delete)
    [[nodiscard]] uint64_t createRaw(const TypeMeta *Meta, void *Mem) {
        std::scoped_lock Lock(Mutex);
        HandleEntry E;
        E.Meta = Meta;
        E.OwnedMem = Mem;
        E.RefCount = 1;
        return store(std::move(E));
    }

    [[nodiscard]] Lookup lookup(uint64_t Id) const {
        std::scoped_lock Lock(Mutex);
        Lookup Out;
        if ((Id >> 32) != Magic)
            return Out;
        const uint32_t Slot = static_cast<uint32_t>(Id & 0xFFFFFFFFu);
        if (Slot == 0 || Slot > Entries.size() || Entries[Slot - 1].RefCount == 0)
            return Out;
        const HandleEntry &E = Entries[Slot - 1];
        Out.Meta = E.Meta;
        if (E.OwnedMem) {
            Out.Data = E.OwnedMem;
            Out.Kind = EStorageKind::Value;
        } else {
            Out.Data = const_cast<void *>(E.Box.raw());
            Out.Kind = E.Box.kind();
            Out.IsConst = E.Box.ref().IsConst;
            Out.KeepAlive = E.Box.anchor();
        }
        return Out;
    }

    void release(uint64_t Id) {
        std::scoped_lock Lock(Mutex);
        if ((Id >> 32) != Magic)
            return;
        const uint32_t Slot = static_cast<uint32_t>(Id & 0xFFFFFFFFu);
        if (Slot == 0 || Slot > Entries.size() || Entries[Slot - 1].RefCount == 0)
            return;
        HandleEntry &E = Entries[Slot - 1];
        if (--E.RefCount == 0) {
            if (E.OwnedMem) {
                if (E.Meta->Ops.Destroy)
                    E.Meta->Ops.Destroy(E.OwnedMem);
                ::operator delete(E.OwnedMem, std::align_val_t{E.Meta->Alignment});
                E.OwnedMem = nullptr;
            } else {
                E.Box.reset();
            }
            E.Meta = nullptr;
            FreeList.push_back(Slot - 1);
        }
    }

    [[nodiscard]] size_t aliveCount() const {
        std::scoped_lock Lock(Mutex);
        size_t N = 0;
        for (const HandleEntry &E : Entries)
            N += E.RefCount > 0;
        return N;
    }

private:
    [[nodiscard]] uint64_t store(HandleEntry &&E) {
        size_t Slot;
        if (!FreeList.empty()) {
            Slot = FreeList.back();
            FreeList.pop_back();
            Entries[Slot] = std::move(E);
        } else {
            Slot = Entries.size();
            Entries.push_back(std::move(E));
        }
        return (Magic << 32) | static_cast<uint32_t>(Slot + 1);
    }

    mutable std::mutex Mutex;
    std::vector<HandleEntry> Entries;
    std::vector<size_t> FreeList;
};

// ───────────────────────────── API 表 ─────────────────────────────

enum class ApiKind : uint8_t {
    Ctor, Method, Static, FieldGet, FieldSet, PropertyGet, PropertySet, Function, Global,
    OpsToString,   // TypeOps::ToString 自动桥接(operator<< / to_string)
    OpsEquals,     // TypeOps::Equals 自动桥接(operator==)
};

struct SlotPlan {
    char Kind = 'I';                       // 'I' 标量/句柄 | 'S' 字符串入参 | 'B' 出参缓冲
    uint32_t Shape = infra::GNoShape;
    const TypeMeta *Leaf = nullptr;
    bool Nullable = false;                 // Pointer 形状允许句柄 0
};

enum class RetKind : uint8_t { Void, Scalar, String, Handle };

struct ApiEntry {
    uint32_t Id = 0;
    std::string Name;                      // Zig 侧符号名(如 "Vec3_add")
    std::string Doc;
    ApiKind Kind = ApiKind::Function;
    const TypeMeta *Meta = nullptr;        // 所属类型 / 全局注入类型
    std::vector<SlotPlan> Slots;           // 实参槽(不含 fn)
    bool HasSelf = false;
    RetKind Ret = RetKind::Void;
    uint32_t RetShape = infra::GNoShape;
    const TypeMeta *RetLeaf = nullptr;
    Invoker Invoke = nullptr;
    const ConstructorMeta *Ctor = nullptr;
    const MethodMeta *Method = nullptr;
    const FieldMeta *Field = nullptr;
    const PropertyMeta *Property = nullptr;
    bool IsSetter = false;
    size_t GlobalIndex = 0;
    const ModuleMeta *OwnerModule = nullptr;   // Function 条目的归属模块(命名空间容器树用)
};

// 模块镜像: TypeRegistry 无公开模块遍历接口, REFLECT_MODULE 注册器把指针登记到这里
inline std::vector<const ModuleMeta *> &wasmHostRegisteredModules() {
    static std::vector<const ModuleMeta *> Modules;
    return Modules;
}

/**
 * @brief 反射 → WASM Host ABI 烘焙器(单例; bake 一次, 复用多次)
 */
class WasmHostABI {
public:
    static constexpr uint32_t MaxSlots = 8;

private:
    struct GlobalSlot {
        std::string Name;
        const TypeMeta *Meta = nullptr;
        void *Ptr = nullptr;
        Anchor KeepAlive;
    };

public:
    static WasmHostABI &current() {
        static WasmHostABI Instance;
        return Instance;
    }

    // ───────────────────────── 烘焙 ─────────────────────────

    std::string bake() {
        std::string Report;
        Apis.clear();
        SkippedWarnings.clear();

        for (const TypeMeta *Meta : TypeRegistry::instance().allTypes()) {
            if (Meta->Kind == ETypeKind::Enum)
                continue;
            const std::string TN = sanitizeName(Meta->Name);

            for (const ConstructorMeta &Ctor : Meta->Constructors) {
                std::string Name = TN + "_new";
                if (!Ctor.Name.empty())
                    Name += "_" + sanitizeName(Ctor.Name);
                bakeCallable(Name, Ctor.Params, Ctor.Invoke, infra::GNoShape,
                             ApiKind::Ctor, Meta, &Ctor, nullptr, nullptr, nullptr, false);
            }
            for (const OverloadGroup &Group : Meta->Methods) {
                const size_t N = Group.Overloads.size();
                for (size_t I = 0; I < N; ++I) {
                    const MethodMeta &M = Group.Overloads[I];
                    if (M.IsDeleted)
                        continue;
                    std::string Name = TN + "_" + sanitizeName(Group.Name);
                    if (N > 1 && I > 0)
                        Name += "_o" + std::to_string(I + 1);
                    bakeCallable(Name, M.Params, M.Invoke, M.ReturnShape,
                                 M.IsStatic ? ApiKind::Static : ApiKind::Method,
                                 Meta, nullptr, &M, nullptr, nullptr, false);
                }
            }
            for (const FieldMeta &F : Meta->Fields) {
                if (F.IsStatic)
                    continue;
                bakeField(Meta, TN, F);
            }
            for (const PropertyMeta &P : Meta->Properties)
                bakeProperty(Meta, TN, P);

            // TypeOps 自动桥接: operator== / operator<< 无需注册条目,
            // 按类型特征位自动生成 eq() / toString() 脚本 API
            if (hasTrait(Meta->Traits, ETraitFlag::HasEquals) && Meta->Ops.Equals)
                bakeOpsEquals(Meta, TN);
            if (hasTrait(Meta->Traits, ETraitFlag::HasToString) && Meta->Ops.ToString)
                bakeOpsToString(Meta, TN);
        }

        for (const ModuleMeta *Mod : wasmHostRegisteredModules()) {
            for (const OverloadGroup &Group : Mod->Functions) {
                const size_t N = Group.Overloads.size();
                for (size_t I = 0; I < N; ++I) {
                    const MethodMeta &M = Group.Overloads[I];
                    std::string Name = "fn_" + sanitizeName(Mod->Name) + "_" +
                                       sanitizeName(Group.Name);
                    if (N > 1 && I > 0)
                        Name += "_o" + std::to_string(I + 1);
                    bakeCallable(Name, M.Params, M.Invoke, M.ReturnShape,
                                 ApiKind::Function, nullptr, nullptr, &M, nullptr, nullptr,
                                 false, Mod);
                }
            }
        }

        // 注入的全局对象 → borrow 句柄 API
        for (size_t I = 0; I < Globals.size(); ++I) {
            const GlobalSlot &G = Globals[I];
            ApiEntry E;
            E.Id = static_cast<uint32_t>(Apis.size());
            E.Name = G.Name;
            E.Doc = "host-injected object: " +
                    (G.Meta ? G.Meta->Id.QualifiedName : "?");
            E.Kind = ApiKind::Global;
            E.Meta = G.Meta;
            E.Ret = RetKind::Handle;
            E.RetLeaf = G.Meta;
            E.RetShape = G.Meta ? G.Meta->SelfShape : infra::GNoShape;
            E.GlobalIndex = I;
            Apis.push_back(std::move(E));
        }

        buildNativeSymbols();
        ZigSource = generateZigSource();

        Report += "WasmHostABI baked " + std::to_string(Apis.size()) + " APIs";
        if (!SkippedWarnings.empty()) {
            Report += ", skipped " + std::to_string(SkippedWarnings.size()) + ":\n";
            for (const std::string &S : SkippedWarnings)
                Report += "  [skip] " + S + "\n";
        }
        return Report;
    }

    /** 注入宿主对象(脚本侧 borrow 句柄访问, 宿主保活); bake() 时并入 API 表 */
    void installGlobal(std::string Name, const TypeMeta *Meta, void *Ptr,
                       Anchor KeepAlive = {}) {
        Globals.push_back(GlobalSlot{sanitizeName(std::move(Name)), Meta, Ptr,
                                     std::move(KeepAlive)});
    }

    // ───────────────────────── 执行 ─────────────────────────

    uint64_t dispatch(wasm_exec_env_t Env, uint32_t Fn, const uint64_t *Slots, uint32_t N) {
        wasm_module_inst_t Inst = wasm_runtime_get_module_inst(Env);
        LastError.clear();
        try {
            if (Fn >= Apis.size()) {
                LastError = "invalid api id " + std::to_string(Fn);
                return 0;
            }
            const ApiEntry &Api = Apis[Fn];

            ScratchFrame Scratch;
            std::vector<ValueBox> TempStrings;
            std::deque<std::string_view> SVPool;
            std::vector<uint64_t> ScalarStorage;
            ScalarStorage.reserve(Api.Slots.size());
            std::vector<ValueRef> Args;
            Args.reserve(Api.Slots.size());

            size_t Cursor = 0;
            uint64_t SelfHandle = 0;
            char *OutBuf = nullptr;
            uint64_t OutCap = 0;

            if (Api.HasSelf) {
                if (N < Cursor + 1) { LastError = "missing self slot"; return 0; }
                SelfHandle = Slots[Cursor++];
            }

            for (const SlotPlan &Plan : Api.Slots) {
                if (N < Cursor + (Plan.Kind == 'B' ? 2 : Plan.Kind == 'S' ? 2 : 1)) {
                    LastError = "missing argument slot";
                    return 0;
                }
                if (Plan.Kind == 'S') {
                    const uint64_t Addr = Slots[Cursor++];
                    const uint64_t Len = Slots[Cursor++];
                    const char *Native = nullptr;
                    if (Len > 0) {
                        if (!wasm_runtime_validate_app_addr(Inst, Addr, Len) ||
                            !(Native = static_cast<const char *>(
                                  wasm_runtime_addr_app_to_native(Inst, Addr)))) {
                            LastError = "string argument out of linear memory bounds";
                            return 0;
                        }
                    } else {
                        Native = "";
                    }
                    const TypeShape &S =
                        TypeRegistry::instance().shape(wh_detail::valueShape(Plan.Shape));
                    if (S.Kind == ETypeKind::CString) {
                        Args.push_back(ValueRef{nullptr, const_cast<char *>(Native),
                                                false, EStorageKind::Borrow, {}});
                    } else if (S.Kind == ETypeKind::StringView) {
                        SVPool.push_back(std::string_view(Native, static_cast<size_t>(Len)));
                        Args.push_back(ValueRef{nullptr, &SVPool.back(), false,
                                                EStorageKind::Borrow, {}});
                    } else {
                        TempStrings.push_back(makeStringBox(Native, Len));
                        Args.push_back(TempStrings.back().ref());
                    }
                } else if (Plan.Kind == 'B') {
                    const uint64_t Buf = Slots[Cursor++];
                    OutCap = Slots[Cursor++];
                    OutBuf = nullptr;
                    if (Buf != 0 && OutCap != 0) {
                        if (!wasm_runtime_validate_app_addr(Inst, Buf, OutCap) ||
                            !(OutBuf = static_cast<char *>(
                                  wasm_runtime_addr_app_to_native(Inst, Buf)))) {
                            LastError = "output buffer out of linear memory bounds";
                            return 0;
                        }
                    }
                } else {
                    const uint64_t Slot = Slots[Cursor++];
                    const TypeShape &S =
                        TypeRegistry::instance().shape(wh_detail::valueShape(Plan.Shape));
                    if (S.Kind == ETypeKind::UserClass) {
                        if (Slot == 0 && Plan.Nullable) {
                            Args.push_back(ValueRef{Plan.Leaf, nullptr, false,
                                                    EStorageKind::Borrow, {}});
                            continue;
                        }
                        auto Look = Handles.lookup(Slot);
                        if (!Look.Data || (Plan.Leaf && Look.Meta != Plan.Leaf)) {
                            LastError = "invalid object handle for argument";
                            return 0;
                        }
                        Args.push_back(ValueRef{Look.Meta, Look.Data, Look.IsConst,
                                                Look.Kind, Look.KeepAlive});
                    } else {
                        ScalarStorage.push_back(0);
                        wh_detail::slotToScalar(Slot, S, &ScalarStorage.back());
                        Args.push_back(ValueRef{nullptr, &ScalarStorage.back(), false,
                                                EStorageKind::Borrow, {}});
                    }
                }
            }

            // —— 组装 CallFrame 并调用 ——
            CallFrame Frame;
            Frame.Args = Args;
            Frame.Scratch = &Scratch;
            ValueBox Result;
            if (Api.Ret != RetKind::Void)
                Frame.Result = &Result;

            switch (Api.Kind) {
                case ApiKind::Ctor: {
                    void *Mem = ::operator new(Api.Meta->Size,
                                               std::align_val_t{Api.Meta->Alignment});
                    Frame.Self = Mem;
                    try {
                        Api.Invoke(Frame);
                    } catch (...) {
                        ::operator delete(Mem, std::align_val_t{Api.Meta->Alignment});
                        throw;
                    }
                    return Handles.createRaw(Api.Meta, Mem);
                }
                case ApiKind::FieldGet: {
                    auto Look = selfLookup(SelfHandle, Api);
                    if (!Look.Data) return 0;
                    Api.Field->Access.Get(Look.Data, Result);
                    break;
                }
                case ApiKind::FieldSet: {
                    auto Look = selfLookup(SelfHandle, Api);
                    if (!Look.Data) return 0;
                    Api.Field->Access.Set(Look.Data, Args.empty() ? ValueRef{} : Args[0]);
                    break;
                }
                case ApiKind::OpsToString: {
                    auto Look = selfLookup(SelfHandle, Api);
                    if (!Look.Data) return 0;
                    auto *S = new std::string;
                    Api.Meta->Ops.ToString(Look.Data, *S);
                    Result.reset();
                    Result = ValueBox::adopt(nullptr, EStorageKind::Unique, S,
                                             +[](void *P) {
                                                 delete static_cast<std::string *>(P);
                                             });
                    break;
                }
                case ApiKind::OpsEquals: {
                    auto Look = selfLookup(SelfHandle, Api);
                    if (!Look.Data) return 0;
                    const void *Other = Args.empty() ? nullptr : Args[0].Data;
                    const bool R = Other != nullptr && Api.Meta->Ops.Equals(Look.Data, Other);
                    Result.assignTrivial(&R, sizeof(R));
                    break;
                }
                case ApiKind::Global: {
                    if (Api.GlobalIndex >= Globals.size() || !Globals[Api.GlobalIndex].Ptr) {
                        LastError = "global not installed";
                        return 0;
                    }
                    const GlobalSlot &G = Globals[Api.GlobalIndex];
                    return Handles.create(G.Meta,
                                          ValueBox::borrow(G.Meta, G.Ptr, false, G.KeepAlive));
                }
                case ApiKind::Method:
                case ApiKind::PropertyGet:
                case ApiKind::PropertySet:
                case ApiKind::Static:
                case ApiKind::Function:
                default: {
                    if (Api.HasSelf) {
                        auto Look = selfLookup(SelfHandle, Api);
                        if (!Look.Data) return 0;
                        Frame.Self = Look.Data;
                        Frame.SelfAnchor = Look.KeepAlive;
                    }
                    Api.Invoke(Frame);
                    break;
                }
            }

            return boxToSlot(Inst, Api, Result, OutBuf, OutCap);
        } catch (const std::exception &E) {
            LastError = std::string("C++ exception: ") + E.what();
            return 0;
        } catch (...) {
            LastError = "unknown C++ exception";
            return 0;
        }
    }

    [[nodiscard]] const std::string &lastError() const { return LastError; }
    // 非 const: WAMR 注册期会对符号表排序
    [[nodiscard]] std::vector<NativeSymbol> &nativeSymbols() { return Symbols; }
    [[nodiscard]] const std::vector<NativeSymbol> &nativeSymbols() const { return Symbols; }
    [[nodiscard]] const std::string &zigSource() const { return ZigSource; }
    [[nodiscard]] const std::vector<ApiEntry> &apis() const { return Apis; }
    [[nodiscard]] size_t aliveHandles() const { return Handles.aliveCount(); }
    void releaseHandle(uint64_t Handle) { Handles.release(Handle); }

private:
    // ── 烘焙辅助 ──

    void bakeCallable(const std::string &Name, const std::vector<infra::ParamMeta> &Params,
                      Invoker Invoke, uint32_t RetShape, ApiKind Kind, const TypeMeta *Meta,
                      const ConstructorMeta *Ctor, const MethodMeta *Method,
                      const FieldMeta *Field, const PropertyMeta *Property,
                      bool IsSetter, const ModuleMeta *OwnerModule = nullptr) {
        ApiEntry E;
        E.Id = static_cast<uint32_t>(Apis.size());
        E.Name = Name;
        E.Kind = Kind;
        E.Meta = Meta;
        E.Invoke = Invoke;
        E.Ctor = Ctor;
        E.Method = Method;
        E.Field = Field;
        E.Property = Property;
        E.IsSetter = IsSetter;
        E.OwnerModule = OwnerModule;
        E.HasSelf = (Kind == ApiKind::Method || Kind == ApiKind::PropertyGet ||
                     Kind == ApiKind::PropertySet);

        uint32_t Used = E.HasSelf ? 1 : 0;
        for (const infra::ParamMeta &P : Params) {
            const wh_detail::AbiKind AK = wh_detail::abiKindOf(P.Shape);
            if (AK == wh_detail::AbiKind::Unsupported) {
                SkippedWarnings.push_back(Name + " (unsupported param shape)");
                return;
            }
            if (AK == wh_detail::AbiKind::Void)
                continue;
            SlotPlan Plan;
            Plan.Shape = P.Shape;
            Plan.Leaf = wh_detail::leafOf(P.Shape);
            Plan.Nullable = P.Nullable;
            Plan.Kind = AK == wh_detail::AbiKind::String ? 'S' : 'I';
            Used += Plan.Kind == 'S' ? 2 : 1;
            E.Slots.push_back(Plan);
        }

        // 返回形态(构造器固定返回 owned 句柄)
        if (Kind == ApiKind::Ctor) {
            E.Ret = RetKind::Handle;
            E.RetLeaf = Meta;
            E.RetShape = Meta->SelfShape;
        } else {
            const wh_detail::AbiKind RA = wh_detail::abiKindOf(RetShape);
            if (RA == wh_detail::AbiKind::Unsupported) {
                SkippedWarnings.push_back(Name + " (unsupported return shape)");
                return;
            }
            switch (RA) {
                case wh_detail::AbiKind::Void:   E.Ret = RetKind::Void; break;
                case wh_detail::AbiKind::Scalar: E.Ret = RetKind::Scalar; break;
                case wh_detail::AbiKind::String:
                    E.Ret = RetKind::String;
                    E.Slots.push_back(SlotPlan{'B', infra::GNoShape, nullptr, false});
                    Used += 2;
                    break;
                case wh_detail::AbiKind::Handle:
                    E.Ret = RetKind::Handle;
                    E.RetLeaf = wh_detail::leafOf(RetShape);
                    break;
                default: break;
            }
            E.RetShape = RetShape;
        }
        if (Used > MaxSlots) {
            SkippedWarnings.push_back(Name + " (too many slots: " + std::to_string(Used) + ")");
            return;
        }
        E.Doc = describeApi(E);
        Apis.push_back(std::move(E));
    }

    void bakeField(const TypeMeta *Meta, const std::string &TN, const FieldMeta &F) {
        const wh_detail::AbiKind AK = wh_detail::abiKindOf(F.Shape);
        // get
        {
            ApiEntry E;
            E.Id = static_cast<uint32_t>(Apis.size());
            E.Name = TN + "_get_" + sanitizeName(F.Name);
            E.Kind = ApiKind::FieldGet;
            E.Meta = Meta;
            E.HasSelf = true;
            E.Field = &F;
            E.RetShape = F.Shape;
            E.RetLeaf = wh_detail::leafOf(F.Shape);
            switch (AK) {
                case wh_detail::AbiKind::Void:   E.Ret = RetKind::Void; break;
                case wh_detail::AbiKind::Scalar: E.Ret = RetKind::Scalar; break;
                case wh_detail::AbiKind::String:
                    E.Ret = RetKind::String;
                    E.Slots.push_back(SlotPlan{'B', infra::GNoShape, nullptr, false});
                    break;
                case wh_detail::AbiKind::Handle: E.Ret = RetKind::Handle; break;
                case wh_detail::AbiKind::Unsupported:
                    SkippedWarnings.push_back(E.Name + " (field shape unsupported)");
                    return;
            }
            E.Doc = "field read: " + TN + "." + F.Name;
            Apis.push_back(std::move(E));
        }
        // set
        if (!F.IsConst) {
            if (AK == wh_detail::AbiKind::Unsupported) {
                SkippedWarnings.push_back(TN + "_set_" + sanitizeName(F.Name) +
                                          " (field shape unsupported)");
                return;
            }
            ApiEntry E;
            E.Id = static_cast<uint32_t>(Apis.size());
            E.Name = TN + "_set_" + sanitizeName(F.Name);
            E.Kind = ApiKind::FieldSet;
            E.Meta = Meta;
            E.HasSelf = true;
            E.Field = &F;
            E.Ret = RetKind::Void;
            SlotPlan Plan;
            Plan.Shape = F.Shape;
            Plan.Leaf = wh_detail::leafOf(F.Shape);
            Plan.Kind = AK == wh_detail::AbiKind::String ? 'S' : 'I';
            E.Slots.push_back(Plan);
            E.Doc = "field write: " + TN + "." + F.Name;
            Apis.push_back(std::move(E));
        }
    }

    void bakeProperty(const TypeMeta *Meta, const std::string &TN, const PropertyMeta &P) {
        if (P.GetterGroup < Meta->Methods.size()) {
            const MethodMeta &M = Meta->Methods[P.GetterGroup].Overloads[0];
            bakeCallable(TN + "_get_" + sanitizeName(P.Name), M.Params, M.Invoke,
                         M.ReturnShape, ApiKind::PropertyGet, Meta, nullptr, &M, nullptr, &P,
                         false);
        }
        if (P.HasSetter && P.SetterGroup < Meta->Methods.size()) {
            const MethodMeta &M = Meta->Methods[P.SetterGroup].Overloads[0];
            bakeCallable(TN + "_set_" + sanitizeName(P.Name), M.Params, M.Invoke,
                         M.ReturnShape, ApiKind::PropertySet, Meta, nullptr, &M, nullptr, &P,
                         true);
        }
    }

    // ── TypeOps 自动桥接条目(operator== / operator<< 无需注册, 按特征位合成) ──

    void bakeOpsEquals(const TypeMeta *Meta, const std::string &TN) {
        ApiEntry E;
        E.Id = static_cast<uint32_t>(Apis.size());
        E.Name = TN + "_eq";
        E.Kind = ApiKind::OpsEquals;
        E.Meta = Meta;
        E.HasSelf = true;
        E.Ret = RetKind::Scalar;
        E.RetShape = TypeRegistry::instance().internShape(infra::impl::GShapeNodeOf<bool>);
        SlotPlan Other;
        Other.Kind = 'I';
        Other.Shape = Meta->SelfShape;
        Other.Leaf = Meta;
        E.Slots.push_back(Other);
        E.Doc = "operator== (TypeOps::Equals 自动桥接, 无需注册条目)";
        Apis.push_back(std::move(E));
    }

    void bakeOpsToString(const TypeMeta *Meta, const std::string &TN) {
        ApiEntry E;
        E.Id = static_cast<uint32_t>(Apis.size());
        E.Name = TN + "_toString";
        E.Kind = ApiKind::OpsToString;
        E.Meta = Meta;
        E.HasSelf = true;
        E.Ret = RetKind::String;
        E.RetShape =
            TypeRegistry::instance().internShape(infra::impl::GShapeNodeOf<std::string>);
        E.Slots.push_back(SlotPlan{'B', infra::GNoShape, nullptr, false});  // 出参缓冲
        E.Doc = "operator<< / to_string (TypeOps::ToString 自动桥接, 无需注册条目)";
        Apis.push_back(std::move(E));
    }

    [[nodiscard]] std::string describeApi(const ApiEntry &E) const {
        std::ostringstream S;
        S << E.Name << "(";
        bool First = true;
        if (E.HasSelf) { S << "self"; First = false; }
        for (const SlotPlan &P : E.Slots) {
            if (!First) S << ", ";
            S << (P.Kind == 'S' ? "str" : P.Kind == 'B' ? "outbuf" : "arg");
            First = false;
        }
        S << ")";
        return S.str();
    }

    // ── 执行辅助 ──

    [[nodiscard]] HandleTable::Lookup selfLookup(uint64_t SelfHandle, const ApiEntry &Api) {
        auto Look = Handles.lookup(SelfHandle);
        if (!Look.Data || !Api.Meta || Look.Meta != Api.Meta) {
            LastError = "invalid self handle for " + Api.Name;
            return {};
        }
        return Look;
    }

    [[nodiscard]] static ValueBox makeStringBox(const char *Data, uint64_t Len) {
        auto *S = new std::string(Data, static_cast<size_t>(Len));
        return ValueBox::adopt(nullptr, EStorageKind::Unique, S,
                               +[](void *P) { delete static_cast<std::string *>(P); });
    }

    uint64_t boxToSlot(wasm_module_inst_t Inst, const ApiEntry &Api, ValueBox &Result,
                       char *OutBuf, uint64_t OutCap) {
        switch (Api.Ret) {
            case RetKind::Void:
                return 0;
            case RetKind::Scalar: {
                const TypeShape &S =
                    TypeRegistry::instance().shape(wh_detail::valueShape(Api.RetShape));
                return wh_detail::scalarToSlot(S, Result.raw());
            }
            case RetKind::String: {
                if (!Result.hasValue())
                    return 0;
                const TypeShape &S =
                    TypeRegistry::instance().shape(wh_detail::valueShape(Api.RetShape));
                const void *Data = Result.raw();
                std::string_view Text;
                if (S.Kind == ETypeKind::String) {
                    Text = *static_cast<const std::string *>(Data);
                } else if (S.Kind == ETypeKind::StringView) {
                    const auto *SV = static_cast<const std::string_view *>(Data);
                    Text = SV ? *SV : std::string_view{};
                } else {
                    const char *C = static_cast<const char *>(Data);
                    Text = C ? std::string_view(C) : std::string_view{};
                }
                if (!OutBuf)
                    return static_cast<uint64_t>(-static_cast<int64_t>(Text.size()));
                if (OutCap < Text.size())
                    return static_cast<uint64_t>(-static_cast<int64_t>(Text.size()));
                std::memcpy(OutBuf, Text.data(), Text.size());
                return static_cast<uint64_t>(Text.size());
            }
            case RetKind::Handle:
            default: {
                if (!Result.hasValue())
                    return 0;
                if (Result.kind() == EStorageKind::Borrow) {
                    const bool IsConst = Result.ref().IsConst;
                    void *Data = Result.raw();
                    Anchor KeepAlive = Result.anchor();
                    return Handles.create(Api.RetLeaf,
                                          ValueBox::borrow(Api.RetLeaf, Data, IsConst,
                                                           std::move(KeepAlive)));
                }
                return Handles.create(Api.RetLeaf, std::move(Result));
            }
        }
    }

    // ── native 符号 ──

    [[nodiscard]] static void *toVoidPtr(auto Fn) {
        void *P = nullptr;
        std::memcpy(&P, &Fn, sizeof(P));
        return P;
    }

    void buildNativeSymbols() {
        Symbols.clear();
        Signatures.clear();
        auto Add = [&](const char *Name, void *Fn, const char *Sig) {
            Signatures.push_back(Sig);
            Symbols.push_back(NativeSymbol{Name, Fn, Signatures.back().c_str(), nullptr});
        };
        Add("cap_dispatch0", toVoidPtr(&cap_dispatch0), "(i)I");
        Add("cap_dispatch1", toVoidPtr(&cap_dispatch1), "(iI)I");
        Add("cap_dispatch2", toVoidPtr(&cap_dispatch2), "(iII)I");
        Add("cap_dispatch3", toVoidPtr(&cap_dispatch3), "(iIII)I");
        Add("cap_dispatch4", toVoidPtr(&cap_dispatch4), "(iIIII)I");
        Add("cap_dispatch5", toVoidPtr(&cap_dispatch5), "(iIIIII)I");
        Add("cap_dispatch6", toVoidPtr(&cap_dispatch6), "(iIIIIII)I");
        Add("cap_dispatch7", toVoidPtr(&cap_dispatch7), "(iIIIIIII)I");
        Add("cap_dispatch8", toVoidPtr(&cap_dispatch8), "(iIIIIIIII)I");
        Add("cap_release", toVoidPtr(&cap_release), "(I)");
        Add("cap_error_copy", toVoidPtr(&cap_error_copy), "(II)I");
        Add("cap_log", toVoidPtr(&cap_log), "(II)");
    }

    // ── Zig 绑定文本生成(v2: C++ namespace → Zig 容器树, 见设计文档"两层架构") ──
    // 底层(infra::reflect)只负责如实保存 C++ 语义(命名空间逐层/属性手动通道);
    // 上层(本生成器)负责把命名空间语义退化为 Zig 结构体语义。

    static constexpr std::string_view RootNs = "capella";  // 生成时剥离的根命名空间段

    struct ZigGenCtx {
        std::map<std::string, size_t> TypeShortCount;   // 短名 → 出现次数(唯一才生成兼容别名)
        std::map<std::string, size_t> ModShortCount;
    };

    // 命名空间段 → Zig 容器路径段(剥离根命名空间段)
    [[nodiscard]] static std::vector<std::string> nsPathOf(const std::vector<std::string> &Ns) {
        std::vector<std::string> P;
        for (const std::string &S : Ns) {
            if (P.empty() && S == RootNs)
                continue;
            P.push_back(sanitizeName(S));
        }
        return P;
    }

    [[nodiscard]] std::string zigTypePath(const TypeMeta *M) const {
        std::string P;
        for (const std::string &S : nsPathOf(M->Namespaces))
            P += S + ".";
        P += sanitizeName(M->Name);
        return P;
    }

    [[nodiscard]] std::string zigModulePath(const ModuleMeta *M) const {
        std::string P;
        for (const std::string &S : nsPathOf(M->Namespaces))
            P += S + ".";
        P += sanitizeName(M->Name);
        return P;
    }

    // 类型引用表达式: 兼容层(顶层)用短名/全路径; 容器内自身用 "@This()", 其余全路径
    [[nodiscard]] std::string zigRefExpr(const TypeMeta *M, const TypeMeta *SelfMeta,
                                         bool UseShortRefs, const ZigGenCtx &Ctx) const {
        if (!M)
            return "i64";
        const std::string SN = sanitizeName(M->Name);
        if (UseShortRefs) {
            const auto It = Ctx.TypeShortCount.find(SN);
            if (It != Ctx.TypeShortCount.end() && It->second == 1)
                return SN;
            return zigTypePath(M);
        }
        if (M == SelfMeta)
            return "@This()";
        return zigTypePath(M);
    }

    // ApiEntry → 容器内方法名
    [[nodiscard]] std::string innerNameOf(const ApiEntry &E, const std::string &TN) const {
        switch (E.Kind) {
            case ApiKind::Ctor:
                return E.Ctor && !E.Ctor->Name.empty()
                           ? "new_" + sanitizeName(E.Ctor->Name)
                           : "new";
            case ApiKind::FieldGet:
                return sanitizeName(E.Field->Name);
            case ApiKind::FieldSet:
                return "set" + capitalize(sanitizeName(E.Field->Name));
            case ApiKind::PropertyGet:
                return "get_" + sanitizeName(E.Property->Name);   // 与方法命名空间错开
            case ApiKind::PropertySet:
                return "set_" + sanitizeName(E.Property->Name);   // (顶层兼容名 Entity_get_health 不变)
            case ApiKind::Method:
            case ApiKind::Static:
                return E.Name.substr(TN.size() + 1);   // "Vec3_add" → "add"
            case ApiKind::OpsToString:
                return "toString";
            case ApiKind::OpsEquals:
                return "eq";
            case ApiKind::Function: {
                const std::string Prefix =
                    E.OwnerModule ? "fn_" + sanitizeName(E.OwnerModule->Name) + "_" : "fn_";
                return E.Name.substr(Prefix.size());
            }
            default:
                return E.Name;
        }
    }

    // 形状 → Zig 类型名(自身类型 → "@This()"; 兼容层用短名, 否则全路径)
    [[nodiscard]] std::string zigTypeName(uint32_t Shape, const TypeMeta *SelfMeta,
                                          bool UseShortRefs, const ZigGenCtx &Ctx) const {
        const uint32_t VS = wh_detail::valueShape(Shape);
        const TypeShape &S = TypeRegistry::instance().shape(VS);
        switch (S.Kind) {
            case ETypeKind::Bool:   return "bool";
            case ETypeKind::Int:
                switch (S.Width) {
                    case 1: return "i8"; case 2: return "i16";
                    case 4: return "i32"; default: return "i64";
                }
            case ETypeKind::UInt:
                switch (S.Width) {
                    case 1: return "u8"; case 2: return "u16";
                    case 4: return "u32"; default: return "u64";
                }
            case ETypeKind::Float:  return S.Width == 4 ? "f32" : "f64";
            case ETypeKind::Enum: {
                const TypeMeta *M = TypeRegistry::instance().findByHash(S.LeafHash);
                return zigRefExpr(M, SelfMeta, UseShortRefs, Ctx);
            }
            case ETypeKind::String:
            case ETypeKind::StringView:
            case ETypeKind::CString:
                return "[]const u8";
            default: {
                const TypeMeta *M = TypeRegistry::instance().findByHash(S.LeafHash);
                return M ? zigRefExpr(M, SelfMeta, UseShortRefs, Ctx) : "i64";
            }
        }
    }

    // Zig 实参表达式 → i64 槽表达式
    [[nodiscard]] std::string zigArgToSlot(uint32_t Shape, const std::string &Expr) const {
        const TypeShape &S = TypeRegistry::instance().shape(wh_detail::valueShape(Shape));
        switch (S.Kind) {
            case ETypeKind::Bool:   return "@intFromBool(" + Expr + ")";
            case ETypeKind::Int:
                return S.Width == 8 ? Expr : "@as(i64, " + Expr + ")";
            case ETypeKind::UInt:
                return S.Width == 8 ? "@bitCast(" + Expr + ")" : "@as(i64, " + Expr + ")";
            case ETypeKind::Float:
                return S.Width == 4
                           ? "@as(i64, @as(u32, @bitCast(" + Expr + ")))"
                           : "@bitCast(" + Expr + ")";
            case ETypeKind::Enum:   return "@as(i64, @intFromEnum(" + Expr + "))";
            default:                return Expr + ".handle";
        }
    }

    // i64 槽表达式 → Zig 结果表达式
    // 注: Zig 0.17 的 @truncate 只接受无符号源, 经 @as(u64, @bitCast(v)) 中介
    [[nodiscard]] std::string zigSlotToVal(uint32_t Shape, const std::string &Expr) const {
        const TypeShape &S = TypeRegistry::instance().shape(wh_detail::valueShape(Shape));
        switch (S.Kind) {
            case ETypeKind::Bool:   return "(" + Expr + " != 0)";
            case ETypeKind::Int:
                switch (S.Width) {
                    case 1:  return "@as(i8, @bitCast(@as(u8, @truncate(@as(u64, @bitCast(" + Expr + "))))))";
                    case 2:  return "@as(i16, @bitCast(@as(u16, @truncate(@as(u64, @bitCast(" + Expr + "))))))";
                    case 4:  return "@as(i32, @bitCast(@as(u32, @truncate(@as(u64, @bitCast(" + Expr + "))))))";
                    default: return Expr;
                }
            case ETypeKind::UInt:
                switch (S.Width) {
                    case 1:  return "@as(u8, @truncate(@as(u64, @bitCast(" + Expr + "))))";
                    case 2:  return "@as(u16, @truncate(@as(u64, @bitCast(" + Expr + "))))";
                    case 4:  return "@as(u32, @truncate(@as(u64, @bitCast(" + Expr + "))))";
                    default: return "@bitCast(" + Expr + ")";
                }
            case ETypeKind::Float:
                return S.Width == 4
                           ? "@bitCast(@as(u32, @truncate(@as(u64, @bitCast(" + Expr + ")))))"
                           : "@bitCast(" + Expr + ")";
            case ETypeKind::Enum:   return "@enumFromInt(" + Expr + ")";
            default:                return ".{ .handle = " + Expr + " }";
        }
    }

    [[nodiscard]] std::string generateZigSource() {   // 非 const: 路径碰撞告警进 SkippedWarnings
        const TypeRegistry &R = TypeRegistry::instance();
        ZigGenCtx Ctx;
        for (const TypeMeta *M : R.allTypes()) {
            if (M->Kind == ETypeKind::Enum || M->Kind == ETypeKind::UserClass)
                ++Ctx.TypeShortCount[sanitizeName(M->Name)];
        }
        for (const ModuleMeta *M : wasmHostRegisteredModules())
            ++Ctx.ModShortCount[sanitizeName(M->Name)];

        std::string Z;
        auto L = [&Z](const std::string &Line) { Z += Line + "\n"; };

        L("//! Capella host ABI bindings —— 由 WasmHostABI::bake() 自动生成, 请勿手工修改。");
        L("//! apiId 常量与宿主烘焙顺序严格一致; 每次宿主启动会重写本文件。");
        L("const std = @import(\"std\");");
        L("");
        L("// ── 原始 C thunk (wasm import, 模块 env) ──");
        for (uint32_t N = 0; N <= MaxSlots; ++N) {
            std::string Sig = "extern fn cap_dispatch" + std::to_string(N) + "(api: u32";
            for (uint32_t I = 0; I < N; ++I)
                Sig += ", a" + std::to_string(I) + ": i64";
            Sig += ") i64;";
            L(Sig);
        }
        L("extern fn cap_release(h: i64) void;");
        L("extern fn cap_error_copy(buf: i64, cap: i64) i64;");
        L("extern fn cap_log(addr: i64, len: i64) void;");
        L("");
        L("// ── guest 分配器(字符串返回值 / 错误拷贝缓冲; 脚本内可 reset) ──");
        L("var backing_buf: [262144]u8 = undefined;");
        L("var backing_fba = std.heap.FixedBufferAllocator.init(&backing_buf);");
        L("pub fn allocator() std.mem.Allocator { return backing_fba.allocator(); }");
        L("pub fn resetAllocator() void { backing_fba.reset(); }");
        L("");
        L("// ── 辅助 ──");
        L("pub fn log(s: []const u8) void {");
        L("    _ = cap_log(@as(i64, @intFromPtr(s.ptr)), @as(i64, @intCast(s.len)));");
        L("}");
        L("");
        L("pub fn lastError() []const u8 {");
        L("    const n0 = cap_error_copy(0, 0);");
        L("    if (n0 >= 0) return \"\";");
        L("    const needed: usize = @intCast(-n0);");
        L("    const buf = allocator().alloc(u8, needed) catch return \"[oom]\";");
        L("    const got = cap_error_copy(@as(i64, @intFromPtr(buf.ptr)), @as(i64, @intCast(buf.len)));");
        L("    return buf[0..@intCast(if (got < 0) -got else got)];");
        L("}");
        L("");

        // ── 命名空间容器树(C++ namespace → Zig 结构体语义; 见设计文档"两层架构") ──
        struct Leaf {
            const TypeMeta *Meta = nullptr;
            const ModuleMeta *Mod = nullptr;
            bool IsEnum = false;
            bool IsModule = false;
        };
        struct Node {
            std::map<std::string, Node> Children;
            std::unique_ptr<Leaf> Leaf;
        };
        Node Root;
        std::set<std::string> UsedPaths;
        auto Insert = [&](const std::vector<std::string> &Path, Leaf Lf,
                          std::string_view Qualified) {
            std::string Key;
            for (const std::string &S : Path) {
                if (!Key.empty())
                    Key += ".";
                Key += S;
            }
            if (!UsedPaths.insert(Key).second) {
                SkippedWarnings.push_back("zig 路径碰撞: " + Key + " (" +
                                          std::string{Qualified} + "), 已跳过重复项");
                return;
            }
            Node *N = &Root;
            for (const std::string &S : Path)
                N = &N->Children[S];
            N->Leaf = std::make_unique<Leaf>(std::move(Lf));
        };
        for (const TypeMeta *M : R.allTypes()) {
            if (M->Kind != ETypeKind::UserClass && M->Kind != ETypeKind::Enum)
                continue;
            auto Path = nsPathOf(M->Namespaces);
            Path.push_back(sanitizeName(M->Name));
            Insert(Path, Leaf{M, nullptr, M->Kind == ETypeKind::Enum, false},
                   M->Id.QualifiedName);
        }
        for (const ModuleMeta *M : wasmHostRegisteredModules()) {
            auto Path = nsPathOf(M->Namespaces);
            Path.push_back(sanitizeName(M->Name));
            std::string Qualified;
            for (const std::string &S : M->Namespaces)
                Qualified += S + "::";
            Qualified += M->Name;
            Insert(Path, Leaf{nullptr, M, false, true}, Qualified);
        }

        L("// ── 命名空间容器树(C++ namespace 退化为 Zig 结构体语义) ──");
        std::function<void(const Node &, int)> EmitNode;
        EmitNode = [&](const Node &N, int Depth) {
            const std::string Ind(static_cast<size_t>(Depth) * 4, ' ');
            for (const auto &[Name, Child] : N.Children) {
                if (Child.Leaf) {
                    const Leaf &Lf = *Child.Leaf;
                    if (Lf.IsModule) {
                        emitModuleLeaf(Z, Ind, Name, Lf.Mod, Ctx);
                    } else if (Lf.IsEnum) {
                        Z += Ind + "pub const " + Name + " = enum(i64) {\n";
                        for (const infra::EnumValueMeta &V : Lf.Meta->Enumerators)
                            Z += Ind + "    " + sanitizeName(V.Name) + " = " +
                                 std::to_string(V.Value) + ",\n";
                        Z += Ind + "};\n";
                    } else {
                        emitTypeLeaf(Z, Ind, Name, Lf.Meta, Ctx);
                    }
                } else {
                    Z += Ind + "pub const " + Name + " = struct {\n";
                    EmitNode(Child, Depth + 1);
                    Z += Ind + "};\n";
                }
            }
        };
        EmitNode(Root, 0);
        L("");

        // ── 唯一短名兼容层(重名类型/模块不生成, 请使用全路径) ──
        L("// ── 唯一短名兼容层: 短名全局唯一时生成别名与旧式包装函数 ──");
        for (const TypeMeta *M : R.allTypes()) {
            if (M->Kind != ETypeKind::UserClass && M->Kind != ETypeKind::Enum)
                continue;
            const std::string SN = sanitizeName(M->Name);
            if (Ctx.TypeShortCount[SN] != 1)
                continue;
            L("pub const " + SN + " = " + zigTypePath(M) + ";");
        }
        L("");
        for (const TypeMeta *M : R.allTypes()) {
            if (M->Kind != ETypeKind::UserClass)
                continue;
            const std::string SN = sanitizeName(M->Name);
            if (Ctx.TypeShortCount[SN] != 1)
                continue;
            for (const ApiEntry &E : Apis) {
                if (E.Meta != M || E.Kind == ApiKind::Global)
                    continue;
                const std::string Inner = innerNameOf(E, SN);
                emitEntryFunction(Z, E, Ctx, "", E.Name, SN, true, M,
                                  zigTypePath(M) + "." + Inner);
            }
        }
        for (const ModuleMeta *M : wasmHostRegisteredModules()) {
            const std::string MSN = sanitizeName(M->Name);
            if (Ctx.ModShortCount[MSN] != 1)
                continue;
            for (const ApiEntry &E : Apis) {
                if (E.OwnerModule != M)
                    continue;
                const std::string Inner = innerNameOf(E, "");
                emitEntryFunction(Z, E, Ctx, "", E.Name, "", true, nullptr,
                                  zigModulePath(M) + "." + Inner);
            }
        }

        // ── 宿主注入对象(顶层: 无命名空间归属) ──
        L("");
        L("// ── 宿主注入对象 ──");
        for (const ApiEntry &E : Apis) {
            if (E.Kind != ApiKind::Global)
                continue;
            L("// " + E.Doc);
            L("pub const api_" + E.Name + ": u32 = " + std::to_string(E.Id) + ";");
            L("pub fn " + E.Name + "() " + zigTypePath(E.RetLeaf) + " {");
            L("    return .{ .handle = cap_dispatch0(api_" + E.Name + ") };");
            L("}");
            L("");
        }
        return Z;
    }

    // ── 生成辅助: 单个 API 的函数体(容器内直调 / 顶层兼容转发) ──
    void emitEntryFunction(std::string &Z, const ApiEntry &E, const ZigGenCtx &Ctx,
                           const std::string &Ind, const std::string &FnName,
                           const std::string &SelfTyExpr, bool UseShortRefs,
                           const TypeMeta *SelfMeta, const std::string &FwdPrefix) const {
        std::vector<std::pair<std::string, std::string>> ParamList;
        size_t Pi = 0;
        if (E.HasSelf) {
            ParamList.emplace_back("self", SelfTyExpr);
            ++Pi;   // 参数编号与槽位编号一致(self 占 0 号)
        }
        for (const SlotPlan &P : E.Slots) {
            if (P.Kind == 'B')
                continue;
            ParamList.emplace_back("p" + std::to_string(Pi++),
                                   zigTypeName(P.Shape, SelfMeta, UseShortRefs, Ctx));
        }
        std::string Params;
        for (size_t I = 0; I < ParamList.size(); ++I)
            Params += (I ? ", " : "") + ParamList[I].first + ": " + ParamList[I].second;

        std::string RetTy = "void";
        if (E.Ret == RetKind::Scalar)
            RetTy = zigTypeName(E.RetShape, SelfMeta, UseShortRefs, Ctx);
        else if (E.Ret == RetKind::Handle)
            RetTy = zigRefExpr(E.RetLeaf, SelfMeta, UseShortRefs, Ctx);
        else if (E.Ret == RetKind::String)
            RetTy = "[]const u8";

        Z += Ind + "pub fn " + FnName + "(" + Params + ") " + RetTy + " {\n";

        std::string Args;
        for (size_t I = 0; I < ParamList.size(); ++I)
            Args += (I ? ", " : "") + ParamList[I].first;

        if (!FwdPrefix.empty()) {
            // 兼容层: 一行转发到容器内实现(FwdPrefix = 完整目标路径, 已含内名)
            if (E.Ret == RetKind::Void)
                Z += Ind + "    _ = " + FwdPrefix + "(" + Args + ");\n";
            else
                Z += Ind + "    return " + FwdPrefix + "(" + Args + ");\n";
            Z += Ind + "}\n";
        } else {
            // 容器内直调: 槽位表达式 + 分派
            std::vector<std::string> SlotExprs;
            size_t PIdx = 0;
            if (E.HasSelf) {
                SlotExprs.push_back("self.handle");
                ++PIdx;
            }
            for (const SlotPlan &P : E.Slots) {
                if (P.Kind == 'B')
                    continue;
                const std::string Expr = "p" + std::to_string(PIdx++);
                if (P.Kind == 'S') {
                    SlotExprs.push_back("@as(i64, @intFromPtr(" + Expr + ".ptr))");
                    SlotExprs.push_back("@as(i64, @intCast(" + Expr + ".len))");
                } else {
                    SlotExprs.push_back(zigArgToSlot(P.Shape, Expr));
                }
            }
            std::string CallHead = "cap_dispatch" +
                std::to_string(SlotExprs.size() + (E.Ret == RetKind::String ? 2 : 0)) +
                "(api_" + FnName;
            for (const std::string &Sx : SlotExprs)
                CallHead += ", " + Sx;

            if (E.Ret == RetKind::String) {
                // 两段式: 第一次 buf=0,cap=0 查长度; 第二次写入
                Z += Ind + "    const n0 = " + CallHead + ", 0, 0);\n";
                Z += Ind + "    if (n0 >= 0) return \"\";\n";
                Z += Ind + "    const needed: usize = @intCast(-n0);\n";
                Z += Ind + "    const buf = allocator().alloc(u8, needed) catch @panic(\"capella: allocator exhausted\");\n";
                Z += Ind + "    const got = " + CallHead + ", @as(i64, @intFromPtr(buf.ptr)), @as(i64, @intCast(buf.len)));\n";
                Z += Ind + "    return buf[0..@intCast(if (got < 0) -got else got)];\n";
            } else if (E.Ret == RetKind::Void) {
                Z += Ind + "    _ = " + CallHead + ");\n";
            } else if (E.Ret == RetKind::Scalar) {
                Z += Ind + "    return " + zigSlotToVal(E.RetShape, CallHead + ")") + ";\n";
            } else {
                Z += Ind + "    return " + zigSlotToVal(E.RetShape, CallHead + ")") + ";\n";
            }
            Z += Ind + "}\n";
        }

        // 默认参数重载: 反射 DefaultLiteral → _default 版本(仅标量默认值)
        if (E.Method && !E.Method->Params.empty() &&
            E.Method->Params.back().HasDefault && !ParamList.empty()) {
            const infra::ParamMeta &Last = E.Method->Params.back();
            const TypeShape &DS =
                TypeRegistry::instance().shape(wh_detail::valueShape(Last.Shape));
            std::string Def;
            const bool ScalarDefault =
                DS.Kind == ETypeKind::Bool || DS.Kind == ETypeKind::Int ||
                DS.Kind == ETypeKind::UInt || DS.Kind == ETypeKind::Float ||
                DS.Kind == ETypeKind::Enum;
            if (ScalarDefault) {
                if (const int64_t *V = std::get_if<int64_t>(&Last.DefaultLiteral)) {
                    Def = DS.Kind == ETypeKind::Enum
                              ? "@enumFromInt(" + std::to_string(*V) + ")"
                              : std::to_string(*V);
                } else if (const double *V = std::get_if<double>(&Last.DefaultLiteral)) {
                    Def = std::to_string(*V);
                } else if (const bool *V = std::get_if<bool>(&Last.DefaultLiteral)) {
                    Def = *V ? "true" : "false";
                }
            }
            if (!Def.empty() && !ParamList.empty()) {
                std::string DParams;
                for (size_t I = 0; I + 1 < ParamList.size(); ++I)
                    DParams += (I ? ", " : "") + ParamList[I].first + ": " +
                               ParamList[I].second;
                Z += Ind + "pub fn " + FnName + "_default(" + DParams + ") " + RetTy + " {\n";
                std::string CallArgs;
                for (size_t I = 0; I + 1 < ParamList.size(); ++I)
                    CallArgs += (I ? ", " : "") + ParamList[I].first;
                Z += Ind + "    return " + FnName + "(" + CallArgs +
                     (CallArgs.empty() ? "" : ", ") + Def + ");\n";
                Z += Ind + "}\n";
            }
        }
    }

    // 类型叶子: struct { handle, release, api 常量, 方法 }
    void emitTypeLeaf(std::string &Z, const std::string &Ind, const std::string &Name,
                      const TypeMeta *Meta, const ZigGenCtx &Ctx) const {
        const std::string TN = sanitizeName(Meta->Name);
        Z += Ind + "pub const " + Name + " = struct {\n";
        Z += Ind + "    handle: i64,\n";
        Z += Ind + "\n";
        Z += Ind + "    /// 释放句柄(owned: 析构宿主对象; borrow: 释放保活锚)\n";
        Z += Ind + "    pub fn release(self: *@This()) void {\n";
        Z += Ind + "        if (self.handle != 0) {\n";
        Z += Ind + "            cap_release(self.handle);\n";
        Z += Ind + "            self.handle = 0;\n";
        Z += Ind + "        }\n";
        Z += Ind + "    }\n";
        for (const ApiEntry &E : Apis) {
            if (E.Meta != Meta || E.Kind == ApiKind::Global)
                continue;
            const std::string Inner = innerNameOf(E, TN);
            Z += Ind + "\n";
            Z += Ind + "    // " + E.Doc + "\n";
            Z += Ind + "    pub const api_" + Inner + ": u32 = " + std::to_string(E.Id) + ";\n";
            emitEntryFunction(Z, E, Ctx, Ind + "    ", Inner, "@This()", false, Meta, "");
        }
        Z += Ind + "};\n";
    }

    // 模块叶子: struct { api 常量, 自由函数 }
    void emitModuleLeaf(std::string &Z, const std::string &Ind, const std::string &Name,
                        const ModuleMeta *Mod, const ZigGenCtx &Ctx) const {
        Z += Ind + "pub const " + Name + " = struct {\n";
        for (const ApiEntry &E : Apis) {
            if (E.OwnerModule != Mod)
                continue;
            const std::string Inner = innerNameOf(E, "");
            Z += Ind + "\n";
            Z += Ind + "    // " + E.Doc + "\n";
            Z += Ind + "    pub const api_" + Inner + ": u32 = " + std::to_string(E.Id) + ";\n";
            emitEntryFunction(Z, E, Ctx, Ind + "    ", Inner, "", false, nullptr, "");
        }
        Z += Ind + "};\n";
    }

    [[nodiscard]] static std::string capitalize(std::string_view S) {
        std::string Out{S};
        if (!Out.empty() && Out[0] >= 'a' && Out[0] <= 'z')
            Out[0] = static_cast<char>(Out[0] - 'a' + 'A');
        return Out;
    }

    [[nodiscard]] static bool isZigReserved(std::string_view S) {
        static const std::set<std::string_view> Reserved = {
            "std", "error", "fn", "type", "test", "const", "var", "if", "else",
            "while", "for", "switch", "return", "struct", "enum", "union", "try",
            "catch", "async", "await", "suspend", "resume", "void", "bool", "true",
            "false", "null", "undefined", "unreachable", "noreturn", "comptime",
            "pub", "extern", "export", "inline", "noinline", "packed", "addrspace",
            "align", "callconv", "linksection", "allowzero", "volatile", "anytype",
            "anyframe", "orelse", "usingnamespace", "defer", "errdefer", "and", "or",
            "asm", "noalias", "threadlocal"};
        return Reserved.contains(S);
    }

    [[nodiscard]] static std::string sanitizeName(std::string_view Name) {
        std::string Out;
        Out.reserve(Name.size());
        for (char C : Name) {
            const bool Ok = (C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z') ||
                            (C >= '0' && C <= '9') || C == '_';
            Out += Ok ? C : '_';
        }
        if (isZigReserved(Out))
            Out += "_";   // Zig 关键字/保留字(name "error" → "error_")
        return Out;
    }

    // ── 状态 ──
    std::vector<ApiEntry> Apis;
    std::vector<GlobalSlot> Globals;
    HandleTable Handles;
    std::vector<NativeSymbol> Symbols;
    std::deque<std::string> Signatures;   // deque: push 后 c_str() 稳定(NativeSymbol 持有指针)
    std::vector<std::string> SkippedWarnings;
    std::string ZigSource;
    std::string LastError;
};

// ───────────────────────── extern "C" thunk 集 ─────────────────────────
// (WAMR 以符号名注册, 必须 C 链接; 全部异常已在 dispatch 内捕获)

extern "C" uint64_t cap_dispatch0(wasm_exec_env_t E, uint32_t Fn) {
    return WasmHostABI::current().dispatch(E, Fn, nullptr, 0);
}
extern "C" uint64_t cap_dispatch1(wasm_exec_env_t E, uint32_t Fn, uint64_t S0) {
    const uint64_t Slots[] = {S0};
    return WasmHostABI::current().dispatch(E, Fn, Slots, 1);
}
extern "C" uint64_t cap_dispatch2(wasm_exec_env_t E, uint32_t Fn, uint64_t S0, uint64_t S1) {
    const uint64_t Slots[] = {S0, S1};
    return WasmHostABI::current().dispatch(E, Fn, Slots, 2);
}
extern "C" uint64_t cap_dispatch3(wasm_exec_env_t E, uint32_t Fn, uint64_t S0, uint64_t S1,
                                  uint64_t S2) {
    const uint64_t Slots[] = {S0, S1, S2};
    return WasmHostABI::current().dispatch(E, Fn, Slots, 3);
}
extern "C" uint64_t cap_dispatch4(wasm_exec_env_t E, uint32_t Fn, uint64_t S0, uint64_t S1,
                                  uint64_t S2, uint64_t S3) {
    const uint64_t Slots[] = {S0, S1, S2, S3};
    return WasmHostABI::current().dispatch(E, Fn, Slots, 4);
}
extern "C" uint64_t cap_dispatch5(wasm_exec_env_t E, uint32_t Fn, uint64_t S0, uint64_t S1,
                                  uint64_t S2, uint64_t S3, uint64_t S4) {
    const uint64_t Slots[] = {S0, S1, S2, S3, S4};
    return WasmHostABI::current().dispatch(E, Fn, Slots, 5);
}
extern "C" uint64_t cap_dispatch6(wasm_exec_env_t E, uint32_t Fn, uint64_t S0, uint64_t S1,
                                  uint64_t S2, uint64_t S3, uint64_t S4, uint64_t S5) {
    const uint64_t Slots[] = {S0, S1, S2, S3, S4, S5};
    return WasmHostABI::current().dispatch(E, Fn, Slots, 6);
}
extern "C" uint64_t cap_dispatch7(wasm_exec_env_t E, uint32_t Fn, uint64_t S0, uint64_t S1,
                                  uint64_t S2, uint64_t S3, uint64_t S4, uint64_t S5,
                                  uint64_t S6) {
    const uint64_t Slots[] = {S0, S1, S2, S3, S4, S5, S6};
    return WasmHostABI::current().dispatch(E, Fn, Slots, 7);
}
extern "C" uint64_t cap_dispatch8(wasm_exec_env_t E, uint32_t Fn, uint64_t S0, uint64_t S1,
                                  uint64_t S2, uint64_t S3, uint64_t S4, uint64_t S5,
                                  uint64_t S6, uint64_t S7) {
    const uint64_t Slots[] = {S0, S1, S2, S3, S4, S5, S6, S7};
    return WasmHostABI::current().dispatch(E, Fn, Slots, 8);
}
extern "C" void cap_release(wasm_exec_env_t, uint64_t H) {
    WasmHostABI::current().releaseHandle(H);
}
extern "C" uint64_t cap_error_copy(wasm_exec_env_t E, uint64_t Addr, uint64_t Cap) {
    WasmHostABI &ABI = WasmHostABI::current();
    wasm_module_inst_t Inst = wasm_runtime_get_module_inst(E);
    const std::string &Err = ABI.lastError();
    if (Addr == 0 || Cap == 0)
        return static_cast<uint64_t>(-static_cast<int64_t>(Err.size()));
    if (!wasm_runtime_validate_app_addr(Inst, Addr, Cap))
        return 0;
    char *Buf = static_cast<char *>(wasm_runtime_addr_app_to_native(Inst, Addr));
    const size_t N = std::min<size_t>(static_cast<size_t>(Cap), Err.size());
    std::memcpy(Buf, Err.data(), N);
    return static_cast<uint64_t>(N);
}
extern "C" void cap_log(wasm_exec_env_t E, uint64_t Addr, uint64_t Len) {
    wasm_module_inst_t Inst = wasm_runtime_get_module_inst(E);
    if (Len > (1u << 20)) {
        std::printf("[zig] <log too long>\n");
        return;
    }
    if (Len > 0 &&
        (!wasm_runtime_validate_app_addr(Inst, Addr, Len) ||
         !wasm_runtime_addr_app_to_native(Inst, Addr))) {
        std::printf("[zig] <bad log pointer>\n");
        return;
    }
    const char *Data =
        Len == 0 ? "" : static_cast<const char *>(wasm_runtime_addr_app_to_native(Inst, Addr));
    std::fwrite(Data, 1, static_cast<size_t>(Len), stdout);
    std::fputc('\n', stdout);
}

} // namespace capella
