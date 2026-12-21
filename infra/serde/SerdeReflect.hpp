#pragma once
// SerdeReflect.hpp —— infra/serde 的占位实现。
//
// ⚠ 真正的 infra/serde 未随本仓库附带。infra::reflect 的注册管线在
//   define 之后会调用 serde::registerReflectBridge<Ty>(Shell) 注入序列化
//   转换 thunk；Lua 注入消费者不依赖 serde，故此处以空操作占位。
// 引入完整 infra/serde 后请删除本文件。

#include <infra/reflect/TypeMeta.hpp>

namespace serde {

// 占位: 不注册任何 serde 桥
template <typename Ty>
inline void registerReflectBridge(::infra::TypeMeta* /*Meta*/) {
}

}  // namespace serde
