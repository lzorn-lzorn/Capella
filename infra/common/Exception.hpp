#pragma once
// Exception.hpp —— infra/common 的最小兼容垫片。
//
// ⚠ 本文件不是真正的 infra/common/Exception.hpp（原仓库未随附）。
// 仅实现 infra::reflect 用到的两个抛出函数：
//   throwInvalidArgumentException / throwOutOfRangeException
// 语义: 格式化 "{...}" 模板字符串(与 std::format 相同)并抛标准异常。
// 引入完整 infra/common 后请删除本文件。

#include <format>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace infra {

template <typename... Args>
[[noreturn]] void throwInvalidArgumentException(
    const std::source_location& Loc, std::string_view Fmt, Args&&... args) {
    const std::string Msg =
        std::format("{}:{}: {}", Loc.file_name(), Loc.line(),
                    std::vformat(Fmt, std::make_format_args(args...)));
    throw std::invalid_argument(Msg);
}

template <typename... Args>
[[noreturn]] void throwOutOfRangeException(
    const std::source_location& Loc, std::string_view Fmt, Args&&... args) {
    const std::string Msg =
        std::format("{}:{}: {}", Loc.file_name(), Loc.line(),
                    std::vformat(Fmt, std::make_format_args(args...)));
    throw std::out_of_range(Msg);
}

}  // namespace infra
