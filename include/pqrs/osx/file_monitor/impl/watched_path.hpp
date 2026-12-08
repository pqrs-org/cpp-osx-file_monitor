#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <algorithm>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace pqrs::osx::file_monitor_impl {
[[nodiscard]] inline bool contains_path(const std::filesystem::path& ancestor,
                                        const std::filesystem::path& path) {
  return std::ranges::mismatch(ancestor, path).in1 == ancestor.end();
}

struct directory_step {
  std::filesystem::path path;
  bool traversable;

  bool operator==(const directory_step&) const = default;
};

struct watched_path {
  std::filesystem::path target;
  std::vector<std::filesystem::path> links;
  std::vector<directory_step> parent_steps;
  std::filesystem::path unresolved_prefix;
  bool waiting_for_link = false;

  [[nodiscard]] bool same_resolution(const watched_path& other) const {
    return target == other.target &&
           links == other.links &&
           parent_steps == other.parent_steps &&
           waiting_for_link == other.waiting_for_link;
  }

  [[nodiscard]] bool passes_through(const std::filesystem::path& directory) const {
    const auto under_directory = [&](const auto& path) {
      return contains_path(directory, path);
    };
    return under_directory(target) ||
           std::ranges::any_of(links, under_directory) ||
           std::ranges::any_of(parent_steps, [&](const auto& step) {
             return under_directory(step.path);
           });
  }
};

[[nodiscard]] inline watched_path resolve_watched_path(const std::string& file_path) {
  std::error_code error_code;
  const auto absolute_path = std::filesystem::absolute(file_path, error_code);
  if (error_code || file_path.empty()) {
    return {};
  }

  watched_path result;
  auto resolved_prefix = absolute_path.root_path();
  const auto input_components = absolute_path.relative_path();
  std::deque<std::filesystem::path> remaining_components(input_components.begin(), input_components.end());

  // Resolve each link separately so we can watch every link entry, including
  // directory links and chains whose final target does not yet exist.
  constexpr std::size_t max_symlink_hops = 40;
  while (!remaining_components.empty()) {
    auto component = std::move(remaining_components.front());
    remaining_components.pop_front();

    if (component == ".") {
      continue;
    }
    if (component == "..") {
      auto parent = resolved_prefix.parent_path();
      if (parent != resolved_prefix) {
        // The original path still needs this directory to traverse "..",
        // even though the directory is absent from the resolved target.
        const bool traversable = std::filesystem::is_directory(resolved_prefix / ".", error_code);
        result.parent_steps.push_back({std::move(resolved_prefix), traversable});
        resolved_prefix = std::move(parent);
      }
      continue;
    }

    auto entry = resolved_prefix / component;
    const auto link_target = std::filesystem::read_symlink(entry, error_code);
    if (error_code) {
      if (result.unresolved_prefix.empty() &&
          (error_code == std::errc::no_such_file_or_directory ||
           error_code == std::errc::not_a_directory)) {
        result.unresolved_prefix = entry;
      }
      resolved_prefix = std::move(entry);
      continue;
    }

    if (result.links.size() == max_symlink_hops) {
      return result;
    }
    result.links.push_back(std::move(entry));
    // Relative links keep the current parent as their starting point.
    if (link_target.is_absolute()) {
      resolved_prefix = link_target.root_path();
    }
    const auto target_components = link_target.relative_path();
    remaining_components.insert(remaining_components.begin(),
                                target_components.begin(),
                                target_components.end());
  }

  // Use the filesystem spelling for an existing target, including on volumes
  // where paths are case-insensitive.
  auto canonical = std::filesystem::canonical(resolved_prefix, error_code);
  result.target = error_code ? std::move(resolved_prefix) : std::move(canonical);
  return result;
}
} // namespace pqrs::osx::file_monitor_impl
