-- demo.lua —— 演示 sandbox 中 Lua 调用 C++ API
print("== Capella sandbox: C++ API 演示 ==")

-- cpp 模块：C++ 侧工具函数
print("C++ 标准:", cpp.standard(), "| 编译器:", cpp.compiler())
print("cpp.add(2, 3)        =", cpp.add(2, 3))
print("cpp.concat('C++', '23') =", cpp.concat("C++", "23"))

-- host 模块：宿主信息
print("host.name()          =", host.name())
print("host.uptime_ms()     =", host.uptime_ms(), "ms")
local n, err = host.parse_number("  42.5  ")
print("host.parse_number('  42.5  ') =", n, err)
local n2, err2 = host.parse_number("abc")
print("host.parse_number('abc') ->", n2, err2)

-- Vec3：C++ 结构体 userdata
local a = Vec3.new(1, 2, 3)
local b = Vec3.new(4, 5, 6)
print("a                    =", a)
print("a.x, a.y, a.z        =", a.x, a.y, a.z)
print("a + b                =", a + b)
print("a - b                =", a - b)
print("a:dot(b)             =", a:dot(b))
print("a:cross(b)           =", a:cross(b))
print(string.format("a:length()           = %.6f", a:length()))
print("Vec3.origin()        =", Vec3.origin())

-- Counter：有状态 C++ 对象
local c = Counter.new(10)
c:inc()
c:inc(5)
c:dec(2)
print("Counter(10)->inc,inc(5),dec(2) =", c:get(), "| tostring:", c)

-- 闭包持有 C++ 状态（userdata 作 upvalue，闭包被 GC 时自动析构）
local acc = host.make_accumulator(100)
print("make_accumulator(100):", acc(1), acc(2), acc(3))

-- Engine：Lua 访问 C++ 侧"已有"的对象（两种方式指向同一个底层对象）
local e_ref = host.get_engine()          -- 方式 B: 引用型 userdata（宿主拥有对象）
local e_sp  = host.get_engine_shared()   -- 方式 C: shared_ptr userdata（共享所有权）
print("engine: name =", e_ref.name, "| count =", e_ref.count)
e_ref:tick(); e_ref:tick()
print("引用型 tick 两次后 :", e_ref:get_count(), "|", e_ref)
e_sp:tick()
print("shared 视角的 count:", e_sp:get_count(), "（和引用型是同一个对象）")
e_ref:reset()
print("reset 后 count      :", e_sp:get_count())

-- 纯 Lua 性能小测（1e7 次循环加法）
local t = os.clock()
local s = 0
for i = 1, 10000000 do s = s + i end
print(string.format("Lua 循环 1e7 次耗时: %.3f s (s = %d)", os.clock() - t, s))

print("== 演示结束 ==")
