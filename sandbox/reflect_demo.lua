-- reflect_demo.lua —— infra::reflect 反射注入演示（任意 C++ 对象 -> Lua）
-- 运行: build\sandbox.exe sandbox\reflect_demo.lua

print("== 反射注入演示: 任意 C++ 对象 -> Lua ==")

-- 1) 值对象: 构造(owned) + 字段读写 + 方法（含反射类型参数与返回）
local p = Point.new(3, 4)
print("Point.new(3, 4)       =", p, "| length =", p:length())
p.x = 30
print("改 p.x=30 后           =", p)
local q = p:add(Point.new(0, 6))
print("p:add(Point.new(0,6))  =", q)

-- 2) 嵌套反射类型: Line 字段是 Point，方法返回 Point
local l = Line.new(0, 0, 3, 4)
print("Line 长度              =", l:length(), "| 中点 =", l:midpoint())
l.b.x = 6
print("改 l.b.x=6 后 l.b       =", l.b, "| 长度 =", l:length())

-- 3) 属性 get/set（getter/setter 方法对合成）
local t = Thermometer.new(100)
print("摄氏 100 -> 华氏       =", t.fahrenheit)
t.fahrenheit = 212
print("华氏 212 -> 摄氏       =", t.celsius)

-- 4) 枚举: Lua 侧常量表
print("Color.Red/Green/Blue   =", Color.Red, Color.Green, Color.Blue)

-- 5) 模块自由函数
print("sandbox_utils.clamp(5, 0, 10) =", sandbox_utils.clamp(5, 0, 10))
print("sandbox_utils.now_ms()        =", sandbox_utils.now_ms())

-- 6) 引用注入: config 是 C++ 宿主对象的"引用视图"
print("config(注入前)         :", config.width, "x", config.height, config.title)
config.width = 1920
config.title = "from lua"

-- 7) 带保活锚的引用注入: database 的借用返回(:at)自动继承锚
database:add_log("hello from lua")
database:add_log("second line")
print("database.size() =", database:size(), "| at(0) =", database:at(0), "| name =", database.name)

-- 8) 错误处理: 类型检查 / 构造参数 / 参数个数 / C++ 异常都被拦截成 Lua 错误
local ok1 = pcall(function() p.x = "oops" end)
print("字段写错类型被拦截     :", not ok1)
local ok2 = pcall(function() return Point.new("x") end)
print("构造参数错误被拦截     :", not ok2)
local ok3 = pcall(function() return p:add(1) end)
print("反射类型参数错误被拦截 :", not ok3)
local ok4 = pcall(function() return database:at(999) end)
print("C++ 异常转 Lua 错误    :", not ok4)

-- C++ 侧视角: 印证 Lua 修改的正是宿主对象
host.report()

print("== 反射注入演示结束 ==")
