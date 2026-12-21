-- lua/greet.lua —— 演示：C++ 在运行时加载本脚本，并调用其中定义的函数
--
-- 用法（在项目根目录）:
--   build\sandbox.exe --call lua\greet.lua greet Capella
--   build\sandbox.exe --call lua\greet.lua add 2 3
--   build\sandbox.exe --call lua\greet.lua stats 2 3

print("== greet.lua 已加载并运行（脚本本体执行） ==")

---@param name string
---@return string
function greet(name)
    return "hello, " .. name
end

---@param a number
---@param b number
---@return number
function add(a, b)
    return a + b
end

--- 返回多个值，演示 --call 的 LUA_MULTRET 回显
---@param a number
---@param b number
---@return number sum
---@return number product
function stats(a, b)
    return a + b, a * b
end
