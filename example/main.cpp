#include <cerrno>
#include <cstring>
#include <iostream>
#include <pqrs/environment_variable.hpp>
#include <pqrs/osx/autorelease_pool.hpp>
#include <pqrs/osx/file_monitor.hpp>
#include <pthread.h>
#include <signal.h>

int main() {
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  // Block SIGINT before starting the dispatcher so its threads inherit the mask.
  if (const auto error = pthread_sigmask(SIG_BLOCK, &signals, nullptr); error != 0) {
    std::cerr << "Failed to block SIGINT: " << std::strerror(error) << std::endl;
    return 1;
  }

  // Discarding SIGINT keeps sigwait from receiving it. Restore the default
  // disposition after blocking SIGINT in case the parent ignored it.
  struct sigaction action{};
  action.sa_handler = SIG_DFL;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT, &action, nullptr) != 0) {
    const auto error = errno;
    std::cerr << "Failed to restore the default SIGINT disposition: " << std::strerror(error) << std::endl;
    return 1;
  }

  auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
  auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(
      time_source,
      pqrs::osx::autorelease_pool::execute_with_autorelease_pool);

  int exit_status = 0;
  if (auto home = pqrs::environment_variable::find("HOME")) {
    std::vector<std::string> target_files = {
        *home + "/.config/karabiner/karabiner.json",
    };

    auto file_monitor = std::make_shared<pqrs::osx::file_monitor>(dispatcher,
                                                                  pqrs::osx::file_monitor::parameters{
                                                                      .files = target_files,
                                                                      .max_file_size = 10 * 1024 * 1024,
                                                                  });

    const auto on_availability_changed = [](const auto& watched_file, auto availability) {
      std::cout << "watched_file_availability_changed: " << watched_file << " ";
      switch (availability) {
        case pqrs::osx::file_monitor::availability::unavailable:
          std::cout << "unavailable";
          break;
        case pqrs::osx::file_monitor::availability::available:
          std::cout << "available";
          break;
      }
      std::cout << std::endl;
    };

    auto connection = file_monitor->connect({
        .watched_file_availability_changed = on_availability_changed,
        .file_changed = [](const auto& changed_file_path, const auto&) {
          std::cout << "file_changed: " << changed_file_path << std::endl;
        },
        .error_occurred = [](const auto& message) {
          std::cerr << "error_occurred: " << message << std::endl;
        },
    });

    file_monitor->async_start();

    int received_signal;
    if (const auto error = sigwait(&signals, &received_signal); error != 0) {
      std::cerr << "Failed to wait for SIGINT: " << std::strerror(error) << std::endl;
      exit_status = 1;
    }
  }

  dispatcher->terminate();
  dispatcher = nullptr;

  return exit_status;
}
