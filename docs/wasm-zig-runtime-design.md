# Capella — Zig/WebAssembly 脚本运行时：反射驱动的 C API 自动生成方案

> 目标：把 **Zig 当作脚本语言**嵌入引擎。脚本编译为 WebAssembly，在宿主内嵌的
> WAMR(wasm-micro-runtime) 里执行；脚本可调用**全部已反射的 C++ API**，无需
> 手写任何绑定代码。
>
> 全部机制围绕一个事实展开：**WebAssembly 只有 C ABI**（基本类型 + 线性内存），
> 而反射注册表里是 C++ 签名（类/引用/string/重载/默认参数）。本文档描述两者
> 之间的"数据驱动调用桥"。

---

## 1. 总体架构

```
┌────────────────────────────────────────────────────────────────────┐
│  C++ 宿主 (Capella engine, C++23)                                   │
│                                                                    │
│  ┌──────────────────────────────┐   ┌───────────────────────────┐  │
│  │ infra::reflect 注册表        │   │ 演示 API (DemoApi.hpp)     │  │
│  │  TypeMeta: 构造器/方法组/    │◀──│  Vec3/Counter/Entity/      │  │
│  │  字段/属性/枚举/模块         │   │  Engine/IntList/LogLevel   │  │
│  └──────────────┬───────────────┘   │  + 3 个自由函数模块        │  │
│                 │ REFL_TYPE/     └───────────────────────────┘  │
│                 │ REFL_ENUM/registerWasmModule                  │
│  ┌──────────────▼───────────────────────────────────────────────┐  │
│  │ WasmHostABI (WasmHost.hpp)  ← 本方案核心: 烘焙器               │  │
│  │  bake() 把每个 C++ API 元素烘焙成:                              │  │
│  │   ApiEntry{ apiId, SlotPlan[], Invoker, 返回形态 }             │  │
│  │  + HandleTable(i64 句柄 → 宿主对象)                            │  │
│  │  + 固定 C thunk: cap_dispatch0..8 / cap_release / ...          │  │
│  │  + 生成 Zig 绑定文本 → script/binding/capella.zig              │  │
│  └───────┬───────────────────────────────┬───────────────────────┘  │
│          │ NativeSymbol[] (env 模块)      │                          │
│  ┌───────▼──────────────┐    ┌───────────▼───────────────────────┐  │
│  │ WasmRuntime (WAMR)    │    │ ZigToolchain                      │  │
│  │ init→load→instantiate │    │ 生成 build.zig → zig build        │  │
│  │ →call _start          │    │ → script/wasm/bin/*.wasm          │  │
│  └───────┬───────────────┘    └───────────────────────────────────┘  │
└──────────┼───────────────────────────────────────────────────────────┘
           │ import "env" (cap_dispatchN / cap_release / cap_log ...)
┌──────────▼───────────────────────────────────────────────────────────┐
│ Zig 脚本 (script/src/*.zig)                                          │
│  @import("capella")  ← 宿主生成的绑定: 类型/枚举/包装函数/apiId 常量   │
└───────────────────────────────────────────────────────────────────────┘
```

一次启动的全流程（`sandbox/Main.cpp`）：

```
TypeRegistry::bootstrap()            → 反射引导(declare/define/resolve)
registerWasmModule("demo_math",...)  → 自由函数模块
WasmHostABI::bake()                  → 反射 → C ABI 映射表 + 句柄表 + 符号表
write script/binding/capella.zig     → 与宿主同一数据源的 Zig 绑定
write script/build.zig               → 宿主扫描 src/*.zig 生成的构建脚本
zig build --prefix script/wasm       → 字节码缓存(增量; 无编译器则用缓存)
WasmRuntime::run(wasm)               → WAMR 加载/注入 native/调 _start
宿主断言                             → 校验脚本对 C++ 对象的真实副作用
```

---

## 2. 核心设计决策

### 2.1 为什么是"固定 thunk + 数据驱动"，而不是"每个函数生成一个 C 函数"？

反射数据是**运行期**的（`TypeRegistry` 在进程内随时可变、可热更）。运行期无法
生成真正的 C 函数。所以把"C API 面"压缩成 9 个固定 thunk，把**每个 API 元素的
差异**全部放进数据（`ApiEntry` 表）：

| 元素 | 固定部分(代码) | 数据部分(烘焙时生成) |
| --- | --- | --- |
| 调用入口 | `cap_dispatchN(env, fn, s0..s7)` | `apiId` + 槽位解释 |
| 参数还原 | 通用槽位 → `ValueRef` 循环 | `SlotPlan[]`(每槽形状) |
| 执行 | `CallFrame` + `Invoker`(反射已提供) | `Method.Invoke` 函数指针 |
| 结果编码 | 通用结果 → i64 循环 | 返回形状 |

这就是"由反射自动生成 C API"的运行时形态：**API 表就是生成的 C API**。

### 2.2 槽位模型（C ABI 的"类型系统"）

WASM 只认识 i32/i64/f32/f64 + 线性内存。方案把一切实参压成 **i64 槽位**，
f64 位重解释（bitcast），宿主按 `SlotPlan` 还原：

```
槽位类型        Zig 侧压槽                  C++ 侧还原
─────────      ──────────────────────       ─────────────────────────
标量 i64       @as(i64, x)  / @bitCast      slotToScalar(按形状宽度)
f32 位模式     @as(i64,@as(u32,@bitCast))   bit_cast<float>(低32位)
字符串入参     (addr,len) 两个 i64 槽       校验+addr_app_to_native+拷贝
对象           i64 句柄                      HandleTable::lookup
字符串出参     (buf,cap) 两个 i64 槽        两段式: 先查长度后写入
返回           i64(标量/句柄/字符串长度)    boxToSlot
```

统一 i64 槽位换来：Zig 侧 8 个 extern 声明、宿主侧 8 个 thunk、一个签名模板
`"(iI...I)I"`，其余全部由烘焙数据驱动。字符串选择 (addr,len) 而非 NUL 终结，
是为了不要求脚本侧分配带哨兵缓冲。

### 2.3 句柄表（对象跨边界）

C++ 对象不能进 wasm 线性内存，脚本只能持有 **i64 句柄**：

```
句柄 = (魔数 << 32) | (槽位 + 1)      // 魔数防伪造
槽位 = { TypeMeta*, ValueBox|裸存储, RefCount }
```

三种语义，`cap_release` 统一释放：

* **owned**：ctor 返回的对象，`release` 走 `TypeOps::Destroy` + aligned delete；
* **borrow**：`Engine::find()` 这类引用/指针返回，`release` 只释放
  `shared_ptr` 保活锚（借用返回自动继承 self 的锚，宿主对象与借用同生共死）；
* **global**：`installGlobal` 注入的宿主对象，脚本拿到的 borrow 句柄持有宿主
  锚的拷贝，脚本释放不影响宿主所有权。

### 2.4 错误通道

C++ 异常**绝不跨 C 帧**（thunk 边界全量 try/catch）。异常转成 `LastError`
字符串，脚本经 `cap_error_copy`（两段式缓冲）取回；同时返回 0/空值。WAMR 的
内存越界校验失败则直接 trap（沙箱语义，脚本 bug）。

---

## 3. 生成方案：C++ 伪代码

### 3.1 烘焙器（反射 → API 表 + 符号表 + Zig 文本）

```cpp
// ── 伪代码: WasmHostABI::bake() ──────────────────────────────────────
std::string WasmHostABI::bake() {
    Apis.clear();

    // ① 遍历注册表的每一个已发布类型
    for (const TypeMeta *Meta : TypeRegistry::instance().allTypes()) {
        if (Meta->Kind == Enum) continue;            // 枚举值直接写进 Zig 常量
        std::string TN = sanitize(Meta->Name);       // "Vec3"

        // 构造器 → Vec3_new / Vec3_new_zero
        for (const ConstructorMeta &Ctor : Meta->Constructors)
            bakeCallable(TN + "_new" + suffix(Ctor.Name),
                         Ctor.Params, Ctor.Invoke, /*Ret=*/Handle, ...);

        // 方法组 → Vec3_add; 重载 → Vec3_log, Vec3_log_o2
        for (const OverloadGroup &G : Meta->Methods)
            for (i, const MethodMeta &M : G.Overloads)
                bakeCallable(TN + "_" + G.Name + overloadSuffix(i),
                             M.Params, M.Invoke, M.ReturnShape,
                             M.IsStatic ? Static : Method, ...);

        // 字段 → Vec3_get_x / Vec3_set_x(走 FieldAccess 函数对)
        for (const FieldMeta &F : Meta->Fields)
            bakeField(Meta, TN, F);

        // 属性 → Entity_get_health / _set_health(映射到 getter/setter 方法)
        for (const PropertyMeta &P : Meta->Properties)
            bakeProperty(Meta, TN, P);
    }

    // ② 模块自由函数 → fn_demo_math_clamp
    for (const ModuleMeta *Mod : wasmHostRegisteredModules())
        for (const OverloadGroup &G : Mod->Functions)
            bakeCallable("fn_" + Mod->Name + "_" + G.Name, ...);

    // ③ 注入的宿主对象 → engine() 返回 borrow 句柄
    for (const GlobalSlot &G : Globals)
        push ApiEntry{ ApiKind::Global, Meta=G.Meta, Ret=Handle, RetLeaf=G.Meta };

    // ④ WAMR native 符号表(固定 thunk, 签名 "(iI...I)I")
    buildNativeSymbols();

    // ⑤ 与宿主同一数据源的 Zig 绑定文本
    ZigSource = generateZigSource();
}
```

```cpp
// ── 伪代码: 单个 API 元素的烘焙 ───────────────────────────────────────
void bakeCallable(Name, Params, Invoke, RetShape, Kind, Meta, ...) {
    ApiEntry E;
    E.Id   = Apis.size();                  // apiId = 烘焙顺序号(Zig 侧常量)
    E.Name = Name;
    E.Kind = Kind;                         // Ctor/Method/Static/FieldGet/...
    E.Invoke = Invoke;                     // 反射已生成的类型擦除调用指针
    E.HasSelf = (Kind 需要 self 句柄);

    // 每个 C++ 参数 → 一个 SlotPlan
    for (const ParamMeta &P : Params) {
        switch (abiKindOf(P.Shape)) {      // 按形状分类(下钻 引用/指针)
            case Scalar: E.Slots += { 'I', P.Shape, leaf };  // 1 槽
            case String: E.Slots += { 'S', P.Shape, leaf };  // 2 槽 (addr,len)
            case Handle: E.Slots += { 'I', P.Shape, leaf, P.Nullable };
            case Unsupported: warn(skip);  // 智能指针/容器/optional → 跳过并警告
        }
    }

    // 返回形态
    switch (abiKindOf(RetShape)) {
        case Void/Scalar/Handle: ...
        case String:  E.Ret = String;
                      E.Slots += { 'B' };  // 自动附加出参缓冲 (buf,cap)
    }
    Apis.push_back(E);
}
```

### 3.2 C thunk（固定 9 个 extern "C" 函数）

```cpp
// ── 伪代码: C 侧入口(真实实现见 WasmHost.hpp) ─────────────────────────
extern "C" uint64_t cap_dispatch3(wasm_exec_env_t env,
                                  uint32_t fn, uint64_t s0, uint64_t s1, uint64_t s2) {
    uint64_t slots[] = {s0, s1, s2};
    return WasmHostABI::current().dispatch(env, fn, slots, 3);
}
// WAMR 注册: { "cap_dispatch3", cap_dispatch3, "(iIII)I", NULL }
//   —— exec_env 不占签名字母(总是隐式第一参), 'i'=fn, 'I'=i64 槽, 返回 'I'
```

### 3.3 统一分派（数据驱动的"绑定函数体"）

```cpp
// ── 伪代码: WasmHostABI::dispatch —— 所有 C++ API 的运行时出口 ─────────
uint64_t dispatch(env, fn, slots, n) {
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(env);
    LastError.clear();
    try {
        const ApiEntry &api = Apis[fn];        // ① 查 API 表

        // ② 槽位 → 实参(ValueRef + 调用期临时存储)
        size_t cursor = 0;
        uint64_t selfHandle = api.HasSelf ? slots[cursor++] : 0;
        std::vector<ValueRef> args;
        char *outBuf = nullptr; uint64_t outCap = 0;

        for (const SlotPlan &plan : api.Slots) {
            switch (plan.Kind) {
            case 'I': {                          // 标量 / 句柄
                uint64_t v = slots[cursor++];
                if (isHandleShape(plan.Shape)) {
                    auto lk = Handles.lookup(v); // 句柄 → 对象指针
                    if (!lk.Data) return fail("invalid handle");
                    args += ValueRef{lk.Meta, lk.Data, lk.KeepAlive...};
                } else {
                    slotToScalar(v, shape(plan.Shape), scratch8bytes);
                    args += ValueRef{nullptr, scratch8bytes, ...};
                }
            }
            case 'S': {                          // 字符串入参 (addr,len)
                uint64_t addr = slots[cursor++], len = slots[cursor++];
                // 沙箱: 先校验线性内存范围再转换宿主地址
                if (!wasm_runtime_validate_app_addr(inst, addr, len))
                    return fail("string out of bounds");
                const char *p = wasm_runtime_addr_app_to_native(inst, addr);
                args += 按形状包装: std::string 临时 / string_view / char*;
            }
            case 'B': {                          // 字符串出参缓冲
                uint64_t buf = slots[cursor++]; outCap = slots[cursor++];
                outBuf = buf ? validated(buf, outCap) : nullptr;
            }
            }
        }

        // ③ 组装反射调用帧并执行(Invoker 是注册期生成的类型擦除胶水)
        CallFrame frame{ .Self=..., .Args=args, .Result=&result, .Scratch=&scratch };
        switch (api.Kind) {
        case Ctor:      // 构造: Self 指向 aligned 新内存 → 完成后装箱
            frame.Self = ::operator new(Meta->Size, align(Meta->Alignment));
            api.Invoke(frame);
            return Handles.createRaw(Meta, frame.Self);   // owned 句柄
        case FieldGet:  api.Field->Access.Get(self, result);  break;
        case FieldSet:  api.Field->Access.Set(self, args[0]); break;
        case Global:    return Handles.create(Meta,
                            ValueBox::borrow(Meta, G.Ptr, false, G.Anchor));
        default:        // Method/Static/Function/Property
            frame.SelfAnchor = self 的保活锚;   // 借用返回自动继承
            api.Invoke(frame);                  // C++ 异常在此捕获
        }

        // ④ 结果 → i64(标量位模式 / 句柄 / 字符串长度)
        return boxToSlot(api, result, outBuf, outCap);
    }
    catch (const std::exception &e) {            // 异常隔离墙: 绝不跨 C 帧
        LastError = "C++ exception: " + e.what();
        return 0;                                // 脚本经 cap_error_copy 取回
    }
}
```

### 3.4 句柄表

```cpp
// ── 伪代码: HandleTable ───────────────────────────────────────────────
uint64_t create(TypeMeta *meta, ValueBox &&box) {
    // owned/borrow/shared 统一装箱; 句柄 = (Magic << 32) | (slot + 1)
    return store({meta, std::move(box), RefCount = 1});
}
uint64_t createRaw(TypeMeta *meta, void *mem) {
    // 构造器路径: 对象已在 mem 构造, 槽位记录"析构 + aligned delete"职责
}
Lookup lookup(uint64_t id) {
    // 魔数 + 槽位检查 → {Meta, Data, Kind, KeepAlive, IsConst}
}
void release(uint64_t id) {
    // RefCount → 0: owned 走 TypeOps::Destroy; borrow 只释放锚
}
```

### 3.5 Zig 绑定文本生成（与宿主同一数据源）

```cpp
// ── 伪代码: generateZigSource() —— 产出 script/binding/capella.zig ─────
std::string generateZigSource() {
    Z += "extern fn cap_dispatch0(api: u32) i64;\n ... cap_dispatch8\n";
    Z += "extern fn cap_release(h: i64) void;\n";
    Z += "extern fn cap_error_copy(buf: i64, cap: i64) i64;\n";
    Z += "extern fn cap_log(addr: i64, len: i64) void;\n";
    Z += 固定缓冲分配器(字符串出参/错误拷贝) + log()/lastError() 工具;

    for (const ApiEntry &E : Apis)
        Z += "pub const api_" + E.Name + ": u32 = " + E.Id + ";\n";  // apiId 常量

    // 枚举: 反射枚举项 → Zig enum(i64)
    for (每个枚举 Meta)
        Z += "pub const LogLevel = enum(i64) { Debug = 0, ... };\n";

    // 类型: struct { handle: i64 } + release 方法
    for (每个类 Meta)
        Z += "pub const Vec3 = struct { handle: i64, pub fn release(...) ... };\n";

    // 包装函数: 槽位表达式由形状规则生成(与宿主 slotToScalar 镜像)
    for (const ApiEntry &E : Apis) {
        // 参数: p0: f64 / p1: []const u8 / self: Vec3 ...
        // 压槽: f64 → @bitCast(p0); 字符串 → @intFromPtr(p.ptr), p.len
        //       f32 → @as(i64, @as(u32, @bitCast(p0))); 句柄 → p.handle
        // 返回: i64 → @bitCast/@truncate 链 / .{ .handle = v } / 两段式字符串
        Z += "pub fn Vec3_add(self: Vec3, p1: Vec3) Vec3 {\n";
        Z += "    return .{ .handle = cap_dispatch2(api_Vec3_add, "
             "self.handle, p1.handle) };\n";
        Z += "}\n";

        // 字符串返回: 两段式(先 (buf=0,cap=0) 查长度, 再写缓冲)
        // 默认参数: 反射 DefaultLiteral → Engine_spawn_default(...) 重载
    }
}
```

宿主的 `slotToScalar` 与生成的 Zig 压槽规则是**镜像关系**，由同一份形状元数据
推导，两侧不会漂移。

---

## 4. Zig 侧（script/ 目录）

```
script/
├── build.zig               # 宿主扫描 src/*.zig 后生成(新增脚本自动生效)
├── binding/
│   └── capella.zig         # 宿主烘焙后生成: 类型/枚举/apiId/包装函数
├── src/                    # 用户脚本(每个文件一个 wasm 模块)
│   ├── demo_hello.zig      # 自由函数/字符串/枚举/错误通道
│   ├── demo_math.zig       # 值类型/字段/静态/命名构造器/有状态计数器
│   └── demo_engine.zig     # 注入对象/借用返回/属性/重载/默认参数/容器/异常
└── wasm/                   # 字节码缓存(zig build --prefix 输出; git 忽略)
    └── bin/<name>.wasm
```

* 每个脚本 `pub fn main() void` → wasm 导出 `_start`（宿主调用入口）；
* `build.zig` 由宿主生成（Zig 0.17 的 `std.Io` 重构后目录扫描很繁琐，且
  "宿主驱动生成"更符合本方案哲学）；目标 `wasm32-freestanding`，
  `export_memory = true`、`stack_size = 256KB`；
* zig 编译器**由宿主定位**（`--zig` 参数 > `CAPELLA_ZIG` 环境变量 > PATH），
  仓库不附带；找不到编译器时回退到已缓存字节码（`--no-compile` 同效）。

脚本写法（用户视角）：

```zig
const capella = @import("capella");

pub fn main() void {
    var a = capella.Vec3_new(1, 2, 3);
    defer a.release();                       // owned 句柄: 析构宿主对象
    var engine = capella.engine();           // 宿主注入对象(borrow)
    defer engine.release();                  // 只释放保活锚
    const hp = capella.Entity_get_health(capella.Engine_find(engine, "hero"));
    ...
}
```

---

## 5. 安全边界

| 边界 | 机制 |
| --- | --- |
| 内存沙箱 | 字符串/缓冲读写前 `wasm_runtime_validate_app_addr` + `addr_app_to_native`；越界 → trap |
| 指令沙箱 | WAMR 解释器（栈检查/内存边界/调用边界） |
| API 白名单 | 脚本只能触达烘焙表内的 apiId；魔数句柄防伪造；无任意指针构造 |
| 异常隔离 | 每个 thunk 边界 try/catch，C++ 异常不跨 C 帧（infra 异常 → LastError 通道） |
| 生命周期 | owned/borrow 区分；借用返回自动继承 self 的 shared_ptr 锚；句柄释放走引用计数 |

---

## 6. 目录与文件

| 文件 | 职责 |
| --- | --- |
| `sandbox/WasmHost.hpp` | 烘焙器：API 表/槽位计划/句柄表/固定 thunk/Zig 文本生成 |
| `sandbox/WasmEngine.hpp` | WAMR 封装(init/load/instantiate/_start) + Zig 工具链/字节码缓存 |
| `sandbox/DemoApi.hpp` | 演示 C++ API(REFL_TYPE/ENUM + registerWasmModule) |
| `sandbox/Main.cpp` | 全流程 demo：引导→烘焙→生成→编译→运行→宿主断言 |
| `script/build.zig` | 生成的构建脚本(仓库保留一份, 宿主每次重写) |
| `script/binding/capella.zig` | 生成的绑定(仓库保留最新烘焙结果) |
| `script/src/*.zig` | 用户脚本 |
| `script/wasm/` | 字节码缓存(忽略) |

## 7. 本方案顺带修复的 infra::reflect 缺陷

1. `TypeShape::shapeKeyOf` 不含 `Pointee` → `const T&` 与 `const U&` 形状
   错误合并（驻留槽 Pointee 被首个占用者决定）——已改为递归混入 Pointee 键；
2. `Registry::internShapeUnlocked` 递归驻留 Pointee 时 `Shapes` 扩容使 `Slot`
   引用失效 → Pointee 永远写不进槽——已改为按索引回写；
3. `Invoker::writeResult` 对未注册类值返回（如 `std::string`）直接抛错——
   已改为装箱为独占所有权载荷（消费端按返回形状解释）。

## 8. 已知限制与扩展方向

* 槽位上限 8/调用（可扩 thunk 族）；`std::shared_ptr/optional/vector` 等
  智能指针/容器/optional 形态的参数与返回在 ABI 层跳过并警告（建议经句柄
  包装类暴露，如演示的 `IntList`）；
* 值语义 `std::string` 参数需写成 `const std::string&`（反射 Invoker 的
  值参数路径要求类型已注册）；
* 脚本 guest 分配器是固定 256KB 缓冲（字符串返回值/错误拷贝），可换
  `wasm_page_allocator`（memory.grow，需要 `export_memory`，已开启）；
* 后续可加：注册表 `addListener` 热更绑定、多实例沙箱隔离、指令预算/超时。

## 9. 注册体验：统一注册宏（一个概念一个宏 + 选项 tag）

历次演进的痛点（名字与符号两处输入 / 后缀组合爆炸 `_NS`/`_MODULE`/`_FULL` /
`CTOR0` 预处理器局限泄漏）最终收敛为一套 API：**每个概念只有一个入口宏，
选项与条目是同一列表里的类型化 tag，任意顺序**；命名空间固定第 2 参（纯
字符串字面量，编译期身份依赖它）。

```cpp
// 类: 导出名 = 标识符本身(#Fn), 成员指针 = &reflect_self::Fn —— 不可漂移;
// 拼错标识符 = 编译错误。选项(MODULE_NAME/BASE/ATTRS)与条目任意混排。
REFL_TYPE(Vec3, "capella::demo",
    MODULE_NAME("demo"),                        // 模块归属(所有权标签)
    BASE(SomeBase),                        // 基类(默认无)
    FN_PARAMS((::infra::attrDoc("Vec3"))),     // 类型级属性(默认空)
    CTOR(CTOR_PARAMS((float, float, float))),   // 匿名带参构造
    CTOR(CTOR_NAME("zero")),            // 具名默认构造
    FIELD(x),                              // 字段名即导出名
    METHOD(add),                           // 实例/静态自动区分
    METHOD(spawn, FN_PARAMS((DEFAULT_VALUE(100)))),  // 默认参数
    METHOD("log",                          // 重载: 显式名+指针(3 参)
        static_cast<void (reflect_self::*)(const std::string &) const>(
            &reflect_self::log),
        FN_PARAMS()),
    PROPERTY(health, getHealth, setHealth)) // 属性对

// 枚举(命名空间作用域, Type 写短名)
REFL_ENUM(LogLevel, int64_t, "capella::demo", "demo", (),
             (Debug, 0), (Info, 1), (Warn, 2), (Error, 3))

// 模块容器(自由函数 + 捕获 lambda)
REFL_MODULES(game_math, "capella::game", "game.math", (),
    FUNCTION(clamp),
    FUNCTION("lerp2", &game::lerp, FN_PARAMS()),
    // lambda 条目: 参数/返回/noexcept/const/mutable 全部从闭包类型自动萃取,
    // 捕获状态在注册期拷贝进静态存储(LambdaReg<L>); 泛型 lambda 编译期诊断
    LAMBDA("scaled", [Scale](double X) noexcept { return X * Scale; }))
```

设计边界（为什么不是"声明处零列表"）：

* C++23 属性可忽略且不可枚举，"标在声明上方"收集不到；唯一能散落式收集的
  friend 注入 + stateful counter 技巧在 MSVC 上不可靠；
* C++26 `[[reflect]]` 是终局方案（infra 已预留生产者位）；本机 MSVC 19.51
  尚无 `<meta>` 头，届时只需新增生产者，`TypeMeta` IR 与全部消费端零改动；
* "忘了把新方法加进列表"这一错误模式仍存在，代价是省不掉的——宏无法看到
  未写入列表的成员；缓解手段是让列表足够短（一个标识符/条目）。

## 10. 两层架构：命名空间与属性的分层处理

```
底层(infra::reflect) —— 如实保存 C++ 语义, 不知道 Zig 的存在
  ├─ 类型: TypeMeta.Namespaces 逐层段 + Id.QualifiedName
  │   规范形式 = 使用者手动声明限定名(见下"手动命名空间声明");
  │   便捷形式 = 编译期 __FUNCSIG__/__PRETTY_FUNCTION__ 自动提取
  ├─ 模块: ModuleMeta.Namespaces(手动声明) + 注册表按限定名索引
  │        findModuleQualified("capella::demo::demo_math") 与
  │        findModuleQualified("capella::other::demo_math") 互不冲突
  └─ 属性: AttributeSet = C++23 阶段"声明 tag"的手动通道
           (C++23 编译器忽略的属性在动态反射里手动传; C++26 生产者
            把声明属性翻译成相同键, 消费端不感知差异)

上层(WasmHostABI 生成器) —— 把命名空间语义退化为 Zig 结构体语义
  ├─ 命名空间容器树: capella::demo::Vec3 → pub const demo = struct {
  │     pub const Vec3 = struct { handle, release, api 常量, 方法... } }
  ├─ 同名类消歧: capella::other::Vec3 → other.Vec3(与 demo.Vec3 并存)
  ├─ 同名模块消歧: 模块容器挂在命名空间容器下(demo.demo_math / other.demo_math)
  ├─ 容器内方法用 @This() 表达自身类型; 跨容器引用用全路径(顶层容器可见)
  ├─ 唯一短名兼容层: 短名全局唯一时生成别名与旧式包装函数(转发到容器);
  │   重名(如 Vec3)不生成别名, 脚本使用全路径
  ├─ 根命名空间剥离: RootNs = "capella" 段不进入容器树(可配置)
  ├─ Zig 保留字保护: 段名/类型名命中关键字(error/fn/type/std...)追加 "_"
  ├─ TypeOps 自动桥接: operator== / operator<< 无需注册条目 —— 按 HasEquals/
  │   HasToString 特征位自动生成 eq()/toString() 脚本 API(合成 ApiKind)
  └─ 路径单射断言: bake 期检查容器路径不碰撞, 撞了报错并跳过重复项
```

**手动命名空间声明（严格可移植路径）**：C++26 之前 ISO 标准不存在"编译期
获取类型名"的接口（`source_location::function_name` / `typeid().name` 均为
运行期、内容实现定义），因此严格可移植的唯一路径是**使用者显式声明**：

```cpp
REFL_TYPE(Vec3, "capella::demo", ...)   // Ns 固定第 2 参, 必选手动声明
// 展开: reflect_qualified = "capella::demo" "::" "Vec3"   ← 纯字面量拼接, 零编译器扩展
// 交叉校验(默认): 注册期运行时比对内建提取, 不一致 → stderr + ValidationErrors
// 交叉校验(opt-in): -DNS_STRICT_CHECK → 编译期 static_assert(CI 用;
//   编辑器前端(clangd/IntelliSense)求值内建宏不可靠, 故默认不生成 static_assert)
```

- 手动串同时驱动两层：运行期 `TypeId.QualifiedName`/`Hash` 与编译期
  `typeHashOf`/形状驻留键（`reflectQualifiedNameOf<T>()` 优先读
  `T::reflect_qualified`，回退内建提取）；
- 内建宏降级为两处小角色：static_assert 拼写校验 + 未注册类型出现在签名里
  的形状哈希兜底（该场景本就有"unregistered dependency leaf"校验警告）；
- C++26 `std::meta` 落地后两层一起换到语言内建（Producer26），消费端零改动。

语义转换的边界（为什么这个退化是安全的）：C++ namespace 的**定义语义**
（编译期无值、可跨 TU 重开、可匿名）在映射中丢失——但消费端本就不用它们；
**使用语义**（分组、消歧、限定名解析 `a::b::C` → `a.b.C`）被容器一一对应
保留，且 Zig 语言本身只有容器一种作用域机制（"文件即结构体"），因此这是
目标语言内的规范形态而非变通。需警惕的是两点：① 反射的 Module 是所有权
标签而非作用域，只挂进命名空间树做**命名**（消歧），注册簿记仍在注册表；
② 扁平改名（`::`→`_`）是 lossy 的（`a_b::C` vs `a::b_C` 歧义），嵌套容器
是结构性单射，这正是嵌套方案在正确性上强于扁平前缀方案的原因。
