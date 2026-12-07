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
          for (const auto& f : parameters_.files) {
            watched_directories_.insert(dirname(f));
          }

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
      release_stream(true);
      impl::file_monitors_manager::erase(this);
    });

    dispatch_release(queue_);
  }

  void async_start() {
    enqueue_to_dispatcher([this] {
      register_stream();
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
  [[nodiscard]] static std::string dirname(const std::string& path) {
    auto parent = std::filesystem::path(path).parent_path().string();
    if (parent.empty()) {
      return ".";
    }
    return parent;
  }

  [[nodiscard]] static std::optional<std::string> canonical_path(const std::string& path) {
    std::error_code error_code;
    auto canonical_path = std::filesystem::canonical(path, error_code);
    if (error_code) {
      return std::nullopt;
    }
    return canonical_path.string();
  }

  // This method is executed in the dispatcher thread.
  void register_stream() {
    // Skip if already started.

    if (stream_) {
      return;
    }

    auto directories = make_stream_directories();
    if (!directories) {
      return;
    }

    FSEventStreamContext context{0};
    context.info = this;

    // kFSEventStreamCreateFlagWatchRoot and kFSEventStreamCreateFlagFileEvents are required in the following case.
    // (When directory == ~/.karabiner.d/configuration, file == ~/.karabiner.d/configuration/xxx.json)
    //
    // $ mkdir ~/.karabiner.d/configuration
    // $ touch ~/.karabiner.d/configuration/xxx.json
    // $ mv ~/.karabiner.d/configuration ~/.karabiner.d/configuration.back
    // $ ln -s ~/file-synchronisation-service/karabiner.d/configuration ~/.karabiner.d/
    // $ touch ~/.karabiner.d/configuration/xxx.json

    auto flags = FSEventStreamCreateFlags(0);
    flags |= kFSEventStreamCreateFlagWatchRoot;
    flags |= kFSEventStreamCreateFlagMarkSelf;
    flags |= kFSEventStreamCreateFlagFileEvents;

    stream_ = FSEventStreamCreate(kCFAllocatorDefault,
                                  static_stream_callback,
                                  &context,
                                  *directories,
                                  kFSEventStreamEventIdSinceNow,
                                  0.1, // 100 ms
                                  flags);
    if (!stream_) {
      enqueue_to_dispatcher([this] {
        error_occurred("FSEventStreamCreate is failed.");
      });
    } else {
      FSEventStreamSetDispatchQueue(stream_,
                                    queue_);
      if (!FSEventStreamStart(stream_)) {
        release_stream(false);

        enqueue_to_dispatcher([this] {
          error_occurred("FSEventStreamStart is failed.");
        });
      } else {
        ready_ = true;
        // Start delivering events before reading the current contents. This also
        // discovers files moved into place with their containing directory.
        update_watched_directory_availabilities(false);
        refresh_watched_files();
      }
    }
  }

  void refresh_watched_files() {
    for (const auto& file_path : parameters_.files) {
      refresh_watched_file(file_path, make_stream_file_paths(file_path));
    }
  }

  void release_stream(bool stop_stream) {
    ready_ = false;

    if (stream_) {
      if (stop_stream) {
        FSEventStreamStop(stream_);
      }
      FSEventStreamInvalidate(stream_);
      FSEventStreamRelease(stream_);
      stream_ = nullptr;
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

    self->enqueue_to_dispatcher([self, fs_events] {
      self->stream_callback(fs_events);
    });
  }

  // This method is executed in the dispatcher thread.
  void stream_callback(pqrs::not_null_shared_ptr_t<std::vector<fs_event>> fs_events) {
    if (std::ranges::any_of(*fs_events, [](const auto& e) {
          return e.flags & (kFSEventStreamEventFlagRootChanged |
                            kFSEventStreamEventFlagKernelDropped |
                            kFSEventStreamEventFlagUserDropped);
        })) {
      // Refresh from disk after restarting. Keep the previous bodies so files
      // unaffected by the restart do not generate availability or body signals.
      release_stream(true);
      register_stream();
      return;
    }

    update_watched_directory_availabilities();

    for (const auto& file_path : parameters_.files) {
      auto paths = make_stream_file_paths(file_path);
      auto previous = stream_file_paths_.find(file_path);
      bool matched = false;
      bool emit_body_signal = false;
      for (const auto& e : *fs_events) {
        if (paths.matches(e) ||
            (previous != stream_file_paths_.end() && previous->second.matches(e))) {
          matched = true;
          // A coalesced directory event may include changes from other processes.
          if ((e.flags & kFSEventStreamEventFlagMustScanSubDirs) ||
              !(e.flags & kFSEventStreamEventFlagOwnEvent)) {
            emit_body_signal = true;
            break;
          }
        }
      }

      if (matched) {
        refresh_watched_file(file_path, std::move(paths), emit_body_signal);
      }
    }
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

  struct stream_file_paths {
    std::filesystem::path entry;
    std::filesystem::path target;

    [[nodiscard]] bool matches(const fs_event& event) const {
      const auto matches_path = [&](const std::filesystem::path& path) {
        if (path.empty()) {
          return false;
        }
        if (event.flags & kFSEventStreamEventFlagMustScanSubDirs) {
          return std::ranges::mismatch(event.path, path).in1 == event.path.end();
        }
        return path == event.path;
      };

      return matches_path(entry) || matches_path(target);
    }
  };

  [[nodiscard]] static stream_file_paths make_stream_file_paths(const std::string& file_path) {
    // Resolve the parent separately so events for the directory entry still
    // match when the final component is a symlink or has been removed.
    std::error_code error_code;
    auto parent = std::filesystem::absolute(dirname(file_path), error_code);
    std::filesystem::path entry;
    if (!error_code) {
      parent = std::filesystem::weakly_canonical(parent, error_code);
      if (!error_code) {
        entry = parent / std::filesystem::path(file_path).filename();
      }
    }

    return {std::move(entry), canonical_path(file_path).value_or("")};
  }

  void update_watched_directory_availabilities(bool refresh_changed_files = true) {
    for (const auto& directory_path : watched_directories_) {
      auto current_available = static_cast<bool>(file_monitor::canonical_path(directory_path));
      auto it = directory_availabilities_.find(directory_path);
      auto previous_available = it != std::end(directory_availabilities_) && it->second == availability::available;

      if (current_available != previous_available) {
        auto availability = current_available ? availability::available : availability::unavailable;
        directory_availabilities_[directory_path] = availability;
        if (refresh_changed_files) {
          for (const auto& file_path : parameters_.files) {
            if (dirname(file_path) == directory_path) {
              refresh_watched_file(file_path, make_stream_file_paths(file_path));
            }
          }
        }
      }
    }
  }

  [[nodiscard]] cf::cf_ptr<CFMutableArrayRef> make_stream_directories() const {
    auto directories = cf::make_cf_mutable_array();
    if (!directories) {
      return nullptr;
    }

    std::unordered_set<std::string> stream_directories;
    for (const auto& directory_path : watched_directories_) {
      stream_directories.insert(find_stream_directory(directory_path));
    }

    for (const auto& directory_path : stream_directories) {
      if (auto directory = cf::make_cf_string(directory_path)) {
        CFArrayAppendValue(*directories, *directory);
      }
    }

    return directories;
  }

  [[nodiscard]] std::string find_stream_directory(std::string directory_path) const {
    while (!directory_path.empty()) {
      if (file_monitor::canonical_path(directory_path)) {
        return directory_path;
      }

      auto parent = dirname(directory_path);
      if (parent == directory_path) {
        break;
      }
      directory_path = parent;
    }

    return ".";
  }

  void refresh_watched_file(const std::string& file_path,
                            stream_file_paths paths,
                            bool emit_body_signal = true) {
    stream_file_paths_.insert_or_assign(file_path, std::move(paths));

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
  std::unordered_set<std::string> watched_directories_;
  dispatch_queue_t queue_{};
  FSEventStreamRef stream_{};
  std::atomic<bool> ready_{false};
  std::unordered_map<std::string, availability> directory_availabilities_;
  std::unordered_map<std::string, stream_file_paths> stream_file_paths_;
  std::unordered_map<std::string, file_body_ptr> file_bodies_;

  class impl {
  public:
#include "file_monitor/impl/file_monitors_manager.hpp"
  };
};
} // namespace pqrs::osx
