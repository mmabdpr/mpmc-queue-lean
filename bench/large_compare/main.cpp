/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Large-object comparison harness entry point.
 *
 *   large_compare selftest
 *   large_compare worker --config PATH
 *   large_compare run --adapter mpmc --bytes 64M --chunk 4M ...
 */

#include "common/barrier.h"
#include "common/format.h"
#include "common/frame.h"
#include "common/selftest.h"
#include "common/stats.h"
#include "common/supervisor.h"
#include "common/worker.h"
#include "common/worker_config.h"

#include <array>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <span>
// NOLINTNEXTLINE(modernize-deprecated-headers, hicpp-deprecated-headers): PATH_MAX is a POSIX symbol that the include model maps from <limits.h>
#include <limits.h>
// NOLINTNEXTLINE(misc-include-cleaner): pthread_sigmask is used through <pthread.h>; LLVM 18 reports the header unused
#include <pthread.h>
// NOLINTNEXTLINE(modernize-deprecated-headers, hicpp-deprecated-headers): sigemptyset and the signal constants are POSIX symbols mapped from <signal.h>
#include <signal.h>
// NOLINTNEXTLINE(modernize-deprecated-headers, hicpp-deprecated-headers): realpath is a POSIX symbol that the include model maps from <stdlib.h>
#include <stdlib.h>
#include <string>
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t/ssize_t/off_t it cannot map
#include <sys/types.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace {

using large_compare::run_config;

constexpr std::uint32_t kBarrierWaitMs = 5000;
constexpr std::uint32_t kBarrierTimeoutWaitMs = 20;
constexpr std::uint64_t kStreamSmokeDeadlineMs = 20000;
constexpr std::size_t kStreamIdBytes = 32;

auto executable_path(const char *argv0) -> std::string {
#if defined(__APPLE__)
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <limits.h> to PATH_MAX
  std::array<char, PATH_MAX> buffer{};
  std::uint32_t size = buffer.size();
  if (_NSGetExecutablePath(buffer.data(), &size) == 0) {
    std::array<char, PATH_MAX> resolved{};
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdlib.h> to realpath
    if (realpath(buffer.data(), resolved.data()) != nullptr) {
      return {resolved.data()};
    }
    return {buffer.data()};
  }
#elif defined(__linux__)
  // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <limits.h> to PATH_MAX
  std::array<char, PATH_MAX> buffer{};
  // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/types.h> to ssize_t
  const ssize_t length =
      readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
  if (length > 0) {
    buffer.at(static_cast<std::size_t>(length)) = '\0';
    return {buffer.data()};
  }
#endif
  std::array<char, PATH_MAX> resolved{};
  if (argv0 != nullptr && realpath(argv0, resolved.data()) != nullptr) {
    return {resolved.data()};
  }
  return argv0 == nullptr ? std::string() : std::string(argv0);
}

void on_signal(int signal_number) {
  (void)signal_number;
  large_compare::supervisor_interrupted() = 1;
}

void usage() {
  (void)std::fputs(
      "usage: large_compare selftest\n"
      "       large_compare worker --config PATH\n"
      "       large_compare barrier-smoke\n"
      "       large_compare stream-smoke\n"
      "       large_compare barrier --file PATH --count N --op go|abort\n"
      "       large_compare run --adapter NAME --bytes N --chunk N\n"
      "              [--kind document|records|array]\n"
      "              [--track object|transport] [--reps N] [--warmup N]\n"
      "              [--window N] [--slots N] [--deadline-ms N] [--prezero]\n"
      "              [--rep-index N] [--stream-id ID]\n"
      "              [--barrier-file PATH --stream-index N --stream-count N]\n"
      "              [--jsonl FILE] [--artifacts DIR] [--label TEXT]\n"
      "              [--redis-socket PATH] [--redis-data-key K]\n"
      "              [--redis-ack-key K] [--nats-host H] [--nats-port N]\n"
      "              [--nats-subject S] [--nats-ack-subject S]\n"
      "              [--iceoryx-service S] [--iceoryx-ack-service S]\n"
      "              [--server-pid PID]\n",
      stderr);
}

struct option_text {
  std::string name;
  std::string value;
  bool has_value = false;
};

enum class argument_kind : std::uint8_t { matched, help, unknown };

auto split_run_argument(std::span<char *> arguments, std::size_t index,
                        option_text &option) -> argument_kind {
  const std::string argument = arguments[index];
  if (argument == "--help") {
    return argument_kind::help;
  }
  const std::size_t equals = argument.find('=');
  if (equals == std::string::npos) {
    option.name = argument;
    return argument_kind::matched;
  }
  option.name = argument.substr(0, equals);
  option.value = argument.substr(equals + 1);
  option.has_value = true;
  return argument_kind::matched;
}

using run_option_handler = bool (*)(const std::string &, run_config &,
                                    std::string &);

struct run_option {
  const char *name;
  bool takes_value;
  run_option_handler apply;
};

auto assign_string(const std::string &value, std::string run_config::*field,
                   run_config &config) -> bool {
  config.*field = value;
  return true;
}

auto assign_size(const std::string &value, std::uint64_t run_config::*field,
                 run_config &config, std::string &error,
                 const char *name) -> bool {
  bool succeeded = false;
  const std::uint64_t parsed =
      large_compare::parse_size_arg(value.c_str(), succeeded);
  if (!succeeded) {
    error = std::string("invalid ") + name;
    return false;
  }
  config.*field = parsed;
  return true;
}

auto assign_u32(const std::string &value, std::uint32_t run_config::*field,
                run_config &config, std::string &error,
                const char *name) -> bool {
  bool succeeded = false;
  const std::uint64_t parsed =
      large_compare::parse_u64_arg(value.c_str(), succeeded);
  if (!succeeded || parsed > UINT32_MAX) {
    error = std::string("invalid ") + name;
    return false;
  }
  config.*field = static_cast<std::uint32_t>(parsed);
  return true;
}

auto assign_u64(const std::string &value, std::uint64_t run_config::*field,
                run_config &config, std::string &error,
                const char *name) -> bool {
  bool succeeded = false;
  const std::uint64_t parsed =
      large_compare::parse_u64_arg(value.c_str(), succeeded);
  if (!succeeded) {
    error = std::string("invalid ") + name;
    return false;
  }
  config.*field = parsed;
  return true;
}

auto assign_nats_port(const std::string &value, run_config &config,
                      std::string &error) -> bool {
  bool succeeded = false;
  const std::uint64_t parsed =
      large_compare::parse_u64_arg(value.c_str(), succeeded);
  if (!succeeded || parsed > UINT16_MAX) {
    error = "invalid --nats-port";
    return false;
  }
  config.nats_port = static_cast<int>(parsed);
  return true;
}

auto assign_server_pid(const std::string &value, run_config &config,
                       std::string &error) -> bool {
  bool succeeded = false;
  const std::uint64_t parsed =
      large_compare::parse_u64_arg(value.c_str(), succeeded);
  if (!succeeded || parsed > INT_MAX) {
    error = "invalid --server-pid";
    return false;
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  config.server_pid = static_cast<pid_t>(parsed);
  return true;
}

constexpr std::array<run_option, 30> kRunOptions{{
    {"--adapter", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::adapter, config);
     }},
    {"--bytes", true,
     [](const std::string &value, run_config &config, std::string &error) {
       return assign_size(value, &run_config::bytes, config, error, "--bytes");
     }},
    {"--chunk", true,
     [](const std::string &value, run_config &config, std::string &error) {
       return assign_size(value, &run_config::chunk, config, error, "--chunk");
     }},
    {"--kind", true,
     [](const std::string &value, run_config &config, std::string &error) {
       if (!large_compare::parse_kind(value, config.kind)) {
         error = "invalid --kind";
         return false;
       }
       return true;
     }},
    {"--track", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::track, config);
     }},
    {"--reps", true,
     [](const std::string &value, run_config &config, std::string &error) {
       return assign_u32(value, &run_config::reps, config, error, "--reps");
     }},
    {"--warmup", true,
     [](const std::string &value, run_config &config, std::string &error) {
       return assign_u32(value, &run_config::warmup_reps, config, error,
                         "--warmup");
     }},
    {"--window", true,
     [](const std::string &value, run_config &config, std::string &error) {
       return assign_u64(value, &run_config::window_override, config, error,
                         "--window");
     }},
    {"--slots", true,
     [](const std::string &value, run_config &config, std::string &error) {
       return assign_u64(value, &run_config::slots_override, config, error,
                         "--slots");
     }},
    {"--deadline-ms", true,
     [](const std::string &value, run_config &config, std::string &error) {
       return assign_u64(value, &run_config::deadline_ms, config, error,
                         "--deadline-ms");
     }},
    {"--prezero", false,
     [](const std::string &, run_config &config, std::string &) {
       config.prezero = true;
       return true;
     }},
    {"--rep-index", true,
     [](const std::string &value, run_config &config, std::string &error) {
       return assign_u32(value, &run_config::rep_index, config, error,
                         "--rep-index");
     }},
    {"--stream-id", true,
     [](const std::string &value, run_config &config, std::string &error) {
       bool succeeded = false;
       config.stream_id =
           large_compare::parse_stream_id_arg(value.c_str(), succeeded);
       if (!succeeded) {
         error = "invalid --stream-id (need a nonzero decimal or 0x id)";
         return false;
       }
       return true;
     }},
    {"--barrier-file", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::barrier_file, config);
     }},
    {"--stream-index", true,
     [](const std::string &value, run_config &config, std::string &error) {
       return assign_u32(value, &run_config::stream_index, config, error,
                         "--stream-index");
     }},
    {"--stream-count", true,
     [](const std::string &value, run_config &config, std::string &error) {
       return assign_u32(value, &run_config::stream_count, config, error,
                         "--stream-count");
     }},
    {"--jsonl", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::jsonl_path, config);
     }},
    {"--artifacts", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::artifact_dir, config);
     }},
    {"--label", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::label, config);
     }},
    {"--redis-socket", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::redis_socket, config);
     }},
    {"--redis-data-key", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::redis_data_key, config);
     }},
    {"--redis-ack-key", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::redis_ack_key, config);
     }},
    {"--nats-host", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::nats_host, config);
     }},
    {"--nats-port", true,
     [](const std::string &value, run_config &config, std::string &error) {
       return assign_nats_port(value, config, error);
     }},
    {"--nats-subject", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::nats_subject, config);
     }},
    {"--nats-ack-subject", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::nats_ack_subject, config);
     }},
    {"--iceoryx-service", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::iceoryx_service, config);
     }},
    {"--iceoryx-ack-service", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::iceoryx_ack_service, config);
     }},
    {"--iceoryx-binary", true,
     [](const std::string &value, run_config &config, std::string &) {
       return assign_string(value, &run_config::iceoryx_binary, config);
     }},
    {"--server-pid", true,
     [](const std::string &value, run_config &config, std::string &error) {
       return assign_server_pid(value, config, error);
     }},
}};

auto find_run_option(const std::string &name) -> const run_option * {
  for (const auto &option : kRunOptions) {
    if (name == option.name) {
      return &option;
    }
  }
  return nullptr;
}

auto parse_run(int argc, char **argv, large_compare::run_config &config,
               bool &help, std::string &error) -> bool {
  help = false;
  const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
  for (std::size_t index = 2; index < arguments.size(); ++index) {
    option_text option;
    const argument_kind kind = split_run_argument(arguments, index, option);
    if (kind == argument_kind::help) {
      usage();
      /* Help is terminal: `main` returns before starting a run. */
      help = true;
      return false;
    }
    const run_option *handler = find_run_option(option.name);
    if (handler == nullptr) {
      error = std::string("unknown argument: ") + arguments[index];
      return false;
    }
    if (!handler->takes_value && option.has_value) {
      error = std::string("unknown argument: ") + arguments[index];
      return false;
    }
    if (handler->takes_value && !option.has_value) {
      if (index + 1 >= arguments.size()) {
        error = std::string("unknown argument: ") + arguments[index];
        return false;
      }
      option.value = arguments[++index];
    }
    if (!handler->apply(option.value, config, error)) {
      return false;
    }
  }
  return true;
}

/* Private scratch paths for the test-only smoke commands. The measured run
 * path never creates or unlinks a barrier file; the Python runner owns that
 * file's lifecycle. The smoke commands remove only their own temp paths. */
auto smoke_directory() -> std::string {
  /* Smoke commands run in the parent before any worker or supervisor fork;
   * Bazel fixes TEST_TMPDIR for the whole test process. */
  // NOLINTNEXTLINE(concurrency-mt-unsafe): read before any thread or fork
  const char *temp = std::getenv("TEST_TMPDIR");
  if (temp != nullptr && *temp != '\0') {
    return {temp};
  }
  std::error_code ignored;
  const std::filesystem::path base =
      std::filesystem::temp_directory_path(ignored);
  return ignored ? std::string(".") : base.string();
}

auto smoke_path(const char *name) -> std::string {
  return smoke_directory() + "/large-compare-" + name + "-" +
         std::to_string(static_cast<std::int64_t>(::getpid())) + "-" +
         std::to_string(large_compare::now_ns());
}

auto write_full(int descriptor, const void *data, std::size_t size) -> bool {
  const std::span<const char> bytes(static_cast<const char *>(data), size);
  std::size_t written = 0;
  while (written < bytes.size()) {
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
    const ssize_t result = ::write(descriptor, bytes.subspan(written).data(),
                                   bytes.size() - written);
    if (result < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (result == 0) {
      return false;
    }
    written += static_cast<std::size_t>(result);
  }
  return true;
}

auto read_full(int descriptor, void *data, std::size_t size) -> bool {
  const std::span<char> bytes(static_cast<char *>(data), size);
  std::size_t read_bytes = 0;
  while (read_bytes < bytes.size()) {
    const ssize_t result = ::read(descriptor, bytes.subspan(read_bytes).data(),
                                  bytes.size() - read_bytes);
    if (result < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (result == 0) {
      return false;
    }
    read_bytes += static_cast<std::size_t>(result);
  }
  return true;
}

auto wait_for_child(pid_t pid, int &status) -> bool {
  for (;;) {
    const pid_t result = ::waitpid(pid, &status, 0);
    if (result == pid) {
      return true;
    }
    if (result < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
}

struct barrier_child_report {
  std::uint64_t observed_ns;
  std::uint64_t ready_ns;
  std::uint32_t index;
  std::int32_t opened;
  std::int32_t marked;
  std::int32_t go;
  std::int32_t aborted;
  std::int32_t timed_out;
};

struct barrier_child_spec {
  std::uint32_t count;
  std::uint32_t index;
  std::uint64_t wait_ms;
  int fd;
};

auto barrier_child_main(const std::string &path,
                        const barrier_child_spec &spec) -> int {
  large_compare::external_barrier barrier;
  std::string error;
  barrier_child_report report{};
  report.index = spec.index;
  report.opened = barrier.open(path, spec.count, error) ? 1 : 0;
  if (report.opened != 0) {
    /* Timestamp before publishing the ready bit, so a parent that observes the
     * bit is guaranteed to record its release after this timestamp. */
    report.ready_ns = large_compare::now_ns();
    report.marked = barrier.mark_ready(spec.index, error) ? 1 : 0;
  }
  if (report.opened != 0 && report.marked != 0) {
    const std::uint64_t deadline =
        // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdint.h> to UINT64_C
        large_compare::now_ns() + spec.wait_ms * UINT64_C(1000000);
    report.go = barrier.wait_go(deadline, error) ? 1 : 0;
    report.observed_ns = large_compare::now_ns();
    report.aborted = error.find("aborted") != std::string::npos ? 1 : 0;
    report.timed_out = error.find("deadline") != std::string::npos ? 1 : 0;
  }
  const bool written = write_full(spec.fd, &report, sizeof(report));
  ::close(spec.fd);
  if (!written || report.opened == 0 || report.marked == 0) {
    return 1;
  }
  return 0;
}

void barrier_failure(const char *case_name, const std::string &error) {
  large_compare::print(stderr, "large_compare barrier-smoke: {}: {}\n",
                       case_name, error);
}

auto barrier_happy_case() -> bool {
  const std::uint32_t count = 3;
  const std::string path = smoke_path("barrier-happy");
  large_compare::barrier_admin admin;
  std::string error;
  if (!admin.create(path, count, error)) {
    barrier_failure("create", error);
    return false;
  }
  std::vector<pid_t> pids(count);
  std::vector<int> read_fds(count);
  for (std::uint32_t index = 0; index < count; ++index) {
    std::array<int, 2> fds{};
    if (::pipe(fds.data()) != 0) {
      barrier_failure("pipe", large_compare::error_text(errno));
      return false;
    }
    const pid_t pid = ::fork();
    if (pid == 0) {
      ::close(fds[0]);
      ::_exit(barrier_child_main(path, {count, index, kBarrierWaitMs, fds[1]}));
    }
    if (pid < 0) {
      barrier_failure("fork", large_compare::error_text(errno));
      return false;
    }
    ::close(fds[1]);
    pids[index] = pid;
    read_fds[index] = fds[0];
  }

  bool succeeded = true;
  const bool ready =
      admin.wait_ready(large_compare::now_ns() + UINT64_C(5000000000), error);
  const std::uint64_t go_store = large_compare::now_ns();
  if (ready) {
    admin.release_go();
  } else {
    admin.abort();
    succeeded = false;
    barrier_failure("ready", error);
  }

  for (std::uint32_t index = 0; index < count; ++index) {
    barrier_child_report report{};
    if (!read_full(read_fds[index], &report, sizeof(report))) {
      succeeded = false;
      barrier_failure("report", "could not read a child report");
    }
    ::close(read_fds[index]);
    int status = 0;
    if (!wait_for_child(pids[index], status) || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      succeeded = false;
      barrier_failure("child", "child exited before reporting success");
    }
    if (ready &&
        (report.index != index || report.opened == 0 || report.marked == 0 ||
         report.go == 0 || report.ready_ns == 0 || report.ready_ns > go_store ||
         report.observed_ns < go_store || report.aborted != 0 ||
         report.timed_out != 0)) {
      succeeded = false;
      barrier_failure("child", "child did not start after go");
    }
  }
  admin.close();
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  return succeeded;
}

auto barrier_abort_case() -> bool {
  const std::uint32_t count = 2;
  const std::string path = smoke_path("barrier-abort");
  large_compare::barrier_admin admin;
  std::string error;
  if (!admin.create(path, count, error)) {
    barrier_failure("create abort", error);
    return false;
  }
  std::vector<pid_t> pids(count);
  std::vector<int> read_fds(count);
  for (std::uint32_t index = 0; index < count; ++index) {
    std::array<int, 2> fds{};
    if (::pipe(fds.data()) != 0) {
      barrier_failure("pipe abort", large_compare::error_text(errno));
      return false;
    }
    const pid_t pid = ::fork();
    if (pid == 0) {
      ::close(fds[0]);
      ::_exit(barrier_child_main(path, {count, index, kBarrierWaitMs, fds[1]}));
    }
    if (pid < 0) {
      barrier_failure("fork abort", large_compare::error_text(errno));
      return false;
    }
    ::close(fds[1]);
    pids[index] = pid;
    read_fds[index] = fds[0];
  }

  bool succeeded =
      admin.wait_ready(large_compare::now_ns() + UINT64_C(5000000000), error);
  if (!succeeded) {
    barrier_failure("ready abort", error);
  }
  admin.abort();
  for (std::uint32_t index = 0; index < count; ++index) {
    barrier_child_report report{};
    if (!read_full(read_fds[index], &report, sizeof(report))) {
      succeeded = false;
      barrier_failure("report abort", "could not read a child report");
    }
    ::close(read_fds[index]);
    int status = 0;
    if (!wait_for_child(pids[index], status) || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      succeeded = false;
      barrier_failure("child abort", "child exited before reporting");
    }
    if (report.go != 0 || report.aborted == 0) {
      succeeded = false;
      barrier_failure("child abort", "child did not observe the abort");
    }
  }
  admin.close();
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  return succeeded;
}

auto barrier_timeout_case() -> bool {
  const std::string path = smoke_path("barrier-timeout");
  large_compare::barrier_admin admin;
  std::string error;
  if (!admin.create(path, 1, error)) {
    barrier_failure("create timeout", error);
    return false;
  }
  std::array<int, 2> fds{};
  if (::pipe(fds.data()) != 0) {
    barrier_failure("pipe timeout", large_compare::error_text(errno));
    return false;
  }
  const pid_t pid = ::fork();
  if (pid == 0) {
    ::close(fds[0]);
    ::_exit(barrier_child_main(path, {1, 0, kBarrierTimeoutWaitMs, fds[1]}));
  }
  if (pid < 0) {
    barrier_failure("fork timeout", large_compare::error_text(errno));
    return false;
  }
  ::close(fds[1]);
  bool succeeded =
      admin.wait_ready(large_compare::now_ns() + UINT64_C(5000000000), error);
  if (!succeeded) {
    barrier_failure("ready timeout", error);
  }
  barrier_child_report report{};
  if (!read_full(fds[0], &report, sizeof(report))) {
    succeeded = false;
    barrier_failure("report timeout", "could not read a child report");
  }
  ::close(fds[0]);
  int status = 0;
  if (!wait_for_child(pid, status) || !WIFEXITED(status) ||
      WEXITSTATUS(status) != 0) {
    succeeded = false;
    barrier_failure("child timeout", "child exited before reporting");
  }
  if (report.go != 0 || report.timed_out == 0) {
    succeeded = false;
    barrier_failure("child timeout", "child did not observe the deadline");
  }
  admin.close();
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  return succeeded;
}

auto barrier_validation_case() -> bool {
  const std::string path = smoke_path("barrier-validation");
  large_compare::barrier_admin admin;
  std::string error;
  if (!admin.create(path, 2, error)) {
    barrier_failure("create validation", error);
    return false;
  }
  bool succeeded = true;
  large_compare::external_barrier reader;
  if (reader.open(path, 3, error)) {
    succeeded = false;
    barrier_failure("validation", "accepted a mismatched stream count");
  }
  if (!reader.open(path, 2, error)) {
    succeeded = false;
    barrier_failure("validation", error);
  } else {
    if (reader.mark_ready(2, error)) {
      succeeded = false;
      barrier_failure("validation", "accepted an out-of-range index");
    }
    if (!reader.mark_ready(1, error)) {
      succeeded = false;
      barrier_failure("validation", error);
    }
    if (reader.ready_mask() != 2) {
      succeeded = false;
      barrier_failure("validation", "ready mask did not record the bit");
    }
  }
  reader.close();
  admin.close();
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  return succeeded;
}

auto barrier_single_use_case() -> bool {
  const std::string path = smoke_path("barrier-single-use");
  large_compare::barrier_admin admin;
  std::string error;
  if (!admin.create(path, 1, error)) {
    barrier_failure("create single-use", error);
    return false;
  }
  bool succeeded = true;
  large_compare::external_barrier reader;
  if (!reader.open(path, 1, error)) {
    barrier_failure("single-use open", error);
    succeeded = false;
  } else {
    if (!reader.mark_ready(0, error)) {
      barrier_failure("single-use ready", error);
      succeeded = false;
    }
    if (reader.mark_ready(0, error)) {
      barrier_failure("single-use duplicate", "accepted a duplicate index");
      succeeded = false;
    }
    if (!admin.release_go()) {
      barrier_failure("single-use release", "release did not win");
      succeeded = false;
    }
    if (admin.release_go()) {
      barrier_failure("single-use release", "accepted a second release");
      succeeded = false;
    }
    if (!reader.go()) {
      barrier_failure("single-use release", "go was not latched");
      succeeded = false;
    }
    if (reader.mark_ready(0, error)) {
      barrier_failure("single-use late ready", "accepted a ready after go");
      succeeded = false;
    }
    reader.close();
  }
  large_compare::external_barrier late;
  if (late.open(path, 1, error)) {
    barrier_failure("single-use late open", "accepted a late join");
    succeeded = false;
  }
  admin.abort();
  if (admin.go_value() != 1) {
    barrier_failure("single-use abort", "abort overwrote a released barrier");
    succeeded = false;
  }
  admin.close();
  std::error_code ignored;
  std::filesystem::remove(path, ignored);

  const std::string aborted_path = smoke_path("barrier-aborted-terminal");
  large_compare::barrier_admin aborted;
  if (!aborted.create(aborted_path, 1, error)) {
    barrier_failure("create aborted-terminal", error);
    return false;
  }
  aborted.abort();
  if (aborted.release_go()) {
    barrier_failure("aborted-terminal", "released an aborted barrier");
    succeeded = false;
  }
  large_compare::external_barrier late_aborted;
  if (late_aborted.open(aborted_path, 1, error)) {
    barrier_failure("aborted-terminal", "accepted a late join");
    succeeded = false;
  }
  aborted.close();
  std::filesystem::remove(aborted_path, ignored);
  return succeeded;
}

auto run_barrier_smoke() -> bool {
  bool succeeded = true;
  succeeded = barrier_happy_case() && succeeded;
  succeeded = barrier_abort_case() && succeeded;
  succeeded = barrier_timeout_case() && succeeded;
  succeeded = barrier_validation_case() && succeeded;
  succeeded = barrier_single_use_case() && succeeded;
  return succeeded;
}

struct stream_smoke_context {
  std::string self_path;
  std::string root;
  std::string barrier_path;
  std::uint32_t streams;
  std::uint64_t seed;
};

auto stream_child_config(const stream_smoke_context &context,
                         std::uint32_t index) -> large_compare::run_config {
  large_compare::run_config config;
  config.self_path = context.self_path;
  config.adapter = "mpmc";
  config.bytes = UINT64_C(1) << large_compare::kMibShift;
  config.chunk = UINT64_C(1) << large_compare::kMibShift;
  config.kind = large_compare::kKindDocument;
  config.track = "object";
  config.reps = 1;
  config.warmup_reps = 0;
  config.deadline_ms = kStreamSmokeDeadlineMs;
  config.stream_id = context.seed;
  config.barrier_file = context.barrier_path;
  config.stream_index = index;
  config.stream_count = context.streams;
  config.artifact_dir = context.root + "/run-" + std::to_string(index);
  config.jsonl_path = context.root + "/row-" + std::to_string(index) + ".jsonl";
  config.label = "stream-smoke";
  return config;
}

auto spawn_stream_children(const stream_smoke_context &context,
                           std::vector<pid_t> &pids) -> bool {
  for (std::uint32_t index = 0; index < context.streams; ++index) {
    const pid_t pid = ::fork();
    if (pid == 0) {
      const large_compare::run_config config =
          stream_child_config(context, index);
      std::string child_error;
      ::_exit(large_compare::run_supervisor(config, child_error) ? 0 : 1);
    }
    if (pid < 0) {
      large_compare::print(stderr, "large_compare stream-smoke: fork: {}\n",
                           large_compare::error_text(errno));
      return false;
    }
    pids[index] = pid;
  }
  return true;
}

struct stream_release {
  bool succeeded = true;
  std::uint64_t go_store = 0;
};

auto release_stream_children(large_compare::barrier_admin &admin,
                             const std::vector<pid_t> &pids,
                             const stream_smoke_context &context,
                             std::string &error) -> stream_release {
  stream_release release;
  const bool ready =
      admin.wait_ready(large_compare::now_ns() + UINT64_C(15000000000), error);
  release.go_store = large_compare::now_ns();
  if (ready) {
    admin.release_go();
  } else {
    admin.abort();
    release.succeeded = false;
    large_compare::print(stderr, "large_compare stream-smoke: {}\n", error);
  }
  admin.close();
  for (std::uint32_t index = 0; index < context.streams; ++index) {
    int status = 0;
    if (!wait_for_child(pids[index], status) || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      release.succeeded = false;
      large_compare::print(
          stderr, "large_compare stream-smoke: stream {} failed\n", index);
    }
  }
  return release;
}

void read_stream_row(const std::string &path, std::vector<std::string> &lines) {
  std::ifstream input(path);
  std::string line;
  while (std::getline(input, line)) {
    if (!line.empty()) {
      lines.push_back(line);
    }
  }
}

auto check_stream_row(const std::string &row, std::uint32_t index,
                      const stream_smoke_context &context,
                      const std::array<char, kStreamIdBytes> &expected_id,
                      std::uint64_t go_store) -> bool {
  const std::string status = large_compare::json_string_field(row, "status");
  const std::string stream_id =
      large_compare::json_string_field(row, "stream_id");
  const std::string first_touch =
      large_compare::json_string_field(row, "first_touch");
  const std::uint64_t started_ns =
      large_compare::json_number_field(row, "started_ns");
  const std::uint64_t finished_ns =
      large_compare::json_number_field(row, "finished_ns");
  const std::uint64_t completion_ns =
      large_compare::json_number_field(row, "completion_ns");
  const std::uint64_t stream_index =
      large_compare::json_number_field(row, "stream_index");
  const std::uint64_t stream_count =
      large_compare::json_number_field(row, "stream_count");
  const std::uint64_t slots = large_compare::json_number_field(row, "slots");
  const std::uint64_t pool_slots =
      large_compare::json_number_field(row, "pool_slots");
  return status == "pass" && stream_id == expected_id.data() &&
         stream_index == index && stream_count == context.streams &&
         started_ns >= go_store && finished_ns >= started_ns &&
         completion_ns != 0 && first_touch == "warmup-fill-2x-ring-slots" &&
         slots == 2 && pool_slots == 2;
}

auto verify_stream_rows(const stream_smoke_context &context,
                        std::uint64_t go_store) -> bool {
  std::array<char, kStreamIdBytes> expected_id{};
  large_compare::copy_text(std::format("0x{:x}", context.seed),
                           expected_id.data(), expected_id.size());
  bool succeeded = true;
  for (std::uint32_t index = 0; index < context.streams; ++index) {
    const std::string row_path =
        context.root + "/row-" + std::to_string(index) + ".jsonl";
    std::vector<std::string> lines;
    read_stream_row(row_path, lines);
    if (lines.size() != 1) {
      succeeded = false;
      large_compare::print(
          stderr, "large_compare stream-smoke: stream {} wrote {} rows\n",
          index, lines.size());
      continue;
    }
    if (!check_stream_row(lines.front(), index, context, expected_id,
                          go_store)) {
      succeeded = false;
      large_compare::print(
          stderr, "large_compare stream-smoke: stream {} row mismatch\n",
          index);
    }
  }
  return succeeded;
}

auto run_stream_smoke(const std::string &self_path) -> bool {
  const std::string root = smoke_path("streams");
  const stream_smoke_context context{self_path, root, root + "/barrier", 4,
                                     UINT64_C(0x4f3c2b1a09d8e7f6)};
  std::error_code ignored;
  std::filesystem::create_directories(context.root, ignored);

  large_compare::barrier_admin admin;
  std::string error;
  if (!admin.create(context.barrier_path, context.streams, error)) {
    large_compare::print(stderr, "large_compare stream-smoke: {}\n", error);
    return false;
  }

  std::vector<pid_t> pids(context.streams, -1);
  if (!spawn_stream_children(context, pids)) {
    admin.abort();
    return false;
  }

  const stream_release release =
      release_stream_children(admin, pids, context, error);
  std::filesystem::remove(context.barrier_path, ignored);
  const bool verified = verify_stream_rows(context, release.go_store);
  std::filesystem::remove_all(context.root, ignored);
  return release.succeeded && verified;
}

auto run_selftest_command(int argc, char **argv) -> int {
  (void)argc;
  (void)argv;
  std::string error;
  if (!large_compare::selftest_detail::run_selftest(error)) {
    large_compare::print(stderr, "large_compare selftest: {}\n", error);
    return 1;
  }
  large_compare::print(stdout, "large_compare selftest: ok\n");
  return 0;
}

auto run_barrier_smoke_command(int argc, char **argv) -> int {
  (void)argc;
  (void)argv;
  if (!run_barrier_smoke()) {
    large_compare::print(stderr, "large_compare barrier-smoke: failed\n");
    return 1;
  }
  large_compare::print(stdout, "large_compare barrier-smoke: ok\n");
  return 0;
}

auto run_stream_smoke_command(int argc, char **argv) -> int {
  (void)argc;
  if (!run_stream_smoke(executable_path(*argv))) {
    large_compare::print(stderr, "large_compare stream-smoke: failed\n");
    return 1;
  }
  large_compare::print(stdout, "large_compare stream-smoke: ok\n");
  return 0;
}

auto run_barrier_command(int argc, char **argv) -> int {
  std::string path;
  std::string operation;
  std::uint32_t count = 0;
  const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
  for (std::size_t index = 2; index < arguments.size(); ++index) {
    if (std::strcmp(arguments[index], "--file") == 0 &&
        index + 1 < arguments.size()) {
      path = arguments[++index];
    } else if (std::strcmp(arguments[index], "--count") == 0 &&
               index + 1 < arguments.size()) {
      char *end = nullptr;
      const std::uint64_t value = std::strtoul(arguments[++index], &end, 10);
      if (end == arguments[index] || *end != '\0' || value == 0 ||
          value > UINT32_MAX) {
        large_compare::print(stderr,
                             "large_compare barrier: invalid --count\n");
        return 2;
      }
      count = static_cast<std::uint32_t>(value);
    } else if (std::strcmp(arguments[index], "--op") == 0 &&
               index + 1 < arguments.size()) {
      operation = arguments[++index];
    } else {
      large_compare::print(stderr,
                           "large_compare barrier: unknown argument {}\n",
                           arguments[index]);
      return 2;
    }
  }
  if (path.empty() || count == 0 ||
      (operation != "go" && operation != "abort")) {
    large_compare::print(stderr, "large_compare barrier: --file, --count, and "
                                 "--op go|abort are required\n");
    return 2;
  }
  large_compare::external_barrier barrier;
  std::string error;
  if (!barrier.open(path, count, error, operation == "abort")) {
    large_compare::print(stderr, "large_compare barrier: {}\n", error);
    return 1;
  }
  if (operation == "go" && !barrier.release_go()) {
    large_compare::print(stderr,
                         "large_compare barrier: release refused: aborted or "
                         "not all streams are ready\n");
    return 1;
  }
  if (operation == "go") {
    large_compare::print(stdout, "{}\n", large_compare::now_ns());
    return 0;
  }
  if (operation == "abort") {
    barrier.abort();
    if (barrier.go_value() != UINT64_C(2) &&
        barrier.go_value() != UINT64_C(1)) {
      large_compare::print(
          stderr, "large_compare barrier: abort did not reach a terminal "
                  "state\n");
      return 1;
    }
  }
  return 0;
}

auto run_worker_command(int argc, char **argv) -> int {
  std::string config_path;
  const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
  for (std::size_t index = 2; index < arguments.size(); ++index) {
    if (std::strcmp(arguments[index], "--config") == 0 &&
        index + 1 < arguments.size()) {
      config_path = arguments[++index];
    } else {
      large_compare::print(stderr,
                           "large_compare worker: unknown argument {}\n",
                           arguments[index]);
      return 2;
    }
  }
  if (config_path.empty()) {
    large_compare::print(stderr,
                         "large_compare worker: --config is required\n");
    return 2;
  }
  large_compare::worker_config config;
  std::string error;
  if (!large_compare::read_worker_config(config_path, config, error)) {
    large_compare::print(stderr, "large_compare worker: {}\n", error);
    return 1;
  }
  const int result = large_compare::run_worker(config, error);
  if (result != 0) {
    large_compare::print(stderr, "large_compare worker: {}\n", error);
  }
  return result;
}

void install_run_signals() {
  (void)std::signal(SIGINT, on_signal);
  (void)std::signal(SIGTERM, on_signal);
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <signal.h> to SIGHUP
  (void)std::signal(SIGHUP, on_signal);
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <signal.h> to SIGQUIT
  (void)std::signal(SIGQUIT, on_signal);
}

auto run_benchmark_command(int argc, char **argv) -> int {
  large_compare::run_config config;
  config.self_path = executable_path(*argv);
  bool help = false;
  std::string error;
  if (!parse_run(argc, argv, config, help, error)) {
    if (help) {
      return 0;
    }
    large_compare::print(stderr, "large_compare run: {}\n", error);
    return 2;
  }
  install_run_signals();
  if (!large_compare::run_supervisor(config, error)) {
    large_compare::print(stderr, "large_compare run: {}\n", error);
    return 1;
  }
  return 0;
}

struct command_entry {
  const char *name;
  int (*run)(int, char **);
};

constexpr std::array<command_entry, 6> kCommands{{
    {"selftest", run_selftest_command},
    {"barrier-smoke", run_barrier_smoke_command},
    {"stream-smoke", run_stream_smoke_command},
    {"barrier", run_barrier_command},
    {"worker", run_worker_command},
    {"run", run_benchmark_command},
}};

} // namespace

auto main(int argc, char **argv) -> int try {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <signal.h> to sigset_t
  sigset_t empty_mask{};
  sigemptyset(&empty_mask);
  /* `pthread_sigmask` is the thread-safe form of `sigprocmask`; this runs on
   * the main thread before any worker is created. */
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <signal.h> to SIG_SETMASK
  (void)::pthread_sigmask(SIG_SETMASK, &empty_mask, nullptr);
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <signal.h> to SIGPIPE
  (void)std::signal(SIGPIPE, SIG_IGN);
  if (argc < 2) {
    usage();
    return 2;
  }
  const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
  for (const auto &command : kCommands) {
    if (std::strcmp(arguments[1], command.name) == 0) {
      return command.run(argc, argv);
    }
  }
  usage();
  return 2;
} catch (const std::exception &e) {
  large_compare::print(stderr, "large_compare: uncaught exception: {}\n",
                       e.what());
  return 1;
} catch (...) {
  large_compare::print(stderr, "large_compare: uncaught unknown exception\n");
  return 1;
}
