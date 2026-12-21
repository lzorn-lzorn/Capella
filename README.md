# Capella — Lua 5.4.9 解释器沙箱（C++23 宿主）

在 `sandbox/main.cpp` 中完整构建的 Lua 解释器环境：Lua 5.4.9 以静态库方式
嵌入，宿主程序使用 C++23，并通过 Lua C API 把 C++ 对象/函数暴露给 Lua
脚本（"Lua 拿到 C++ 的 API"）。

## 目录结构

```
.
├── CMakeLists.txt        # 顶层构建脚本（C++23 + Lua 静态库 + sandbox 目标）
├── infra/                # infra::reflect 反射库（自 infra 工程摘入, 按 <infra/...> 布局）
│   ├── reflect/          #   TypeId/TypeShape/TypeMeta/Value/Registry/Entry/Invoker/Producer
│   ├── common/Exception.hpp   # 最小垫片（原 infra/common 未随附）
│   └── serde/SerdeReflect.hpp # 占位（serde 与 Lua 注入无关; 引入真库后删除）
├── lua-compiler/         # Lua 5.4.9 官方源码仓库 clone（github.com/lua/lua, MIT）
│   ├── CMakeLists.txt    #   构建集成: lua 静态库 + luacpp 接口库 + luacpp_demo 自测
│   ├── LuaVM.hpp         #   LuaVM 封装：RAII VM + 反射管线启动 + 注入 + 执行 + REPL
│   ├── lua/              #   全部 Lua 官方 C 源码（*.c *.h + lua.hpp）
│   ├── include/luacpp/   #   C++ 风格封装层（luacpp.hpp + 反射桥接 reflect_lua.hpp）
│   ├── tests/            #   封装层自测 wrapper_demo.cpp
│   └── manual/ testes/   #   官方参考手册源码与测试套件（不参与构建）
├── lua/                  # 项目自己的 Lua 代码（脚本/模块，非解释器源码）
│   └── annotations/      #   C++ 注入 API 的 EmmyLua 类型声明（供 IDE 静态分析）
└── sandbox/
    ├── main.cpp          # 宿主程序：REPL / 脚本运行 / -e / --call，及全部 C++ API 绑定
    ├── demo.lua          # 手工绑定演示（Vec3/Counter/Engine）
    └── reflect_demo.lua  # 反射注入演示（任意 C++ 对象 -> Lua）
```

## 构建

要求：CMake ≥ 3.24，编译器支持 C++23（MSVC 19.39+/VS2022 17.9+，
或 GCC 13+ / Clang 17+）。

```bat
:: 方式一（推荐）: 项目自带脚本，自动设置 MSVC 环境后构建
powershell -ExecutionPolicy Bypass -File build.ps1         :: Release
powershell -ExecutionPolicy Bypass -File build.ps1 Debug   :: Debug

:: 方式二（手动）: 必须先让 MSVC 环境生效，
:: 否则 cl 找不到 stdio.h 等系统头文件（C1083）
call "E:\VS\VC\Auxiliary\Build\vcvarsall.bat" x64
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

> 说明：本机工具链（cl 19.5x）没有独立的 `/std:c++23` 开关，C++23 由
> `/std:c++latest` 提供（CMakeLists.txt 中已显式声明）。
> 也可用 `-G "Visual Studio 17 2022"` 生成器（该生成器无需 vcvars 环境），
> 或直接用 CLion 打开本目录（IDE 会自动配好工具链环境）。

## 运行

```bat
build\sandbox.exe                    :: 交互式 REPL（多行输入、结果回显）
build\sandbox.exe sandbox\demo.lua   :: 运行 Lua 脚本（脚本内可用 arg 表）
build\sandbox.exe -e "print(1+1)"    :: 执行一段代码
build\sandbox.exe --call lua\greet.lua greet Capella
                                     :: 运行时加载脚本并调用其中函数（返回值回显）
build\sandbox.exe sandbox\reflect_demo.lua
                                     :: 反射注入演示（luacpp::Class, 任意 C++ 对象 -> Lua）
```

## 反射注入（infra::reflect → Lua）

基于 [`infra/reflect`](infra/reflect)（declare/define/resolve 三阶段注册管线 +
TypeMeta 稳定 IR + ValueBox/ValueRef 类型擦除值载体）的"任意 C++ 对象 → Lua
VM"工业级注入流程，桥接层在
[lua-compiler/include/luacpp/reflect_lua.hpp](lua-compiler/include/luacpp/reflect_lua.hpp)：

```
C++ 类型                        宿主启动
REFLECT_EXPORT/MEMBERS ──┐      LuaReflectBridge::registerBuiltins()
REFLECT_ENUM             ─┼─→  TypeRegistry::bootstrap()   （declare/define/resolve/发布）
REFLECT_MODULE           ─┘      LuaReflectBridge::bake(L)  （元表/字段/属性/方法组/构造器/枚举/模块）
                                 Bridge.push_ref(L, ...)    （引用注入, 带保活锚）
```

- 值语义：方法/字段/构造器参数与返回全部经 ValueBox/ValueRef 按形状转换，
  精确标量宽度、字符串、反射类型（嵌套）自动往返；
- 生命周期：Owned userdata `__gc` 走 TypeOps::Destroy；Ref userdata 只释放
  Anchor（shared_ptr 保活锚），借用返回自动继承 self 的锚；
- 异常安全：所有 C++ 调用边界 try/catch → luaL_error，longjmp 不跨 C++ 栈帧；
- 演示：`build\sandbox.exe sandbox\reflect_demo.lua`（Point/Line/Thermometer/
  Color/sandbox_utils/config/database，8 类场景 + 4 类错误拦截）。

### LuaVM 封装（[lua-compiler/LuaVM.hpp](lua-compiler/LuaVM.hpp)）

整套流程收拢为单一 RAII 类型，宿主一行即可启动：

```cpp
capella::LuaVM vm;                       // openlibs / 析构 lua_close
vm.bootReflection();                     // registerBuiltins → bootstrap → bake
vm.installModule("sandbox_utils");       // 自由函数模块
vm.pushGlobalRef("config", &g_config);   // 引用注入（宿主拥有）
vm.pushGlobalShared("database", db);     // shared_ptr 保活锚注入
vm.pushGlobalValue("snapshot", cfg);     // 拷贝注入（Lua 拥有）
vm.setGlobalFunction("fn", +[]{ ... });  // C++ 可调用对象注册
vm.runScript("x.lua", args);             // 脚本（arg 表）/ runString / runRepl
auto p = vm.callValue<Point>("midpoint");// 泛型调用（反射类型经 check_user 往返）
// 所有 Lua 错误 → LuaVM::Error 异常
```

> 本仓库对 infra/reflect 做了两处必要修复（[Invoker.hpp](infra/reflect/Invoker.hpp)）：
> ① 借用返回剥离 const 限定后再入锚（原 const_cast 未剥 cv）；
> ② 调用 lambda 改 `decltype(auto)` 保留引用返回语义（原按值推导把
> `const std::string&` 退化成临时拷贝）。

## C++ 封装层（luacpp）

`lua-compiler/include/luacpp/luacpp.hpp`（header-only，目标 `capella::luacpp`）
提供 C++ 风格接口，与 `sandbox/main.cpp` 的裸 C API 用法形成对照：

```cpp
#include <luacpp/luacpp.hpp>

luacpp::State L;                                   // RAII: 开库/关状态
L.runString("function square(x) return x*x end");  // 执行脚本（错误抛 luacpp::Error）
L.set("cpp_double", [](double x) { return x * 2; }); // 注册 C++ lambda 为 Lua 函数
double r = L.callValue<double>("square", 7.0);     // 调 Lua 函数取回结果
L.call("print", r);                                 // 忽略返回值的调用
```

- `State::set` 支持两种签名：`int(lua_State*)`（原生风格）或 `R(Args...)`
  （泛型风格——参数按声明签名自动从栈读取，返回值自动压栈）；
- 所有执行走 `lua_pcall`，Lua 错误转 `luacpp::Error` 异常，longjmp 不跨 C++ 栈帧；
- 自测：`build\luacpp_demo.exe`。

## C++ API（已注册到 Lua）

| 全局名 | 说明 |
| --- | --- |
| `Vec3.new(x, y, z)` / `Vec3.origin()` | 构造 C++ 结构体 userdata |
| `v.x` `v.y` `v.z` | 字段读取 |
| `v:add(w)` `v:sub(w)` `v:dot(w)` `v:cross(w)` `v:length()` `v:clone()` | 方法（C++ 实现） |
| `a + b`、`a - b`、`tostring(a)` | 元方法 `__add` / `__sub` / `__tostring` |
| `Counter.new(n)`，`c:inc(step)` `c:dec(step)` `c:get()` `c:reset()` | 有状态 C++ 对象 |
| `cpp.standard()` `cpp.compiler()` `cpp.add(a, b)` `cpp.concat(s1, s2)` | C++ 侧工具函数 |
| `host.name()` `host.uptime_ms()` | 宿主信息 |
| `host.parse_number(s)` | C++23 `std::expected` + `std::from_chars` 解析，返回 `(值)` 或 `(nil, 错误)` |
| `host.make_accumulator(init)` | 闭包持有 C++ 状态（userdata 作 upvalue，`__gc` 自动析构） |
| `host.get_engine()` | 访问 C++ 侧已有对象·方式 B：userdata 只存 `Engine*`（宿主拥有，无 `__gc`） |
| `host.get_engine_shared()` | 方式 C：userdata 存 `shared_ptr<Engine>` 拷贝（共享所有权，`__gc` 减计数） |
| `e.name` `e.count` | Engine 字段读取 |
| `e:get_name()` `e:tick()` `e:get_count()` `e:reset()` | Engine 方法（两种 userdata 共用） |

验证：`build\sandbox.exe sandbox\demo.lua`（预期全部输出正常，退出码 0）。

## 扩展方式

在 `sandbox/main.cpp` 的 `capella::open_cpp_api()` 中注册新的 C/C++ 接口：
标准做法是 userdata + metatable（参考 `Vec3`），或纯函数表（参考 `cpp`/`host`）。
