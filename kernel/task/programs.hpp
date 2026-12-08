#pragma once

namespace kernel::programs {

inline constexpr char shell_path[] = "/bin/sh";
inline constexpr char smoke_path[] = "/kernel-smoke";

bool install_shell();
bool install_smoke();

} // namespace kernel::programs
