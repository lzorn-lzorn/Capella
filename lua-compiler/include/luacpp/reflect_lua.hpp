#pragma once
// =============================================================================
//  reflect_lua.hpp —— infra::reflect → Lua VM 桥接层（消费者适配器）
//
//  工业级注入流程（宿主启动路径）:
//     1) 注册   : C++ 类型经 REFLECT_EXPORT/REFLECT_ENUM/REFLECT_MODULE 静态登记
//     2) 引导   : TypeRegistry::instance().bootstrap()
//                 —— 排空静态队列 → declare/define/resolve → 校验/拓扑/发布
//     3) 烘焙   : LuaReflectBridge::bake(L) 把已发布元数据装进 Lua VM
//                 （元表/字段/属性/方法组/构造器/枚举/模块; 后续可接
//                 registry.addListener 做增量热更）
//     4) 注入   : bridge.push_ref(L, meta, ptr, anchor) 引用注入（宿主拥有）
//                 bridge.push_value(L, meta, ptr)         拷贝注入（Lua 拥有）
//     5) 调用   : 全部经 ValueBox/ValueRef 类型擦除载体, C++ 异常在
//                 每个 C 函数边界转 luaL_error, 绝不跨 longjmp
//
//  生命周期语义:
//     * Owned userdata: __gc 走 TypeOps::Destroy
//     * Ref   userdata: 不析构对象, 只释放 Anchor（shared_ptr 保活锚）;
//       借用返回自动携带 self 的锚, 宿主对象与借用视图同生共死
// =============================================================================

#include <lua.hpp>
#include <luacpp/luacpp.hpp>
#include <infra/reflect/Reflect.hpp>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <vector>

namespace capella {

using infra::Anchor;
using infra::CallFrame;
using infra::ConstructorMeta;
using infra::ETypeKind;
using infra::EStorageKind;
using infra::FieldMeta;
using infra::MethodMeta;
using infra::ModuleMeta;
using infra::OverloadGroup;
using infra::ScratchFrame;
using infra::TypeMeta;
using infra::TypeRegistry;
using infra::ValueBox;
using infra::ValueRef;

namespace rl_detail {

// ---------------------------------------------------------------------------
// userdata 布局（所有反射类共用一套 C 分派函数）
//   [RlHeader][载荷]
//   Owned: 载荷 = T 本体, destroy 走 TypeOps::Destroy
//   Ref  : 载荷 = RefSlot{void* ptr, Anchor}, destroy 只释放锚（对象归宿主）
// ---------------------------------------------------------------------------
struct alignas(std::max_align_t) RlHeader {
    const TypeMeta* Meta = nullptr;
    void (*Destroy)(void*) = nullptr;
    void* (*Object)(void*) = nullptr;
};
struct RefSlot {
    void* Ptr = nullptr;
    Anchor KeepAlive;
};

inline void* obj_owned(void* p) {
    return static_cast<void*>(static_cast<RlHeader*>(p) + 1);
}
inline void* obj_ref(void* p) {
    return static_cast<RefSlot*>(static_cast<void*>(static_cast<RlHeader*>(p) + 1))->Ptr;
}
inline void destroy_owned(void* p) {
    const auto* h = static_cast<const RlHeader*>(p);
    if (h->Meta->Ops.Destroy != nullptr)
        h->Meta->Ops.Destroy(obj_owned(p));
}
inline void destroy_ref(void* p) {
    std::destroy_at(static_cast<RefSlot*>(static_cast<void*>(static_cast<RlHeader*>(p) + 1)));
}

inline const RlHeader* header_of(lua_State* L, int idx) {
    return static_cast<const RlHeader*>(lua_touserdata(L, idx));
}
inline void* object_of(lua_State* L, int idx) {
    const auto* h = header_of(L, idx);
    return h->Object(const_cast<RlHeader*>(h));
}
// Ref 型 userdata 的保活锚（借用返回时复制给结果, 让宿主对象存活）
inline Anchor anchor_of(lua_State* L, int idx) {
    const auto* h = header_of(L, idx);
    if (h->Object == &obj_ref) {
        const auto* slot =
            static_cast<const RefSlot*>(static_cast<const void*>(h + 1));
        return slot->KeepAlive;
    }
    return {};
}

// 按限定名校验 userdata 身份并取对象指针（类型门禁）
inline void* check_object(lua_State* L, int idx, const TypeMeta* Meta) {
    luaL_checkudata(L, idx, Meta->Id.QualifiedName.c_str());
    return object_of(L, idx);
}

// 形状树中取叶子用户类型（Reference/Pointer/SmartPointer/... 递归下钻）
inline const TypeMeta* leaf_of(uint32_t Shape) {
    if (Shape == infra::GNoShape)
        return nullptr;
    const infra::TypeShape& S = TypeRegistry::instance().shape(Shape);
    if (S.Kind == ETypeKind::UserClass || S.Kind == ETypeKind::Enum)
        return TypeRegistry::instance().findByHash(S.LeafHash);
    if (S.Pointee != infra::GNoShape)
        return leaf_of(S.Pointee);
    return nullptr;
}

// ---------------------------------------------------------------------------
// Lua 栈 → ValueBox（按形状, 精确标量宽度）
// ---------------------------------------------------------------------------
inline ValueBox scalar_box(const infra::TypeShape& S, lua_State* L, int idx) {
    switch (S.Kind) {
        case ETypeKind::Bool: {
            bool V = lua_toboolean(L, idx) != 0;
            return ValueBox::trivialCopy(&V, sizeof(V));
        }
        case ETypeKind::Int:
        case ETypeKind::UInt: {
            const lua_Integer Raw = luaL_checkinteger(L, idx);
            if (S.IsSigned) {
                switch (S.Width) {
                    case 1: { auto V = static_cast<int8_t>(Raw);  return ValueBox::trivialCopy(&V, 1); }
                    case 2: { auto V = static_cast<int16_t>(Raw); return ValueBox::trivialCopy(&V, 2); }
                    case 4: { auto V = static_cast<int32_t>(Raw); return ValueBox::trivialCopy(&V, 4); }
                    default:{ auto V = static_cast<int64_t>(Raw); return ValueBox::trivialCopy(&V, 8); }
                }
            }
            switch (S.Width) {
                case 1: { auto V = static_cast<uint8_t>(Raw);  return ValueBox::trivialCopy(&V, 1); }
                case 2: { auto V = static_cast<uint16_t>(Raw); return ValueBox::trivialCopy(&V, 2); }
                case 4: { auto V = static_cast<uint32_t>(Raw); return ValueBox::trivialCopy(&V, 4); }
                default:{ auto V = static_cast<uint64_t>(Raw); return ValueBox::trivialCopy(&V, 8); }
            }
        }
        case ETypeKind::Float: {
            if (S.Width == 4) {
                auto V = static_cast<float>(luaL_checknumber(L, idx));
                return ValueBox::trivialCopy(&V, 4);
            }
            auto V = luaL_checknumber(L, idx);
            return ValueBox::trivialCopy(&V, 8);
        }
        case ETypeKind::Enum: {
            auto V = static_cast<int64_t>(luaL_checkinteger(L, idx));
            return ValueBox::trivialCopy(&V, 8);
        }
        default:
            luaL_error(L, "rl: 内部错误: 非标量形状走 scalar_box");
            return ValueBox{};  // luaL_error 不返回; 仅为满足控制流分析
    }
}

// Lua 栈值 → 实参盒（按形状索引）
inline ValueBox box_from_lua_shape(lua_State* L, int idx, uint32_t Shape) {
    const infra::TypeShape& S = TypeRegistry::instance().shape(Shape);
    switch (S.Kind) {
        case ETypeKind::Bool:
        case ETypeKind::Int:
        case ETypeKind::UInt:
        case ETypeKind::Float:
        case ETypeKind::Enum:
            return scalar_box(S, L, idx);
        case ETypeKind::String:
        case ETypeKind::StringView:
        case ETypeKind::CString: {
            std::size_t Len = 0;
            const char* Str = luaL_checklstring(L, idx, &Len);
            const std::string V(Str, Len);
            const TypeMeta* M = infra::metaOf<std::string>();
            if (M == nullptr)
                luaL_error(L, "rl: std::string 未注册（调用 registerBuiltins）");
            return ValueBox::copyFrom(M, &V);
        }
        case ETypeKind::Reference:
        case ETypeKind::Pointer:
        case ETypeKind::UserClass: {
            const TypeMeta* Leaf = leaf_of(Shape);
            if (Leaf == nullptr)
                luaL_error(L, "rl: 参数形状引用了未注册类型");
            void* Obj = check_object(L, idx, Leaf);
            return ValueBox::borrow(Leaf, Obj, S.IsConst, anchor_of(L, idx));
        }
        default:
            luaL_error(L, "rl: 不支持的参数形状 (%d)", static_cast<int>(S.Kind));
            return ValueBox{};  // luaL_error 不返回; 仅为满足控制流分析
    }
}

inline ValueBox box_from_lua(lua_State* L, int idx, const infra::ParamMeta& P) {
    return box_from_lua_shape(L, idx, P.Shape);
}

// ---------------------------------------------------------------------------
// ValueBox → Lua 栈
// ---------------------------------------------------------------------------
inline void push_scalar(lua_State* L, const infra::TypeShape& S, const void* Data) {
    switch (S.Kind) {
        case ETypeKind::Bool:
            lua_pushboolean(L, *static_cast<const bool*>(Data));
            break;
        case ETypeKind::Int:
        case ETypeKind::UInt:
            if (S.IsSigned) {
                switch (S.Width) {
                    case 1: lua_pushinteger(L, *static_cast<const int8_t*>(Data));  break;
                    case 2: lua_pushinteger(L, *static_cast<const int16_t*>(Data)); break;
                    case 4: lua_pushinteger(L, *static_cast<const int32_t*>(Data)); break;
                    default:lua_pushinteger(L, *static_cast<const int64_t*>(Data)); break;
                }
            } else {
                switch (S.Width) {
                    case 1: lua_pushinteger(L, *static_cast<const uint8_t*>(Data));  break;
                    case 2: lua_pushinteger(L, *static_cast<const uint16_t*>(Data)); break;
                    case 4: lua_pushinteger(L, *static_cast<const uint32_t*>(Data)); break;
                    default:lua_pushinteger(L, static_cast<lua_Integer>(*static_cast<const uint64_t*>(Data))); break;
                }
            }
            break;
        case ETypeKind::Float:
            lua_pushnumber(L, S.Width == 4 ? *static_cast<const float*>(Data)
                                           : *static_cast<const double*>(Data));
            break;
        case ETypeKind::Enum:
            lua_pushinteger(L, *static_cast<const int64_t*>(Data));
            break;
        default:
            luaL_error(L, "rl: 内部错误: 非标量形状走 push_scalar");
    }
}

inline int push_box(lua_State* L, uint32_t Shape, const ValueBox& Box);

// ---------------------------------------------------------------------------
// 调用执行: 实参盒 → ValueRef 视图 → Invoker → 结果盒 → Lua 栈
// ---------------------------------------------------------------------------
inline int run_invoker(lua_State* L, const MethodMeta* M, void* Self,
                       const std::vector<ValueBox>& Boxes, const Anchor& SelfAnchor) {
    std::vector<ValueRef> Refs;
    Refs.reserve(Boxes.size());
    for (const ValueBox& B : Boxes)
        Refs.push_back(B.ref());

    ValueBox Result;
    ScratchFrame Scratch;
    CallFrame Frame;
    Frame.Self = Self;
    Frame.Args = Refs;
    Frame.Result = &Result;
    Frame.Scratch = &Scratch;
    Frame.SelfAnchor = SelfAnchor;

    try {
        M->Invoke(Frame);
    } catch (const std::exception& E) {
        Scratch.clear();
        return luaL_error(L, "C++ 异常: %s", E.what());
    }

    // 借用返回但没有保活锚（Owned self）→ 拷贝化, 避免悬垂
    if (Result.kind() == EStorageKind::Borrow && !Result.anchor() &&
        Result.type() != nullptr && Result.type()->Ops.CopyConstruct) {
        ValueBox Copy = ValueBox::copyFrom(Result.type(), Result.raw());
        Result = std::move(Copy);
    }

    const int N = push_box(L, M->ReturnShape, Result);
    Scratch.clear();
    return N;
}

// ---------------------------------------------------------------------------
// C 分派函数（所有反射类共用; 类元信息经 upvalue 传入）
// ---------------------------------------------------------------------------
inline int c_gc(lua_State* L) {
    const auto* H = header_of(L, 1);
    if (H->Destroy != nullptr)
        H->Destroy(const_cast<RlHeader*>(H));
    return 0;
}

inline const MethodMeta* select_overload(const OverloadGroup& G, int NArgs) {
    const MethodMeta* Best = nullptr;
    for (const MethodMeta& M : G.Overloads) {
        int Min = static_cast<int>(M.MinArity);
        int Max = static_cast<int>(M.MaxArity);
        if (Min == 0 && Max == 0 && !M.Params.empty()) {
            // 模块自由函数不经过 Registry::validate（元数区间未计算）,
            // 无默认参数时按参数个数精确匹配兜底
            Min = Max = static_cast<int>(M.Params.size());
        }
        if (NArgs < Min || NArgs > Max)
            continue;
        if (Best == nullptr || M.Priority > Best->Priority)
            Best = &M;
    }
    return Best;
}

inline int c_group_thunk(lua_State* L) {
    void* Self = object_of(L, lua_upvalueindex(1));
    const auto* G = static_cast<const OverloadGroup*>(lua_touserdata(L, lua_upvalueindex(2)));
    const int NArgs = lua_gettop(L) - 1;  // 栈[0] = self, 参数从栈[1]开始
    const MethodMeta* M = select_overload(*G, NArgs);
    if (M == nullptr)
        return luaL_error(L, "%s: 参数个数不匹配 (%d)", G->Name.c_str(), NArgs);

    std::vector<ValueBox> Boxes;
    Boxes.reserve(NArgs);
    for (int I = 1; I <= NArgs; ++I)
        Boxes.push_back(box_from_lua(L, I + 1, M->Params[static_cast<size_t>(I - 1)]));
    return run_invoker(L, M, Self, Boxes, anchor_of(L, lua_upvalueindex(1)));
}

inline int c_static_thunk(lua_State* L) {
    const auto* G = static_cast<const OverloadGroup*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int NArgs = lua_gettop(L);
    const MethodMeta* M = select_overload(*G, NArgs);
    if (M == nullptr)
        return luaL_error(L, "%s: 参数个数不匹配 (%d)", G->Name.c_str(), NArgs);

    std::vector<ValueBox> Boxes;
    Boxes.reserve(NArgs);
    for (int I = 1; I <= NArgs; ++I)
        Boxes.push_back(box_from_lua(L, I, M->Params[static_cast<size_t>(I - 1)]));
    return run_invoker(L, M, nullptr, Boxes, {});
}

inline int c_index(lua_State* L) {
    const auto* Meta = static_cast<const TypeMeta*>(lua_touserdata(L, lua_upvalueindex(1)));
    void* Self = object_of(L, 1);
    std::size_t Len = 0;
    const char* Key = luaL_checklstring(L, 2, &Len);
    const std::string_view K(Key, Len);

    for (const FieldMeta& F : Meta->Fields) {
        if (F.Name != K || F.IsStatic)
            continue;
        ValueBox Box;
        try {
            F.Access.Get(Self, Box);
        } catch (const std::exception& E) {
            return luaL_error(L, "C++ 异常(字段 %s): %s", F.Name.c_str(), E.what());
        }
        return push_box(L, F.Shape, Box);
    }
    for (const auto& P : Meta->Properties) {
        if (P.Name != K)
            continue;
        const MethodMeta* Getter =
            &Meta->Methods[P.GetterGroup].Overloads[P.GetterOverload];
        std::vector<ValueBox> Empty;
        return run_invoker(L, Getter, Self, Empty, anchor_of(L, 1));
    }
    for (const OverloadGroup& G : Meta->Methods) {
        if (G.Name != K || G.Overloads.empty() || G.Overloads[0].IsStatic)
            continue;
        lua_pushvalue(L, 1);
        lua_pushlightuserdata(L, const_cast<OverloadGroup*>(&G));
        lua_pushcclosure(L, c_group_thunk, 2);
        return 1;
    }
    return luaL_error(L, "%s 没有成员 '%s'", Meta->Id.QualifiedName.c_str(), Key);
}

inline int c_newindex(lua_State* L) {
    const auto* Meta = static_cast<const TypeMeta*>(lua_touserdata(L, lua_upvalueindex(1)));
    void* Self = object_of(L, 1);
    std::size_t Len = 0;
    const char* Key = luaL_checklstring(L, 2, &Len);
    const std::string_view K(Key, Len);

    for (const FieldMeta& F : Meta->Fields) {
        if (F.Name != K || F.IsStatic)
            continue;
        if (F.IsConst)
            return luaL_error(L, "%s.%s 是只读字段", Meta->Id.QualifiedName.c_str(), Key);
        ValueBox Box;
        try {
            Box = box_from_lua_shape(L, 3, F.Shape);
            F.Access.Set(Self, Box.ref());
        } catch (const std::exception& E) {
            return luaL_error(L, "C++ 异常(写字段 %s): %s", F.Name.c_str(), E.what());
        }
        return 0;
    }
    for (const auto& P : Meta->Properties) {
        if (P.Name != K || !P.HasSetter)
            continue;
        const MethodMeta* Setter =
            &Meta->Methods[P.SetterGroup].Overloads[P.SetterOverload];
        ValueBox Box;
        try {
            Box = box_from_lua(L, 3, Setter->Params[0]);
            std::vector<ValueBox> Boxes;
            Boxes.push_back(std::move(Box));
            return run_invoker(L, Setter, Self, Boxes, anchor_of(L, 1));
        } catch (const std::exception& E) {
            return luaL_error(L, "C++ 异常(写属性 %s): %s", P.Name.c_str(), E.what());
        }
    }
    return luaL_error(L, "%s 没有可写成员 '%s'", Meta->Id.QualifiedName.c_str(), Key);
}

inline int c_tostring(lua_State* L) {
    const auto* Meta = static_cast<const TypeMeta*>(lua_touserdata(L, lua_upvalueindex(1)));
    void* Self = object_of(L, 1);
    if (Meta->Ops.ToString != nullptr) {
        try {
            std::string S;
            Meta->Ops.ToString(Self, S);
            lua_pushlstring(L, S.data(), S.size());
            return 1;
        } catch (const std::exception& E) {
            return luaL_error(L, "C++ 异常(tostring): %s", E.what());
        }
    }
    lua_pushfstring(L, "<%s userdata: %p>", Meta->Id.QualifiedName.c_str(), Self);
    return 1;
}

inline const ConstructorMeta* select_ctor(const TypeMeta& Meta, int NArgs) {
    for (const ConstructorMeta& C : Meta.Constructors)
        if (static_cast<int>(C.Params.size()) == NArgs)
            return &C;
    return nullptr;
}

inline int c_ctor_thunk(lua_State* L) {
    const auto* Meta = static_cast<const TypeMeta*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int NArgs = lua_gettop(L);
    const ConstructorMeta* C = select_ctor(*Meta, NArgs);

    void* UD = lua_newuserdatauv(L, sizeof(RlHeader) + Meta->Size, 0);
    auto* H = std::construct_at(static_cast<RlHeader*>(UD),
                                RlHeader{Meta, &destroy_owned, &obj_owned});
    void* Storage = obj_owned(H);

    try {
        if (C != nullptr) {
            std::vector<ValueBox> Boxes;
            Boxes.reserve(NArgs);
            for (int I = 1; I <= NArgs; ++I)
                Boxes.push_back(box_from_lua(L, I, C->Params[static_cast<size_t>(I - 1)]));
            std::vector<ValueRef> Refs;
            for (const ValueBox& B : Boxes)
                Refs.push_back(B.ref());
            ScratchFrame Scratch;
            CallFrame Frame;
            Frame.Self = Storage;
            Frame.Args = Refs;
            Frame.Result = nullptr;
            Frame.Scratch = &Scratch;
            C->Invoke(Frame);
            Scratch.clear();
        } else if (NArgs == 0 && Meta->Ops.DefaultConstruct != nullptr) {
            Meta->Ops.DefaultConstruct(Storage);   // 默认构造兜底
        } else {
            lua_pop(L, 1);
            return luaL_error(L, "%s 没有匹配 %d 个参数的构造器",
                              Meta->Id.QualifiedName.c_str(), NArgs);
        }
    } catch (const std::exception& E) {
        lua_pop(L, 1);
        return luaL_error(L, "C++ 异常(构造 %s): %s", Meta->Id.QualifiedName.c_str(), E.what());
    }

    luaL_setmetatable(L, Meta->Id.QualifiedName.c_str());
    return 1;
}

}  // namespace rl_detail

// =============================================================================
// 桥接入口
// =============================================================================
class LuaReflectBridge {
public:
    // 注册内置支撑类型（std::string 等; infra 库的 stdlib 注册未随附, 在此补齐）
    static void registerBuiltins() {
        auto& Reg = TypeRegistry::instance();
        if (Reg.findByHash(infra::typeHashOf<std::string>()) != nullptr)
            return;  // 幂等

        TypeMeta M;
        M.Id = infra::typeIdOf<std::string>("infra.builtin");
        M.Name = "string";
        M.Kind = ETypeKind::UserClass;
        M.Size = sizeof(std::string);
        M.Alignment = alignof(std::string);
        M.Traits = infra::computeTraits<std::string>();
        M.Ops = infra::makeTypeOps<std::string>();
        M.SelfShape = Reg.internShape(infra::impl::GShapeNodeOf<std::string>);
        TypeMeta* Shell = Reg.declare(M.Id);
        Reg.define(Shell, std::move(M));
    }

    // 烘焙: 把注册表中已发布的全部类型装进 Lua VM
    void bake(lua_State* L) {
        for (const TypeMeta* Meta : TypeRegistry::instance().allTypes()) {
            installClass(L, Meta);
        }
    }

    // 安装单个类/枚举（元表 + 类表）
    void installClass(lua_State* L, const TypeMeta* Meta) {
        if (Meta->Id.Module == "infra.builtin")
            return;  // 内置支撑类型(std::string): 只进注册表供调用胶水查询,
                     // 不作为 Lua 全局注入（避免覆盖标准库 string 表）
        if (Meta->Kind == ETypeKind::Enum) {
            installEnum(L, Meta);
            return;
        }

        luaL_newmetatable(L, Meta->Id.QualifiedName.c_str());
        lua_pushlightuserdata(L, const_cast<TypeMeta*>(Meta));
        lua_pushcclosure(L, rl_detail::c_index, 1);
        lua_setfield(L, -2, "__index");
        if (hasWritable(*Meta)) {
            lua_pushlightuserdata(L, const_cast<TypeMeta*>(Meta));
            lua_pushcclosure(L, rl_detail::c_newindex, 1);
            lua_setfield(L, -2, "__newindex");
        }
        lua_pushcfunction(L, rl_detail::c_gc);
        lua_setfield(L, -2, "__gc");
        lua_pushlightuserdata(L, const_cast<TypeMeta*>(Meta));
        lua_pushcclosure(L, rl_detail::c_tostring, 1);
        lua_setfield(L, -2, "__tostring");
        lua_pop(L, 1);

        lua_newtable(L);
        if (!Meta->Constructors.empty() || Meta->Ops.DefaultConstruct != nullptr) {
            lua_pushlightuserdata(L, const_cast<TypeMeta*>(Meta));
            lua_pushcclosure(L, rl_detail::c_ctor_thunk, 1);
            lua_setfield(L, -2, "new");
        }
        for (const OverloadGroup& G : Meta->Methods) {
            if (G.Overloads.empty() || !G.Overloads[0].IsStatic)
                continue;
            lua_pushlightuserdata(L, const_cast<OverloadGroup*>(&G));
            lua_pushcclosure(L, rl_detail::c_static_thunk, 1);
            lua_setfield(L, -2, G.Name.c_str());
        }
        lua_setglobal(L, Meta->Name.c_str());
    }

    // 安装枚举: 类表 = 常量表（Lua 侧就是整数）
    void installEnum(lua_State* L, const TypeMeta* Meta) {
        lua_newtable(L);
        for (const infra::EnumValueMeta& V : Meta->Enumerators) {
            lua_pushinteger(L, V.Value);
            lua_setfield(L, -2, V.Name.c_str());
        }
        lua_setglobal(L, Meta->Name.c_str());
    }

    // 安装模块（自由函数容器 → Lua 全局表）
    void installModule(lua_State* L, const ModuleMeta& Mod) {
        lua_newtable(L);
        for (const OverloadGroup& G : Mod.Functions) {
            lua_pushlightuserdata(L, const_cast<OverloadGroup*>(&G));
            lua_pushcclosure(L, rl_detail::c_static_thunk, 1);
            lua_setfield(L, -2, G.Name.c_str());
        }
        lua_setglobal(L, Mod.Name.c_str());
    }

    // ---- 注入 ----
    // 引用注入: 宿主拥有对象, Lua 持借用视图; keepalive 为可选保活锚
    static void push_ref(lua_State* L, const TypeMeta* Meta, void* Obj,
                         Anchor KeepAlive = {}) {
        void* UD = lua_newuserdatauv(L, sizeof(rl_detail::RlHeader) + sizeof(rl_detail::RefSlot), 0);
        auto* H = std::construct_at(static_cast<rl_detail::RlHeader*>(UD),
                                    rl_detail::RlHeader{Meta, &rl_detail::destroy_ref,
                                                        &rl_detail::obj_ref});
        std::construct_at(static_cast<rl_detail::RefSlot*>(static_cast<void*>(H + 1)),
                          rl_detail::RefSlot{Obj, std::move(KeepAlive)});
        luaL_setmetatable(L, Meta->Id.QualifiedName.c_str());
    }
    // 拷贝注入: Lua 拥有副本
    static void push_value(lua_State* L, const TypeMeta* Meta, const void* Obj) {
        void* UD = lua_newuserdatauv(L, sizeof(rl_detail::RlHeader) + Meta->Size, 0);
        auto* H = std::construct_at(static_cast<rl_detail::RlHeader*>(UD),
                                    rl_detail::RlHeader{Meta, &rl_detail::destroy_owned,
                                                        &rl_detail::obj_owned});
        void* Storage = rl_detail::obj_owned(H);
        if (Meta->Ops.CopyConstruct != nullptr) {
            Meta->Ops.CopyConstruct(Storage, Obj);
        } else if (infra::hasTrait(Meta->Traits, infra::ETraitFlag::TriviallyCopyable)) {
            std::memcpy(Storage, Obj, Meta->Size);
        } else {
            lua_pop(L, 1);
            luaL_error(L, "rl: 类型 %s 不可拷贝注入", Meta->Id.QualifiedName.c_str());
        }
        luaL_setmetatable(L, Meta->Id.QualifiedName.c_str());
    }

private:
    static bool hasWritable(const TypeMeta& Meta) {
        for (const FieldMeta& F : Meta.Fields)
            if (!F.IsConst && !F.IsStatic)
                return true;
        for (const auto& P : Meta.Properties)
            if (P.HasSetter)
                return true;
        return false;
    }
};

}  // namespace capella

// ---------------------------------------------------------------------------
// 自由函数: ValueBox → Lua 栈（需要 LuaReflectBridge::push_ref, 故放桥后）
// ---------------------------------------------------------------------------
namespace capella::rl_detail {

inline int push_box(lua_State* L, uint32_t Shape, const ValueBox& Box) {
    if (!Box.hasValue())
        return 0;  // void

    if (Box.type() == nullptr) {
        // 平凡标量/枚举: 按返回形状解释
        push_scalar(L, TypeRegistry::instance().shape(Shape), Box.raw());
        return 1;
    }

    if (Box.type() == infra::metaOf<std::string>()) {
        const auto& S = *static_cast<const std::string*>(Box.raw());
        lua_pushlstring(L, S.data(), S.size());
        return 1;
    }

    if (Box.kind() == EStorageKind::Borrow) {
        // 借用返回: 只读性由形状的 IsConst 描述; 桥层此处去除 const
        // （写路径由 __newindex 的字段 IsConst 门禁兜底）
        LuaReflectBridge::push_ref(L, Box.type(), const_cast<void*>(Box.raw()),
                                   Box.anchor());
        return 1;
    }

    LuaReflectBridge::push_value(L, Box.type(), Box.raw());
    return 1;
}

}  // namespace capella::rl_detail

// ---------------------------------------------------------------------------
// luacpp 扩展点实现: 已注册反射类型接入 luacpp::check / luacpp::push
//   （LuaVM::callValue<T> 等泛型执行接口因此能直接往返 C++ 对象）
// ---------------------------------------------------------------------------
namespace luacpp {

// check<T> 反射扩展: 栈上 userdata → C++ 值拷贝
template <typename U>
U check_user(lua_State* L, int idx) {
    const infra::TypeMeta* Meta = infra::metaOf<U>();
    if (Meta == nullptr)
        luaL_error(L, "luacpp::check: 类型 '%s' 未注册反射描述符",
                   infra::impl::qualifiedNameOf<U>().data());
    void* Obj = capella::rl_detail::check_object(L, idx, Meta);
    return U(*static_cast<U*>(Obj));
}

template <typename>
inline constexpr bool is_shared_ptr_v = false;
template <typename U>
inline constexpr bool is_shared_ptr_v<std::shared_ptr<U>> = true;

// 拷贝注入: push(L, value)
template <typename T>
    requires(!is_shared_ptr_v<std::decay_t<T>>)
void push(lua_State* L, T&& V) {
    using U = std::decay_t<T>;
    const infra::TypeMeta* Meta = infra::metaOf<U>();
    if (Meta == nullptr)
        luaL_error(L, "luacpp::push: 类型 '%s' 未注册反射描述符",
                   infra::impl::qualifiedNameOf<U>().data());
    capella::LuaReflectBridge::push_value(L, Meta, std::addressof(V));
}
// 引用注入: push(L, &obj)
template <typename T>
void push(lua_State* L, T* P) {
    const infra::TypeMeta* Meta = infra::metaOf<T>();
    if (Meta == nullptr)
        luaL_error(L, "luacpp::push: 类型 '%s' 未注册反射描述符",
                   infra::impl::qualifiedNameOf<T>().data());
    capella::LuaReflectBridge::push_ref(L, Meta, P);
}
// 共享注入: push(L, shared_ptr)
template <typename T>
void push(lua_State* L, std::shared_ptr<T> Sp) {
    const infra::TypeMeta* Meta = infra::metaOf<T>();
    if (Meta == nullptr)
        luaL_error(L, "luacpp::push: 类型 '%s' 未注册反射描述符",
                   infra::impl::qualifiedNameOf<T>().data());
    // 注意实参求值顺序: 先取裸指针, 再移动 shared_ptr 进锚
    T* Raw = Sp.get();
    capella::LuaReflectBridge::push_ref(
        L, Meta, Raw, std::static_pointer_cast<const void>(std::move(Sp)));
}

}  // namespace luacpp
