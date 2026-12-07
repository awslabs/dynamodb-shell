// Copyright 2026 ddbsh reimplementation contributors.
// SPDX-License-Identifier: Apache-2.0
//
// version.hpp — the reimplementation's project version.
//
// The reimplementation carries a single project version. The numeric
// components are configured from CMake (project VERSION) via
// version_config.hpp; the string form drops a zero tweak segment and then a
// zero patch segment, never the minor, matching the original's convention
// (0.8.1.0 -> "0.8.1", 0.9.0.0 -> "0.9").

#ifndef DDBSH_VERSION_HPP
#define DDBSH_VERSION_HPP

#include <string>

namespace ddbsh {

/// The project version string (e.g. "0.9.1"), trailing zero patch and tweak
/// segments trimmed.
std::string version();

}  // namespace ddbsh

#endif  // DDBSH_VERSION_HPP
