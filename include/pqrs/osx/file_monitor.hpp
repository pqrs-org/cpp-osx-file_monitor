#pragma once

// pqrs::osx::file_monitor v3.1.0

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::osx::file_monitor` can be used safely in a multi-threaded environment.

// Limitation:
//
// pqrs::osx::file_monitor signals `file_changed` slot just after the file is closed.
// Thus, we cannot use file_monitor to observe /var/log/xxx.log since
// these files are not closed while the owner process is running.

#include <CoreServices/CoreServices.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <pqrs/cf/array.hpp>
#include <pqrs/cf/string.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/filesystem.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <string>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pqrs::osx {
class file_monitor final : public dispatcher::extra::dispatcher_client {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  struct parameters final {
    std::vector<std::string> files;

    // Maximum file size in bytes. An unset value imposes no size limit.
    std::optional<size_t> max_file_size;
  };

  enum class availability {
    unavailable,
    available,
  };

  friend std::ostream& operator<<(std::ostream& stream, availability value) {
    switch (value) {
      case availability::unavailable:
        return stream << "unavailable";
      case availability::available:
        return stream << "available";
    }

    std::unreachable();
  }

  // A read-only snapshot. An empty pointer means the file is unavailable.
  using file_body_ptr = std::shared_ptr<const std::vector<uint8_t>>;

  // Signals (invoked from the dispatcher thread). Keep the connection
  // returned by connect() for as long as its callback should receive events.

  signal_slot::signal<void(const std::string& watched_file, availability availability)> watched_file_availability_changed;
  signal_slot::signal<void(const std::string& changed_file_path, file_body_ptr changed_file_body)> file_changed;
  signal_slot::signal<void(const std::string&)> error_occurred;

  // Methods

  file_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
               const parameters& parameters) : dispatcher_client(weak_dispatcher),
                                               parameters_(parameters) {
    dispatcher_client_constructor_exception_guard_.initialize(
        [&] {
          queue_ = dispatch_queue_create("org.pqrs.osx.file_monitor", DISPATCH_QUEUE_SERIAL);
          try {
            // The manager serializes access internally. Keep allocation failures on
            // the constructing thread instead of unwinding through a GCD block.
            impl::file_monitors_manager::insert(this);
          } catch (...) {
            dispatch_release(queue_);
            throw;
          }
        });
  }

  ~file_monitor() override {
    // Stop dispatcher work first so no queued dispatcher task can access `this`
    // while we tear down the FSEvent stream on `queue_`.
    detach_from_dispatcher();

    // Run the stream cleanup on `queue_` itself to serialize against `static_stream_callback`.
    dispatch_sync(queue_, ^{
      release_stream(stream_, true);
      impl::file_monitors_manager::erase(this);
    });

    dispatch_release(queue_);
  }

  void async_start() {
    enqueue_to_dispatcher([this] {
      if (!stream_) {
        update_stream();
      }
    });
  }

  // Returns whether the FSEvents stream is running. Initial file notifications
  // are delivered asynchronously after the stream starts.
  [[nodiscard]] bool ready() const noexcept {
    return ready_.load();
  }

  void enqueue_file_changed(const std::string& file_path) {
    enqueue_to_dispatcher([this, file_path] {
      if (auto it = file_bodies_.find(file_path);
          it != std::end(file_bodies_)) {
        auto changed_file_body = it->second;
        enqueue_to_dispatcher([this, file_path, changed_file_body] {
          file_changed(file_path,
                       changed_file_body);
        });
      }
    });
  }

private:
  using stream_directories = std::unordered_set<std::string>;

  // Start the new stream before retiring the old one. If registration fails,
  // keep receiving events for the previous roots so a later event can retry.
  bool replace_stream(stream_directories roots) {
    auto directories = cf::make_cf_mutable_array();
    if (!directories) {
      return false;
    }
    for (const auto& root : roots) {
      if (auto directory = cf::make_cf_string(root)) {
        CFArrayAppendValue(*directories, *directory);
      }
    }

    FSEventStreamContext context{0};
    context.info = this;
    auto stream = FSEventStreamCreate(kCFAllocatorDefault,
                                      static_stream_callback,
                                      &context,
                                      *directories,
                                      kFSEventStreamEventIdSinceNow,
                                      0.1, // 100 ms
                                      kFSEventStreamCreateFlagWatchRoot |
                                          kFSEventStreamCreateFlagMarkSelf |
                                          kFSEventStreamCreateFlagFileEvents);
    if (!stream) {
      enqueue_to_dispatcher([this] {
        error_occurred("FSEventStreamCreate is failed.");
      });
      return false;
    }

    FSEventStreamSetDispatchQueue(stream, queue_);
    if (!FSEventStreamStart(stream)) {
      release_stream(stream, false);
      enqueue_to_dispatcher([this] {
        error_occurred("FSEventStreamStart is failed.");
      });
      return false;
    }

    auto previous = std::exchange(stream_, stream);
    stream_roots_ = std::move(roots);
    ready_ = true;
    release_stream(previous, true);
    return true;
  }

  static void release_stream(FSEventStreamRef stream, bool stop) {
    if (stream) {
      if (stop) {
        FSEventStreamStop(stream);
      }
      FSEventStreamInvalidate(stream);
      FSEventStreamRelease(stream);
    }
  }

  struct fs_event {
    std::filesystem::path path;
    FSEventStreamEventFlags flags;
  };

  static void static_stream_callback(ConstFSEventStreamRef stream,
                                     void* client_callback_info,
                                     size_t num_events,
                                     void* event_paths,
                                     const FSEventStreamEventFlags event_flags[],
                                     const FSEventStreamEventId event_ids[]) {
    auto self = reinterpret_cast<file_monitor*>(client_callback_info);
    if (!self) {
      return;
    }

    if (!impl::file_monitors_manager::alive(self)) {
      return;
    }

    pqrs::not_null_shared_ptr_t<std::vector<fs_event>> fs_events(std::make_shared<std::vector<fs_event>>());

    auto paths = static_cast<const char**>(event_paths);
    for (size_t i = 0; i < num_events; ++i) {
      if (paths[i]) {
        fs_events->push_back({paths[i],
                              event_flags[i]});
      }
    }

    // Keep the originating stream alive until the dispatcher can distinguish
    // its events from events queued by a replacement stream.
    auto source = const_cast<FSEventStreamRef>(stream);
    FSEventStreamRetain(source);
    std::shared_ptr<std::remove_pointer_t<FSEventStreamRef>> retained_stream(source, FSEventStreamRelease);
    self->enqueue_to_dispatcher([self, fs_events, retained_stream] {
      if (self->stream_ == retained_stream.get()) {
        self->update_stream(*fs_events);
      }
    });
  }

  // This method is executed in the dispatcher thread.
  void update_stream(const std::vector<fs_event>& events = {}) {
    const bool force_restart = std::ranges::any_of(events, [](const auto& event) {
      return event.flags & (kFSEventStreamEventFlagRootChanged |
                            kFSEventStreamEventFlagKernelDropped |
                            kFSEventStreamEventFlagUserDropped);
    });
    auto paths = resolve_watched_paths();
    auto roots = make_stream_roots(paths);
    const bool restarted = (!stream_ || force_restart || roots != stream_roots_) &&
                           replace_stream(std::move(roots));
    if (!stream_) {
      return;
    }

    if (restarted) {
      // Read after the new stream starts. If a link moved during registration,
      // reconcile again with the roots from the latest resolution.
      paths = resolve_watched_paths();
      if (make_stream_roots(paths) != stream_roots_) {
        enqueue_to_dispatcher([this] {
          update_stream();
        });
      }
    }

    for (size_t i = 0; i < paths.size(); ++i) {
      const bool path_changed = i >= watched_paths_.size() || paths[i] != watched_paths_[i];
      bool matched = false;
      bool external_change = false;
      for (const auto& event : events) {
        if (paths[i].matches(event) ||
            (i < watched_paths_.size() && watched_paths_[i].matches(event))) {
          matched = true;
          // A coalesced directory event may include changes from other processes.
          if ((event.flags & kFSEventStreamEventFlagMustScanSubDirs) ||
              !(event.flags & kFSEventStreamEventFlagOwnEvent)) {
            external_change = true;
            break;
          }
        }
      }

      if (restarted || path_changed || matched || force_restart) {
        refresh_watched_file(parameters_.files[i], force_restart || !matched || external_change);
      }
    }
    watched_paths_ = std::move(paths);
  }

  void emit_file_changed(const std::string& file_path,
                         file_body_ptr changed_file_body) {
    enqueue_to_dispatcher([this, file_path, changed_file_body] {
      file_changed(file_path,
                   changed_file_body);
    });
  }

  void emit_watched_file_availability_changed(const std::string& file_path,
                                              availability availability) {
    enqueue_to_dispatcher([this, file_path, availability] {
      watched_file_availability_changed(file_path,
                                        availability);
    });
  }

  struct watched_path {
    std::filesystem::path target;
    std::vector<std::filesystem::path> links;

    bool operator==(const watched_path&) const = default;

    [[nodiscard]] bool matches(const fs_event& event) const {
      const auto matches_path = [&](const std::filesystem::path& path) {
        if (path.empty()) {
          return false;
        }
        // An entire directory can be moved into place with its files already
        // present. FSEvents may report only the directory in that case.
        const bool scan_subtree = (event.flags & kFSEventStreamEventFlagMustScanSubDirs) ||
                                  ((event.flags & kFSEventStreamEventFlagItemIsDir) &&
                                   (event.flags & (kFSEventStreamEventFlagItemCreated |
                                                   kFSEventStreamEventFlagItemRemoved |
                                                   kFSEventStreamEventFlagItemRenamed)));
        if (scan_subtree) {
          return std::ranges::mismatch(event.path, path).in1 == event.path.end();
        }
        return path == event.path;
      };

      return matches_path(target) || std::ranges::any_of(links, matches_path);
    }
  };

  [[nodiscard]] static watched_path resolve_watched_path(const std::string& file_path) {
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
    constexpr size_t max_symlink_hops = 40;
    while (!remaining_components.empty()) {
      auto component = std::move(remaining_components.front());
      remaining_components.pop_front();

      if (component == ".") {
        continue;
      }
      if (component == "..") {
        // Monitor the resolved path after stepping back. For example,
        // watching "bridge/../config" may miss changes to "bridge" itself,
        // even if they make the original path inaccessible.
        resolved_prefix = resolved_prefix.parent_path();
        continue;
      }

      auto entry = resolved_prefix / component;
      const auto link_target = std::filesystem::read_symlink(entry, error_code);
      if (error_code) {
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

  [[nodiscard]] std::vector<watched_path> resolve_watched_paths() const {
    std::vector<watched_path> paths;
    paths.reserve(parameters_.files.size());
    for (const auto& file : parameters_.files) {
      paths.push_back(resolve_watched_path(file));
    }
    return paths;
  }

  [[nodiscard]] static stream_directories make_stream_roots(const std::vector<watched_path>& paths) {
    stream_directories roots;
    const auto add_parent = [&](const std::filesystem::path& entry) {
      // Watch an existing ancestor until the rest of the path is created.
      for (auto parent = entry.parent_path(); !parent.empty(); parent = parent.parent_path()) {
        std::error_code error_code;
        if (std::filesystem::is_directory(parent, error_code)) {
          roots.insert(parent.string());
          break;
        }
        if (parent == parent.root_path()) {
          break;
        }
      }
    };

    for (const auto& path : paths) {
      add_parent(path.target);
      for (const auto& link : path.links) {
        add_parent(link);
      }
    }
    return roots;
  }

  void refresh_watched_file(const std::string& file_path,
                            bool emit_body_signal) {
    auto [updated, file_body, availability] = update_file_bodies(file_path);
    if (availability) {
      emit_watched_file_availability_changed(file_path,
                                             *availability);
    }
    if (updated && emit_body_signal) {
      emit_file_changed(file_path,
                        file_body);
    }
  }

  // This method is executed in the dispatcher thread.
  [[nodiscard]] std::tuple<bool, file_body_ptr, std::optional<availability>> update_file_bodies(const std::string& file_path) {
    file_body_ptr file_body;
    if (auto result = pqrs::filesystem::read_file(file_path, {.max_size = parameters_.max_file_size})) {
      file_body = result->get();
    }

    auto it = file_bodies_.find(file_path);
    auto previous_available = it != std::end(file_bodies_) && static_cast<bool>(it->second);
    auto current_available = static_cast<bool>(file_body);
    if (it != std::end(file_bodies_)) {
      const auto& previous_body = it->second;
      const bool both_unavailable = !previous_body && !file_body;
      const bool same_contents = previous_body && file_body && *previous_body == *file_body;

      if (both_unavailable || same_contents) {
        // Neither availability nor contents have changed.
        return {false, nullptr, std::nullopt};
      }
    }

    auto availability = current_available != previous_available
                            ? std::optional(current_available ? availability::available
                                                              : availability::unavailable)
                            : std::nullopt;
    file_bodies_[file_path] = file_body;

    return {true, file_body, availability};
  }

  const parameters parameters_;
  dispatch_queue_t queue_{};
  FSEventStreamRef stream_{};
  std::atomic<bool> ready_{false};
  stream_directories stream_roots_;
  std::vector<watched_path> watched_paths_;
  std::unordered_map<std::string, file_body_ptr> file_bodies_;

  class impl {
  public:
#include "file_monitor/impl/file_monitors_manager.hpp"
  };
};
} // namespace pqrs::osx
