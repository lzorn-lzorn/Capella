# lua/ —— 项目自己的 Lua 代码

本目录存放 Capella 项目**自己的 Lua 脚本/模块**，不是 Lua 解释器源码。

- `annotations/capella_api.lua`：C++ 宿主注入 API（Vec3/Counter/Engine/cpp/host）
  的 EmmyLua 类型声明，供 IDE 静态分析（配合根目录 `.luarc.json` 使用）。
- 其余位置放你实际的 Lua 脚本/模块。

Lua 5.4.9 解释器源码统一在 [`../lua-compiler/`](../lua-compiler)（官方仓库 clone，
由 CMake 编译为静态库）。
