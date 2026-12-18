#pragma once

#include <iosfwd>
#include <span>
#include <string_view>

namespace ksim {

// Entry point of the `ksim` command, separate from main() so tests can drive it in-process.
// Returns 0 on success, 2 on bad input or usage, 1 on an internal error.
int run_cli(std::span<const std::string_view> args, std::ostream& out, std::ostream& err);

}  // namespace ksim
