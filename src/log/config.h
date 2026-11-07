// Compile-time log prefix. Edit before building; every field except the
// message comes from the compiler at each call site:
//   {level}  TRACE / DEBUG / INFO / WARNING / ERROR
//   {class}  compiler-injected function signature (namespace::Class::method)
//   {file}   source file basename
//   {line}   source line

#pragma once

#include <string_view>

namespace otter::log {

inline constexpr std::string_view prefix_format =
    "[{level}] [{class}|{file}:{line}] ";

} // namespace otter::log
