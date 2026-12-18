/// Copyright 2026 The Ours Authors
///
/// Use of this source code is governed by a MIT-style
/// license that can be found in the LICENSE file or at
/// https://opensource.org/licenses/MIT

#ifndef OURS_PHYS_PHYSBOOT_HPP
#define OURS_PHYS_PHYSBOOT_HPP 1

#include <ours/compiler.hpp>

#include "physload.hpp"

namespace ours::phys {

/// physboot's module entry, declared to physload through PHYS_MODULE() in physboot.cpp. physload
/// finds it through the module descriptor, never by symbol; this declaration lets the definition
/// and the PHYS_MODULE() reference sit in the same translation unit.
[[noreturn]]
auto physboot_init(PhysLoadHandoff const &handoff) -> void;

} // namespace ours::phys

#endif // OURS_PHYS_PHYSBOOT_HPP
