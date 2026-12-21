---@meta

-- =============================================================================
--  Capella sandbox —— C++ 宿主注入 API 的类型声明（EmmyLua 注解桩文件）
--
--  host / cpp / Vec3 / Counter / Engine 这些全局量由 C++ 宿主在运行时注册
--  （见 sandbox/main.cpp 的 capella::open_cpp_api），静态分析器解析不到，
--  本文件用注解补齐类型信息，让 IDE 能对 Lua 代码补全与检查。
--
--  ⚠ 本文件仅供静态分析，不要把它当脚本在 sandbox 里 require/运行。
--
--  接入方式:
--    * VSCode + lua-language-server: 根目录 .luarc.json 已把本目录加为 library
--    * CLion / JetBrains（Lua / EmmyLua 插件）: 把 lua/annotations 加为 Lua 库
-- =============================================================================

---@class Vec3
---@field x number
---@field y number
---@field z number
---@operator add(Vec3): Vec3
---@operator sub(Vec3): Vec3
Vec3 = {}

---@param x? number
---@param y? number
---@param z? number
---@return Vec3
function Vec3.new(x, y, z) end

---@return Vec3
function Vec3.origin() end

---@param o Vec3
---@return Vec3
function Vec3:add(o) end

---@param o Vec3
---@return Vec3
function Vec3:sub(o) end

---@param o Vec3
---@return number
function Vec3:dot(o) end

---@param o Vec3
---@return Vec3
function Vec3:cross(o) end

---@return number
function Vec3:length() end

---@return Vec3
function Vec3:clone() end

---@class Counter
Counter = {}

---@param init? integer
---@return Counter
function Counter.new(init) end

---@param step? integer
function Counter:inc(step) end

---@param step? integer
function Counter:dec(step) end

---@return integer
function Counter:get() end

function Counter:reset() end

---@class Engine
---@field name string
---@field count integer
Engine = {}

---@return string
function Engine:get_name() end

function Engine:tick() end

---@return integer
function Engine:get_count() end

function Engine:reset() end

--- C++ 侧工具函数模块
cpp = {}

---@return string
function cpp.standard() end

---@return string
function cpp.compiler() end

---@param a number
---@param b number
---@return number
function cpp.add(a, b) end

---@param s1 string
---@param s2 string
---@return string
function cpp.concat(s1, s2) end

--- 宿主信息与高级绑定
host = {}

---@return string
function host.name() end

---@return integer
function host.uptime_ms() end

---@param s string
---@return number|nil value 解析成功时的数值
---@return string|nil err  解析失败时的错误信息
function host.parse_number(s) end

---@param init? integer
---@return fun(delta?: integer): integer
function host.make_accumulator(init) end

---@return Engine
function host.get_engine() end

---@return Engine
function host.get_engine_shared() end

--- 脚本模式下的命令行参数表（sandbox.exe script.lua a b ...）
---@type table<integer, string>
arg = {}

-- =============================================================================
-- 反射注入示例（luacpp::Class 注册的类型, 见 sandbox/reflect_demo.lua）
-- =============================================================================

---@class Point
---@field x number
---@field y number
Point = {}
---@param x? number
---@param y? number
---@return Point
function Point.new(x, y) end
---@return number
function Point:length() end
---@param o Point
---@return Point
function Point:add(o) end

---@class Line
---@field a Point
---@field b Point
Line = {}
---@param x1 number
---@param y1 number
---@param x2 number
---@param y2 number
---@return Line
function Line.new(x1, y1, x2, y2) end
---@return number
function Line:length() end
---@return Point
function Line:midpoint() end

---@class Thermometer
---@field celsius number
---@field fahrenheit number
Thermometer = {}
---@param c? number
---@return Thermometer
function Thermometer.new(c) end

---@class GameConfig
---@field width integer
---@field height integer
---@field title string
GameConfig = {}

---@class Database
---@field name string
Database = {}
---@param s string
function Database:add_log(s) end
---@return integer
function Database:size() end
---@param i integer
---@return string
function Database:at(i) end

---@class Color
Color = { Red = 0, Green = 1, Blue = 2 }

---@class sandbox_utils
sandbox_utils = {}
---@return integer
function sandbox_utils.now_ms() end
---@param v number
---@param lo number
---@param hi number
---@return number
function sandbox_utils.clamp(v, lo, hi) end

---@type GameConfig
config = {}
---@type Database
database = {}

--- host.report: 从 C++ 侧打印宿主对象当前状态
function host.report() end
