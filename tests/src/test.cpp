#include <atomic>
#include <boost/ut.hpp>
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <mutex>
#include <optional>
#include <pqrs/osx/file_monitor.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {
std::string file_path_1_1 = "target/sub1/file1_1";
std::string file_path_1_2 = "target/sub1/file1_2";
std::string file_path_2_1 = "../src/target//sub2/file2_1";

class test_file_monitor final {
public:
  struct snapshot final {
    size_t count;
    size_t signal_count;
    std::optional<std::string> last_file_path;
    std::unordered_map<std::string, std::optional<std::string>> last_file_bodies;
    std::unordered_map<std::string, std::optional<pqrs::osx::file_monitor::availability>> last_availabilities;
    std::optional<std::string> last_file_body1_1;
    std::optional<std::string> last_file_body1_2;
    std::optional<std::string> last_file_body2_1;
    std::optional<pqrs::osx::file_monitor::availability> last_availability1_1;
    std::optional<pqrs::osx::file_monitor::availability> last_availability1_2;
    std::optional<pqrs::osx::file_monitor::availability> last_availability2_1;

    [[nodiscard]] std::optional<std::string> get_last_file_body(const std::string& file_path) const {
      return get_optional_value(last_file_bodies, file_path);
    }

    [[nodiscard]] std::optional<pqrs::osx::file_monitor::availability> get_last_availability(const std::string& file_path) const {
      return get_optional_value(last_availabilities, file_path);
    }

  private:
    template <typename T>
    [[nodiscard]] static std::optional<T> get_optional_value(const std::unordered_map<std::string, std::optional<T>>& values,
                                                             const std::string& key) {
      if (auto it = values.find(key);
          it != std::end(values)) {
        return it->second;
      }
      return std::nullopt;
    }
  };

  test_file_monitor() : test_file_monitor({
                            .files = {
                                file_path_1_1,
                                file_path_1_2,
                                file_path_2_1,
                            },
                        }) {
  }

  explicit test_file_monitor(const pqrs::osx::file_monitor::parameters& parameters) {
    time_source_ = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    dispatcher_ = std::make_shared<pqrs::dispatcher::dispatcher>(time_source_);

    file_monitor_ = std::make_unique<pqrs::osx::file_monitor>(dispatcher_,
                                                              parameters);

    const auto on_file_changed = [&](auto&& changed_file_path, auto&& changed_file_body) {
      static_assert(std::same_as<decltype(*changed_file_body), const std::vector<uint8_t>&>);

      const auto to_optional_string = [](const auto& body) -> std::optional<std::string> {
        if (!body) {
          return std::nullopt;
        }
        return std::string(std::begin(*body), std::end(*body));
      };

      {
        std::lock_guard<std::mutex> lock(mutex_);

        validate_signal_thread_id();

        ++signal_count_;
        ++count_;
        last_file_path_ = changed_file_path;
        last_file_bodies_[changed_file_path] = to_optional_string(changed_file_body);
      }

      condition_variable_.notify_all();
    };

    const auto on_availability_changed = [&](const auto& watched_file, auto availability) {
      // std::cout << "watched_file_availability_changed: " << watched_file << " " << availability << std::endl;

      {
        std::lock_guard<std::mutex> lock(mutex_);

        validate_signal_thread_id();

        ++signal_count_;
        last_availabilities_[watched_file] = availability;
      }

      condition_variable_.notify_all();
    };

    connection_ = file_monitor_->connect({
        .watched_file_availability_changed = on_availability_changed,
        .file_changed = on_file_changed,
    });

    file_monitor_->async_start();

    wait_until_ready();
    wait_until([target_count = parameters.files.size()](const auto& state) {
      return state.count >= target_count;
    });
  }

  ~test_file_monitor() {
    connection_.reset();
    file_monitor_.reset();
    dispatcher_->terminate();
    dispatcher_ = nullptr;
  }

  [[nodiscard]] size_t get_count() const {
    return get_snapshot().count;
  }

  [[nodiscard]] std::optional<std::string> get_last_file_body1_1() const {
    return get_last_file_body(file_path_1_1);
  }

  [[nodiscard]] std::optional<std::string> get_last_file_body1_2() const {
    return get_last_file_body(file_path_1_2);
  }

  [[nodiscard]] std::optional<std::string> get_last_file_body2_1() const {
    return get_last_file_body(file_path_2_1);
  }

  [[nodiscard]] std::optional<pqrs::osx::file_monitor::availability> get_last_availability1_1() const {
    return get_last_availability(file_path_1_1);
  }

  [[nodiscard]] std::optional<pqrs::osx::file_monitor::availability> get_last_availability1_2() const {
    return get_last_availability(file_path_1_2);
  }

  [[nodiscard]] std::optional<pqrs::osx::file_monitor::availability> get_last_availability2_1() const {
    return get_last_availability(file_path_2_1);
  }

  [[nodiscard]] std::optional<std::string> get_last_file_body(const std::string& file_path) const {
    return get_optional_value(get_snapshot().last_file_bodies, file_path);
  }

  [[nodiscard]] std::optional<pqrs::osx::file_monitor::availability> get_last_availability(const std::string& file_path) const {
    return get_optional_value(get_snapshot().last_availabilities, file_path);
  }

  [[nodiscard]] snapshot get_snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);

    return {
        count_,
        signal_count_,
        last_file_path_,
        last_file_bodies_,
        last_availabilities_,
        get_optional_value(last_file_bodies_, file_path_1_1),
        get_optional_value(last_file_bodies_, file_path_1_2),
        get_optional_value(last_file_bodies_, file_path_2_1),
        get_optional_value(last_availabilities_, file_path_1_1),
        get_optional_value(last_availabilities_, file_path_1_2),
        get_optional_value(last_availabilities_, file_path_2_1),
    };
  }

  void clear_results() {
    std::lock_guard<std::mutex> lock(mutex_);

    count_ = 0;
    last_file_path_ = std::nullopt;
    last_file_bodies_.clear();
    last_availabilities_.clear();
  }

  template <typename Predicate>
  bool wait_until(Predicate&& predicate,
                  std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_variable_.wait_for(lock,
                                        timeout,
                                        [&] {
                                          return predicate(snapshot{
                                              count_,
                                              signal_count_,
                                              last_file_path_,
                                              last_file_bodies_,
                                              last_availabilities_,
                                              get_optional_value(last_file_bodies_, file_path_1_1),
                                              get_optional_value(last_file_bodies_, file_path_1_2),
                                              get_optional_value(last_file_bodies_, file_path_2_1),
                                              get_optional_value(last_availabilities_, file_path_1_1),
                                              get_optional_value(last_availabilities_, file_path_1_2),
                                              get_optional_value(last_availabilities_, file_path_2_1),
                                          });
                                        });
  }

  void enqueue_file_changed(const std::string& file_path) {
    file_monitor_->enqueue_file_changed(file_path);
  }

  bool with_paused_dispatcher(const std::function<void()>& function) {
    auto entered = std::make_shared<std::promise<void>>();
    auto dispatcher_entered = entered->get_future();
    std::promise<void> resume;
    if (!file_monitor_->enqueue_to_dispatcher([entered, resumed = resume.get_future().share()] {
          entered->set_value();
          resumed.wait();
        }) ||
        dispatcher_entered.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
      return false;
    }
    function();
    resume.set_value();
    return true;
  }

  [[nodiscard]] size_t get_signal_count() const {
    return get_snapshot().signal_count;
  }

  bool wait_until_enqueued_file_body1_1(const std::string& file_path,
                                        const std::optional<std::string>& expected_body,
                                        std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
    return wait_until_enqueued_file_body(file_path,
                                         expected_body,
                                         timeout);
  }

  bool wait_until_enqueued_file_body(const std::string& file_path,
                                     const std::optional<std::string>& expected_body,
                                     std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
    auto deadline = std::chrono::steady_clock::now() + timeout;

    while (std::chrono::steady_clock::now() < deadline) {
      clear_results();
      enqueue_file_changed(file_path);

      if (wait_until([&](const auto& state) {
            return state.count >= 1 &&
                   get_optional_value(state.last_file_bodies, file_path) == expected_body;
          },
                     std::chrono::milliseconds(100))) {
        return true;
      }
    }

    return false;
  }

  bool wait_until_ready(std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) const {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      if (file_monitor_->ready()) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    return file_monitor_->ready();
  }

  bool wait_for_no_signal(size_t previous_signal_count,
                          std::chrono::milliseconds timeout = std::chrono::milliseconds(500)) {
    std::unique_lock<std::mutex> lock(mutex_);
    return !condition_variable_.wait_for(lock,
                                         timeout,
                                         [&] {
                                           return signal_count_ != previous_signal_count;
                                         });
  }

private:
  template <typename T>
  [[nodiscard]] static std::optional<T> get_optional_value(const std::unordered_map<std::string, std::optional<T>>& values,
                                                           const std::string& key) {
    if (auto it = values.find(key);
        it != std::end(values)) {
      return it->second;
    }
    return std::nullopt;
  }

  void validate_signal_thread_id() {
    auto thread_id = std::this_thread::get_id();
    if (!signal_thread_id_) {
      signal_thread_id_ = thread_id;
    }
    if (signal_thread_id_ != thread_id) {
      throw std::logic_error("thread id mismatch");
    }
  }

  std::shared_ptr<pqrs::dispatcher::hardware_time_source> time_source_;
  std::shared_ptr<pqrs::dispatcher::dispatcher> dispatcher_;
  std::unique_ptr<pqrs::osx::file_monitor> file_monitor_;
  std::optional<std::thread::id> signal_thread_id_;
  mutable std::mutex mutex_;
  std::condition_variable condition_variable_;
  size_t count_ = 0;
  size_t signal_count_ = 0;
  std::optional<std::string> last_file_path_;
  std::unordered_map<std::string, std::optional<std::string>> last_file_bodies_;
  std::unordered_map<std::string, std::optional<pqrs::osx::file_monitor::availability>> last_availabilities_;
  pqrs::signal_slot::scoped_connection connection_;
};
} // namespace

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  const auto expect_state = [](const test_file_monitor::snapshot& state,
                               size_t minimum_count,
                               std::optional<std::string> file_body1_1,
                               std::optional<std::string> file_body1_2,
                               std::optional<std::string> file_body2_1) {
    return state.count >= minimum_count &&
           state.last_file_body1_1 == file_body1_1 &&
           state.last_file_body1_2 == file_body1_2 &&
           state.last_file_body2_1 == file_body2_1;
  };

  "file_monitor"_test = [expect_state] {
    using namespace std::string_literals;

    {
      std::cout << __LINE__ << " " << std::flush;

      system("rm -rf target");
      system("mkdir -p target/sub1");
      system("mkdir -p target/sub2");
      system("/bin/echo -n 1_1_0 > target/sub1/file1_1");
      system("/bin/echo -n 1_2_0 > target/sub1/file1_2");

      test_file_monitor monitor;

      expect(monitor.get_count() >= 3);
      expect(monitor.get_last_file_body1_1() == "1_1_0"s);
      expect(monitor.get_last_file_body1_2() == "1_2_0"s);
      expect(monitor.get_last_file_body2_1() == std::nullopt);

      //
      // File rename after startup
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();

      system("mv target/sub1/file1_1 target/sub1/file1_1.bak");

      expect(monitor.wait_until([&](const auto& state) {
        return state.last_availability1_1 == pqrs::osx::file_monitor::availability::unavailable;
      }));

      expect(monitor.get_last_availability1_1() == pqrs::osx::file_monitor::availability::unavailable);
      expect(monitor.get_last_file_body1_1() == std::nullopt);

      monitor.clear_results();

      system("mv target/sub1/file1_1.bak target/sub1/file1_1");

      expect(monitor.wait_until([&](const auto& state) {
        return state.last_availability1_1 == pqrs::osx::file_monitor::availability::available &&
               state.last_file_body1_1 == "1_1_0"s;
      }));

      expect(monitor.get_last_availability1_1() == pqrs::osx::file_monitor::availability::available);
      expect(monitor.get_last_file_body1_1() == "1_1_0"s);

      //
      // Generic file modification (update file1_1)
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();

      system("/bin/echo -n 1_1_1 > target/sub1/file1_1");

      expect(monitor.wait_until([&](const auto& state) {
        return expect_state(state, 1, "1_1_1"s, std::nullopt, std::nullopt);
      }));

      expect(monitor.get_count() >= 1);
      expect(monitor.get_last_file_body1_1() == "1_1_1"s);
      expect(monitor.get_last_file_body1_2() == std::nullopt);
      expect(monitor.get_last_file_body2_1() == std::nullopt);

      //
      // Generic file modification (update file1_1 again)
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();

      system("/bin/echo -n 1_1_2 > target/sub1/file1_1");

      expect(monitor.wait_until([&](const auto& state) {
        return expect_state(state, 1, "1_1_2"s, std::nullopt, std::nullopt);
      }));

      expect(monitor.get_count() >= 1);
      expect(monitor.get_last_file_body1_1() == "1_1_2"s);
      expect(monitor.get_last_file_body1_2() == std::nullopt);
      expect(monitor.get_last_file_body2_1() == std::nullopt);

      //
      // Generic file modification (update file1_2)
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();

      system("/bin/echo -n 1_2_1 > target/sub1/file1_2");

      expect(monitor.wait_until([&](const auto& state) {
        return expect_state(state, 1, std::nullopt, "1_2_1"s, std::nullopt);
      }));

      expect(monitor.get_count() >= 1);
      expect(monitor.get_last_file_body1_1() == std::nullopt);
      expect(monitor.get_last_file_body1_2() == "1_2_1"s);
      expect(monitor.get_last_file_body2_1() == std::nullopt);

      //
      // Generic file modification (update file1_2 again)
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();

      system("/bin/echo -n 1_2_2 > target/sub1/file1_2");

      expect(monitor.wait_until([&](const auto& state) {
        return expect_state(state, 1, std::nullopt, "1_2_2"s, std::nullopt);
      }));

      expect(monitor.get_count() >= 1);
      expect(monitor.get_last_file_body1_1() == std::nullopt);
      expect(monitor.get_last_file_body1_2() == "1_2_2"s);
      expect(monitor.get_last_file_body2_1() == std::nullopt);

      //
      // Generic file modification (update file1_1 again)
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();

      system("/bin/echo -n 1_1_3 > target/sub1/file1_1");

      expect(monitor.wait_until([&](const auto& state) {
        return expect_state(state, 1, "1_1_3"s, std::nullopt, std::nullopt);
      }));

      expect(monitor.get_count() >= 1);
      expect(monitor.get_last_file_body1_1() == "1_1_3"s);
      expect(monitor.get_last_file_body1_2() == std::nullopt);
      expect(monitor.get_last_file_body2_1() == std::nullopt);

      //
      // Generic file modification (update file2_1)
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();

      system("/bin/echo -n 2_1_1 > target/sub2/file2_1");

      expect(monitor.wait_until([&](const auto& state) {
        return expect_state(state, 1, std::nullopt, std::nullopt, "2_1_1"s);
      }));

      expect(monitor.get_count() >= 1);
      expect(monitor.get_last_file_body1_1() == std::nullopt);
      expect(monitor.get_last_file_body1_2() == std::nullopt);
      expect(monitor.get_last_file_body2_1() == "2_1_1"s);

      //
      // File removal
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();

      system("rm target/sub1/file1_2");

      expect(monitor.wait_until([&](const auto& state) {
        return expect_state(state, 1, std::nullopt, std::nullopt, std::nullopt) &&
               state.last_availability1_2 == pqrs::osx::file_monitor::availability::unavailable;
      }));

      expect(monitor.get_count() >= 1);
      expect(monitor.get_last_availability1_2() == pqrs::osx::file_monitor::availability::unavailable);
      expect(monitor.get_last_file_body1_1() == std::nullopt);
      expect(monitor.get_last_file_body1_2() == std::nullopt);
      expect(monitor.get_last_file_body2_1() == std::nullopt);

      //
      // File removal
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();

      system("rm target/sub2/file2_1");

      expect(monitor.wait_until([&](const auto& state) {
        return expect_state(state, 1, std::nullopt, std::nullopt, std::nullopt) &&
               state.last_availability2_1 == pqrs::osx::file_monitor::availability::unavailable;
      }));

      expect(monitor.get_count() >= 1);
      expect(monitor.get_last_file_body1_1() == std::nullopt);
      expect(monitor.get_last_file_body1_2() == std::nullopt);
      expect(monitor.get_last_file_body2_1() == std::nullopt);

      //
      // Directory removal
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();
      system("rm -rf target");

      expect(monitor.wait_until([&](const auto& state) {
        return state.last_availability1_1 == pqrs::osx::file_monitor::availability::unavailable;
      }));
      expect(monitor.wait_until_ready());

      expect(monitor.get_last_availability1_1() == pqrs::osx::file_monitor::availability::unavailable);
      expect(monitor.get_last_file_body1_1() == std::nullopt);
      expect(monitor.get_last_file_body1_2() == std::nullopt);
      expect(monitor.get_last_file_body2_1() == std::nullopt);

      //
      // Generic file modification
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();

      system("mkdir -p target/sub1");
      system("/bin/echo -n 1_1_4 > target/sub1/file1_1");

      expect(monitor.wait_until([&](const auto& state) {
        return state.count >= 1 &&
               state.last_file_body1_1 == "1_1_4"s &&
               state.last_file_body1_2 == std::nullopt &&
               state.last_file_body2_1 == std::nullopt;
      }));

      expect(monitor.get_count() >= 1);
      expect(monitor.get_last_file_body1_1() == "1_1_4"s);
      expect(monitor.get_last_file_body1_2() == std::nullopt);
      expect(monitor.get_last_file_body2_1() == std::nullopt);

      //
      // Move file
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();

      system("/bin/echo -n 1_1_5 > target/sub1/file1_1.new");
      system("mv target/sub1/file1_1.new target/sub1/file1_1");

      expect(monitor.wait_until([&](const auto& state) {
        return expect_state(state, 1, "1_1_5"s, std::nullopt, std::nullopt);
      }));

      expect(monitor.get_count() >= 1);
      expect(monitor.get_last_file_body1_1() == "1_1_5"s);
      expect(monitor.get_last_file_body1_2() == std::nullopt);
      expect(monitor.get_last_file_body2_1() == std::nullopt);

      //
      // Move directory
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();
      system("rm -rf target");

      expect(monitor.wait_until([&](const auto& state) {
        return state.last_availability1_1 == pqrs::osx::file_monitor::availability::unavailable;
      }));
      expect(monitor.wait_until_ready());

      system("mkdir -p target.new/sub1");
      system("/bin/echo -n 1_1_6 > target.new/sub1/file1_1");
      system("mv target.new target");

      expect(monitor.wait_until([&](const auto& state) {
        return state.count >= 1 &&
               state.last_file_body1_1 == "1_1_6"s &&
               state.last_file_body1_2 == std::nullopt &&
               state.last_file_body2_1 == std::nullopt &&
               state.last_availability1_1 == pqrs::osx::file_monitor::availability::available;
      }));

      expect(monitor.get_count() >= 1);
      expect(monitor.get_last_file_body1_1() == "1_1_6"s);
      expect(monitor.get_last_file_body1_2() == std::nullopt);
      expect(monitor.get_last_file_body2_1() == std::nullopt);

      //
      // Ignore own process
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();
      auto signal_count = monitor.get_signal_count();

      std::ofstream(file_path_1_1) << "1_1_7";

      expect(monitor.wait_for_no_signal(signal_count));
      expect(monitor.get_count() == 0);
      expect(monitor.get_last_file_body1_1() == std::nullopt);
      expect(monitor.get_last_file_body1_2() == std::nullopt);
      expect(monitor.get_last_file_body2_1() == std::nullopt);

      //
      // enqueue_file_changed
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();

      monitor.enqueue_file_changed(file_path_1_1);

      expect(monitor.wait_until([&](const auto& state) {
        return expect_state(state, 1, "1_1_7"s, std::nullopt, std::nullopt);
      }));

      expect(monitor.get_count() >= 1);
      expect(monitor.get_last_file_body1_1() == "1_1_7"s);
      expect(monitor.get_last_file_body1_2() == std::nullopt);
      expect(monitor.get_last_file_body2_1() == std::nullopt);

      //
      // Remove target directory
      //

      std::cout << __LINE__ << " " << std::flush;

      system("rm -rf target");

      expect(monitor.wait_until([&](const auto& state) {
        return state.last_availability1_1 == pqrs::osx::file_monitor::availability::unavailable;
      }));
      expect(monitor.wait_until_ready());
    }

    {
      //
      // Watch file through a symbolic link in the directory path.
      //

      std::cout << __LINE__ << " " << std::flush;

      system("rm -rf target");
      system("mkdir -p target/symlink-real");
      system("ln -s symlink-real target/symlink-link");
      system("/bin/echo -n symlink_0 > target/symlink-real/file");

      const auto symlink_file_path = "target/symlink-link/file"s;
      test_file_monitor monitor({
          .files = {symlink_file_path},
      });

      expect(monitor.wait_until([&](const auto& state) {
        return state.get_last_file_body(symlink_file_path) == "symlink_0"s &&
               state.get_last_availability(symlink_file_path) == pqrs::osx::file_monitor::availability::available;
      }));

      monitor.clear_results();

      system("/bin/echo -n symlink_1 > target/symlink-real/file");

      expect(monitor.wait_until([&](const auto& state) {
        return state.count >= 1 &&
               state.last_file_path == symlink_file_path &&
               state.get_last_file_body(symlink_file_path) == "symlink_1"s;
      }));
    }

    {
      //
      // Create test_file_monitor when any target files do not exist.
      //

      test_file_monitor monitor;

      expect(monitor.wait_until([&](const auto& state) {
        return state.count >= 3 &&
               state.last_file_body1_1 == std::nullopt &&
               state.last_file_body1_2 == std::nullopt &&
               state.last_file_body2_1 == std::nullopt;
      }));

      //
      // Generic file modification
      //

      std::cout << __LINE__ << " " << std::flush;

      monitor.clear_results();

      system("mkdir -p target/sub1");
      system(": > target/sub1/file1_1");

      expect(monitor.wait_until([&](const auto& state) {
        return state.last_availability1_1 == pqrs::osx::file_monitor::availability::available;
      }));

      monitor.clear_results();

      system("/bin/echo -n 1_1_0 > target/sub1/file1_1");

      expect(monitor.wait_until([&](const auto& state) {
        return state.count >= 1 &&
               state.last_file_body1_1 == "1_1_0"s &&
               state.last_file_body1_2 == std::nullopt &&
               state.last_file_body2_1 == std::nullopt;
      }));

      expect(monitor.get_count() >= 1);
      expect(monitor.get_last_file_body1_1() == "1_1_0"s);
      expect(monitor.get_last_file_body1_2() == std::nullopt);
      expect(monitor.get_last_file_body2_1() == std::nullopt);
    }

    {
      //
      // Update file after self update.
      //

      std::cout << __LINE__ << " " << std::flush;

      system("rm -rf target");
      system("mkdir -p target/sub1");
      system("/bin/echo -n 1_1_0 > target/sub1/file1_1");

      test_file_monitor monitor({
          .files = {file_path_1_1},
      });

      expect(monitor.wait_until([&](const auto& state) {
        return state.get_last_file_body(file_path_1_1) == "1_1_0"s;
      }));

      monitor.clear_results();

      std::ofstream(file_path_1_1) << "1_1_1";

      expect(monitor.get_count() == 0);

      expect(monitor.wait_until_enqueued_file_body(file_path_1_1, "1_1_1"s));

      monitor.clear_results();

      system("/bin/echo -n 1_1_0 > target/sub1/file1_1");

      expect(monitor.wait_until([&](const auto& state) {
        return state.count >= 1 &&
               state.get_last_file_body(file_path_1_1) == "1_1_0"s;
      }));

      expect(monitor.get_count() >= 1);
    }

    std::cout << std::endl;
  };

  "file aliases are monitored independently"_test = [] {
    using namespace std::string_literals;
    using availability = pqrs::osx::file_monitor::availability;

    const auto target = "target/aliases/file"s;
    const auto alias = "target/aliases/link"s;
    std::filesystem::remove_all("target/aliases");
    std::filesystem::create_directories("target/aliases");
    std::ofstream(target) << "before";
    std::filesystem::create_symlink("file", alias);

    test_file_monitor monitor({.files = {target, alias}});
    expect(monitor.get_last_file_body(target) == "before"s);
    expect(monitor.get_last_file_body(alias) == "before"s);

    system("/bin/echo -n after > target/aliases/file");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(target) == "after"s &&
             state.get_last_file_body(alias) == "after"s;
    }));

    system("/bin/rm target/aliases/file");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_availability(target) == availability::unavailable &&
             state.get_last_availability(alias) == availability::unavailable;
    }));
  };

  "removing a symlink invalidates its cached body"_test = [] {
    using namespace std::string_literals;
    using availability = pqrs::osx::file_monitor::availability;

    const auto path = "target/link-removal/link"s;
    std::filesystem::remove_all("target/link-removal");
    std::filesystem::create_directories("target/link-removal");
    std::ofstream("target/link-removal/file") << "contents";
    std::filesystem::create_symlink("file", path);

    test_file_monitor monitor({.files = {path}});
    expect(monitor.get_last_file_body(path) == "contents"s);

    system("/bin/rm target/link-removal/link");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_availability(path) == availability::unavailable &&
             state.last_file_bodies.contains(path) &&
             !state.get_last_file_body(path);
    }));
    expect(std::filesystem::exists("target/link-removal/file"));
    expect(monitor.wait_until_enqueued_file_body(path, std::nullopt));
  };

  "symlinks track changes outside the original directory"_test = [] {
    using namespace std::string_literals;
    using availability = pqrs::osx::file_monitor::availability;

    const auto path = "target/linked-file/source/config"s;
    std::filesystem::remove_all("target/linked-file");
    std::filesystem::create_directories("target/linked-file/source");
    std::filesystem::create_directories("target/linked-file/first");
    std::filesystem::create_directories("target/linked-file/second");
    std::ofstream("target/linked-file/second/config") << "second";
    std::filesystem::create_symlink("../first/config", path);

    test_file_monitor monitor({.files = {path}});
    expect(monitor.get_snapshot().last_file_bodies.contains(path));
    expect(!monitor.get_last_file_body(path));

    system("/bin/echo -n first > target/linked-file/first/config");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == "first"s &&
             state.get_last_availability(path) == availability::available;
    }));

    system("/bin/echo -n updated > target/linked-file/first/config");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == "updated"s;
    }));

    system("/bin/ln -s ../second/config target/linked-file/source/next && "
           "/bin/mv -fh target/linked-file/source/next target/linked-file/source/config");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == "second"s;
    }));

    system("/bin/echo -n redirected > target/linked-file/second/config");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == "redirected"s;
    }));
    monitor.clear_results();
    system("/bin/rm target/linked-file/source/config");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_availability(path) == availability::unavailable &&
             state.last_file_bodies.contains(path) &&
             !state.get_last_file_body(path);
    }));
    expect(monitor.wait_until_ready());

    system("/bin/ln -s ../first/config target/linked-file/source/config");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == "updated"s &&
             state.get_last_availability(path) == availability::available;
    }));
  };

  "symlink retargeting reports changes despite queued writes to the old target"_test = [] {
    using namespace std::chrono_literals;
    using namespace std::string_literals;

    const auto link = "target/retarget-own/source/link"s;
    const auto first = "target/retarget-own/first/config"s;
    const auto second = "target/retarget-own/second/config"s;
    const auto sentinel = "target/retarget-own/first/sentinel"s;
    const auto replacement = "target/retarget-own/source/next"s;
    std::filesystem::remove_all("target/retarget-own");
    std::filesystem::create_directories("target/retarget-own/source");
    std::filesystem::create_directories("target/retarget-own/first");
    std::filesystem::create_directories("target/retarget-own/second");
    std::ofstream(first) << "initial";
    std::ofstream(second) << "redirected";
    std::ofstream(sentinel) << "sentinel";
    std::ofstream("target/retarget-own/second/other") << "same parent";
    std::filesystem::create_symlink("../first/config", link);

    // Keep the old target's stream active after the first retarget.
    test_file_monitor monitor({.files = {link, sentinel}});
    expect(monitor.get_last_file_body(link) == "initial"s);

    const auto replace_link_while_write_is_pending = [&](const std::string& old_target,
                                                         const std::string& new_target) {
      std::filesystem::create_symlink(new_target, replacement);
      expect(monitor.with_paused_dispatcher([&] {
        std::ofstream(old_target) << "own";
        // Queue the old target's FSEvents notification before changing the link.
        std::this_thread::sleep_for(500ms);
        std::filesystem::rename(replacement, link);
      }));
    };

    replace_link_while_write_is_pending(first, "../second/config");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(link) == "redirected"s;
    }));

    replace_link_while_write_is_pending(second, "../second/other");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(link) == "same parent"s;
    }));
  };

  "ancestor directory permissions affect watched file availability"_test = [] {
    using namespace std::string_literals;
    using availability = pqrs::osx::file_monitor::availability;
    using perms = std::filesystem::perms;

    // Root can read the file even when the directory lacks search permission.
    if (::geteuid() == 0) {
      return;
    }

    const auto ancestor = "target/ancestor-permissions"s;
    const auto parent = ancestor + "/parent";
    const auto path = parent + "/config";
    std::filesystem::remove_all(ancestor);
    std::filesystem::create_directories(parent);
    std::ofstream(path) << "contents";

    test_file_monitor monitor({.files = {path}});
    expect(monitor.get_last_file_body(path) == "contents"s);
    expect(monitor.get_last_availability(path) == availability::available);
    const auto check_availability = [&](const std::string& directory, perms restricted_permissions) {
      monitor.clear_results();

      std::filesystem::permissions(directory, restricted_permissions);
      expect(!std::ifstream(path).is_open());
      expect(monitor.wait_until([&](const auto& state) {
        return state.get_last_availability(path) == availability::unavailable &&
               state.last_file_bodies.contains(path) &&
               !state.get_last_file_body(path);
      }));
      expect(monitor.wait_until_enqueued_file_body(path, std::nullopt));
      monitor.clear_results();

      std::filesystem::permissions(directory, perms::owner_all);
      expect(monitor.wait_until([&](const auto& state) {
        return state.get_last_availability(path) == availability::available &&
               state.get_last_file_body(path) == "contents"s;
      }));
      expect(monitor.wait_until_enqueued_file_body(path, "contents"s));
    };

    check_availability(parent, perms::owner_read | perms::owner_write);
    check_availability(ancestor, perms::owner_read | perms::owner_write);

    // The ancestor cannot be reopened while it has no permissions.
    check_availability(ancestor, perms::none);
  };

  "parent attribute changes preserve FSEvents content notifications"_test = [] {
    using namespace std::chrono_literals;
    using namespace std::string_literals;
    using perms = std::filesystem::perms;

    const auto directory = "target/parent-attributes"s;
    const auto path = directory + "/config";
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    std::filesystem::permissions(directory, perms::owner_all);
    std::ofstream(path) << "initial";

    test_file_monitor monitor({.files = {path}});
    expect(monitor.get_last_file_body(path) == "initial"s);

    const auto signal_count = monitor.get_signal_count();
    expect(monitor.with_paused_dispatcher([&] {
      std::filesystem::permissions(directory, perms::owner_all | perms::group_exec);
      // Let the vnode event queue up while the dispatcher is paused.
      std::this_thread::sleep_for(200ms);
      std::ofstream(path) << "own";
    }));
    expect(monitor.wait_for_no_signal(signal_count));
    expect(monitor.wait_until_enqueued_file_body(path, "own"s));

    monitor.clear_results();
    expect(monitor.with_paused_dispatcher([&] {
      std::filesystem::permissions(directory, perms::owner_all);
      std::this_thread::sleep_for(200ms);
      system("/bin/echo -n external > target/parent-attributes/config");
    }));
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == "external"s;
    }));
  };

  "file monitoring follows a previously missing parent directory"_test = [] {
    using namespace std::string_literals;
    using availability = pqrs::osx::file_monitor::availability;

    const auto path = "target/vnode-target/outer/inner/config"s;
    std::filesystem::remove_all("target/vnode-target");
    std::filesystem::create_directories("target/vnode-target");

    test_file_monitor monitor({.files = {path}});
    expect(monitor.wait_until_ready());
    expect(monitor.get_snapshot().last_file_bodies.contains(path));
    expect(!monitor.get_last_file_body(path));

    std::filesystem::create_directories("target/vnode-target/staging/inner");
    std::ofstream("target/vnode-target/staging/inner/config") << "before";
    std::filesystem::rename("target/vnode-target/staging", "target/vnode-target/outer");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_availability(path) == availability::available &&
             state.get_last_file_body(path) == "before"s;
    }));

    system("/bin/echo -n after > target/vnode-target/outer/inner/config");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == "after"s;
    }));

    std::filesystem::rename("target/vnode-target/outer", "target/vnode-target/moved");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_availability(path) == availability::unavailable &&
             !state.get_last_file_body(path);
    }));

    std::filesystem::rename("target/vnode-target/moved", "target/vnode-target/outer");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_availability(path) == availability::available &&
             state.get_last_file_body(path) == "after"s;
    }));
  };

  "parent traversal tracks removal and recreation of an intermediate directory"_test = [] {
    using namespace std::string_literals;
    using availability = pqrs::osx::file_monitor::availability;

    const auto path = "target/parent-traversal/bridge/../config"s;
    std::filesystem::remove_all("target/parent-traversal");
    std::filesystem::create_directories("target/parent-traversal/bridge");
    std::ofstream("target/parent-traversal/config") << "contents";

    test_file_monitor monitor({.files = {path}});
    expect(monitor.get_last_file_body(path) == "contents"s);
    expect(monitor.get_last_availability(path) == availability::available);
    monitor.clear_results();

    system("/bin/rmdir target/parent-traversal/bridge");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_availability(path) == availability::unavailable &&
             state.last_file_bodies.contains(path) &&
             !state.get_last_file_body(path);
    }));
    expect(std::filesystem::exists("target/parent-traversal/config"));
    expect(monitor.wait_until_enqueued_file_body(path, std::nullopt));

    monitor.clear_results();
    system("/bin/mkdir target/parent-traversal/bridge");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_availability(path) == availability::available &&
             state.get_last_file_body(path) == "contents"s;
    }));
  };

  "vnode watches survive moving a link parent or ancestor"_test = [] {
    using namespace std::string_literals;
    using availability = pqrs::osx::file_monitor::availability;

    const auto path = "target/vnode-parent/container/source/config"s;
    std::filesystem::remove_all("target/vnode-parent");
    std::filesystem::create_directories("target/vnode-parent/container/source");
    std::filesystem::create_directories("target/vnode-parent/destination");
    std::ofstream("target/vnode-parent/destination/config") << "before";
    std::filesystem::create_symlink("../../destination/config", path);

    test_file_monitor monitor({.files = {path}});
    expect(monitor.get_last_file_body(path) == "before"s);

    for (const std::string directory : {"target/vnode-parent/container/source",
                                        "target/vnode-parent/container"}) {
      monitor.clear_results();
      const auto moved = directory + ".moved";
      std::filesystem::rename(directory, moved);
      expect(monitor.wait_until([&](const auto& state) {
        return state.get_last_availability(path) == availability::unavailable &&
               state.last_file_bodies.contains(path) &&
               !state.get_last_file_body(path);
      }));
      expect(monitor.wait_until_ready());
      expect(monitor.wait_until_enqueued_file_body(path, std::nullopt));

      std::filesystem::rename(moved, directory);
      expect(monitor.wait_until([&](const auto& state) {
        return state.get_last_file_body(path) == "before"s &&
               state.get_last_availability(path) == availability::available;
      }));
    }

    system("/bin/echo -n after > target/vnode-parent/destination/config");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == "after"s;
    }));
  };

  "directory symlink chains track creation and replacement"_test = [] {
    using namespace std::string_literals;

    const auto path = "target/linked-directory/source/config/file"s;
    std::filesystem::remove_all("target/linked-directory");
    std::filesystem::create_directories("target/linked-directory/source");
    std::filesystem::create_directories("target/linked-directory/links");
    std::filesystem::create_directories("target/linked-directory/first");
    std::filesystem::create_directories("target/linked-directory/second");
    std::ofstream("target/linked-directory/first/file") << "first";
    std::ofstream("target/linked-directory/second/file") << "second";
    std::filesystem::create_symlink("../first", "target/linked-directory/links/current");

    // Keep both target directories registered throughout the retargeting.
    test_file_monitor monitor({.files = {path,
                                         "target/linked-directory/first/file",
                                         "target/linked-directory/second/file"}});
    expect(monitor.get_snapshot().last_file_bodies.contains(path));
    expect(!monitor.get_last_file_body(path));

    system("/bin/ln -s ../links/current target/linked-directory/source/config");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == "first"s;
    }));

    system("/bin/echo -n updated > target/linked-directory/first/file");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == "updated"s;
    }));

    system("/bin/ln -s ../second target/linked-directory/links/next && "
           "/bin/mv -fh target/linked-directory/links/next target/linked-directory/links/current");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == "second"s;
    }));

    system("/bin/echo -n redirected > target/linked-directory/second/file");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == "redirected"s;
    }));
  };

  "moving a stream root preserves notifications for other roots"_test = [] {
    using namespace std::chrono_literals;
    using namespace std::string_literals;
    using availability = pqrs::osx::file_monitor::availability;

    const auto stable = "target/restart/stable/file"s;
    const auto moving = "target/restart/moving/file"s;
    std::filesystem::remove_all("target/restart");
    std::filesystem::create_directories("target/restart/stable");
    std::filesystem::create_directories("target/restart/moving");
    std::ofstream(stable) << "stable";
    std::ofstream(moving) << "moving";

    test_file_monitor monitor({.files = {stable, moving}});
    expect(monitor.get_last_file_body(stable) == "stable"s);
    expect(monitor.get_last_file_body(moving) == "moving"s);
    monitor.clear_results();

    const auto signal_count = monitor.get_signal_count();
    expect(monitor.with_paused_dispatcher([&] {
      std::filesystem::rename("target/restart/moving", "target/restart/moved");
      // Wait for the root change to be queued before writing from this process.
      std::this_thread::sleep_for(200ms);
      std::ofstream(stable) << "own";
    }));
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_availability(moving) == availability::unavailable &&
             state.last_file_bodies.contains(moving) &&
             !state.get_last_file_body(moving);
    }));
    expect(monitor.wait_for_no_signal(signal_count + 2));
    expect(monitor.wait_until_enqueued_file_body(stable, "own"s));

    monitor.clear_results();
    expect(monitor.with_paused_dispatcher([] {
      std::filesystem::rename("target/restart/moved", "target/restart/moving");
      std::this_thread::sleep_for(200ms);
      system("/bin/echo -n external > target/restart/stable/file");
    }));
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_availability(moving) == availability::available &&
             state.get_last_file_body(moving) == "moving"s &&
             state.get_last_file_body(stable) == "external"s;
    }));
  };

  "file_size_limit"_test = [] {
    using namespace std::string_literals;

    const auto path = "target/file_size_limit"s;
    std::filesystem::create_directories("target");
    system("/bin/echo -n 1234 > target/file_size_limit");

    test_file_monitor monitor({.files = {path}, .max_file_size = 4});
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == "1234"s &&
             state.get_last_availability(path) == pqrs::osx::file_monitor::availability::available;
    }));

    system("/bin/echo -n 12345 > target/file_size_limit");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == std::nullopt &&
             state.get_last_availability(path) == pqrs::osx::file_monitor::availability::unavailable;
    }));

    system("/bin/echo -n 123 > target/file_size_limit");
    expect(monitor.wait_until([&](const auto& state) {
      return state.get_last_file_body(path) == "123"s &&
             state.get_last_availability(path) == pqrs::osx::file_monitor::availability::available;
    }));
  };

  "handler groups disconnect independently"_test = [] {
    using namespace std::chrono_literals;
    using monitor_type = pqrs::osx::file_monitor;

    const std::string file_path = "target/connection_test";
    std::filesystem::create_directories("target");
    std::ofstream(file_path) << "contents";

    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto monitor = std::make_unique<monitor_type>(
        dispatcher, monitor_type::parameters{.files = {file_path}});

    std::promise<void> initial_delivery;
    std::promise<void> replay_delivery;
    std::promise<void> removal_delivery;
    std::atomic_size_t removed_handler_calls{0};
    size_t deliveries = 0;

    monitor_type::handlers removed_handlers{
        .watched_file_availability_changed = [&](const auto&, auto) {
          ++removed_handler_calls;
        },
        .file_changed = [&](const auto&, const auto&) {
          ++removed_handler_calls;
        },
    };
    auto removed = monitor->connect(std::move(removed_handlers));
    expect(!removed_handlers.watched_file_availability_changed);
    expect(!removed_handlers.file_changed);
    expect(!monitor->connect({}).connected());

    const monitor_type::handlers remaining_handlers{
        .file_changed = [&](const auto&, const auto& body) {
          if (!body) {
            removal_delivery.set_value();
          } else if (++deliveries == 1) {
            initial_delivery.set_value();
          } else if (deliveries == 2) {
            replay_delivery.set_value();
          }
        },
    };
    auto remaining = monitor->connect(remaining_handlers);
    expect(static_cast<bool>(remaining_handlers.file_changed));

    monitor->async_start();
    expect(initial_delivery.get_future().wait_for(5s) == std::future_status::ready);
    expect(removed_handler_calls.load() == 2_u);

    removed.reset();
    monitor->enqueue_file_changed(file_path);
    expect(replay_delivery.get_future().wait_for(5s) == std::future_status::ready);
    system("/bin/rm target/connection_test");
    expect(removal_delivery.get_future().wait_for(5s) == std::future_status::ready);
    expect(removed_handler_calls.load() == 2_u);
    expect(remaining.connected());

    monitor.reset();
    expect(!remaining.connected());
    dispatcher->terminate();
  };

  "destruction_before_dispatcher_termination"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);

    std::filesystem::remove_all("target/destruction_test");
    std::filesystem::create_directories("target/destruction_test/source");
    std::filesystem::create_directories("target/destruction_test/destination");
    std::ofstream("target/destruction_test/destination/config") << "contents";
    std::filesystem::create_symlink("../destination/config", "target/destruction_test/source/config");

    auto monitor = std::make_unique<pqrs::osx::file_monitor>(
        dispatcher,
        pqrs::osx::file_monitor::parameters{
            .files = {"target/destruction_test/source/config"},
        });

    monitor->async_start();

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    monitor = nullptr;
    dispatcher->terminate();
    dispatcher = nullptr;

    expect(true);
  };

  return 0;
}
