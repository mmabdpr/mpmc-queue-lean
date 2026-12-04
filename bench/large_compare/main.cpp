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
#include <fstream>
// NOLINTNEXTLINE(modernize-deprecated-headers): PATH_MAX is a POSIX symbol that the include model maps from <limits.h>
#include <limits.h>
#include <pthread.h>
// NOLINTNEXTLINE(modernize-deprecated-headers): sigemptyset and the signal constants are POSIX symbols mapped from <signal.h>
#include <signal.h>
// NOLINTNEXTLINE(modernize-deprecated-headers): realpath is a POSIX symbol that the include model maps from <stdlib.h>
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
  std::array<char, PATH_MAX> buffer{};
  const ssize_t length =
      readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
  if (length > 0) {
    buffer[length] = '\0';
    return std::string(buffer.data());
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
  large_compare::g_supervisor_interrupted = 1;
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

auto take_value(int argc, char **argv, int &index, std::string &value,
                const char *name, std::string &error) -> bool {
  const std::string argument = argv[index];
  const std::string prefix = std::string(name) + "=";
  if (argument.rfind(prefix, 0) == 0) {
    value = argument.substr(prefix.size());
    return true;
  }
  if (argument == name) {
    if (index + 1 >= argc) {
      error = std::string("missing value for ") + name;
      return false;
    }
    value = argv[++index];
    return true;
  }
  return false;
}

auto parse_run(int argc, char **argv, large_compare::run_config &config,
               bool &help, std::string &error) -> bool {
  help = false;
  for (int i = 2; i < argc; ++i) {
    std::string value;
    if (take_value(argc, argv, i, value, "--adapter", error)) {
      config.adapter = value;
    } else if (take_value(argc, argv, i, value, "--bytes", error)) {
      bool succeeded = false;
      config.bytes = large_compare::parse_size_arg(value.c_str(), succeeded);
      if (!succeeded) {
        error = "invalid --bytes";
        return false;
      }
    } else if (take_value(argc, argv, i, value, "--chunk", error)) {
      bool succeeded = false;
      config.chunk = large_compare::parse_size_arg(value.c_str(), succeeded);
      if (!succeeded) {
        error = "invalid --chunk";
        return false;
      }
    } else if (take_value(argc, argv, i, value, "--kind", error)) {
      if (!large_compare::parse_kind(value, config.kind)) {
        error = "invalid --kind";
        return false;
      }
    } else if (take_value(argc, argv, i, value, "--track", error)) {
      config.track = value;
    } else if (take_value(argc, argv, i, value, "--reps", error)) {
      bool succeeded = false;
      const std::uint64_t parsed =
          large_compare::parse_u64_arg(value.c_str(), succeeded);
      if (!succeeded || parsed > UINT32_MAX) {
        error = "invalid --reps";
        return false;
      }
      config.reps = static_cast<std::uint32_t>(parsed);
    } else if (take_value(argc, argv, i, value, "--warmup", error)) {
      bool succeeded = false;
      const std::uint64_t parsed =
          large_compare::parse_u64_arg(value.c_str(), succeeded);
      if (!succeeded || parsed > UINT32_MAX) {
        error = "invalid --warmup";
        return false;
      }
      config.warmup_reps = static_cast<std::uint32_t>(parsed);
    } else if (take_value(argc, argv, i, value, "--window", error)) {
      bool succeeded = false;
      config.window_override =
          large_compare::parse_u64_arg(value.c_str(), succeeded);
      if (!succeeded) {
        error = "invalid --window";
        return false;
      }
    } else if (take_value(argc, argv, i, value, "--slots", error)) {
      bool succeeded = false;
      config.slots_override =
          large_compare::parse_u64_arg(value.c_str(), succeeded);
      if (!succeeded) {
        error = "invalid --slots";
        return false;
      }
    } else if (take_value(argc, argv, i, value, "--deadline-ms", error)) {
      bool succeeded = false;
      config.deadline_ms =
          large_compare::parse_u64_arg(value.c_str(), succeeded);
      if (!succeeded) {
        error = "invalid --deadline-ms";
        return false;
      }
    } else if (std::strcmp(argv[i], "--prezero") == 0) {
      config.prezero = true;
    } else if (take_value(argc, argv, i, value, "--rep-index", error)) {
      bool succeeded = false;
      const std::uint64_t parsed =
          large_compare::parse_u64_arg(value.c_str(), succeeded);
      if (!succeeded || parsed > UINT32_MAX) {
        error = "invalid --rep-index";
        return false;
      }
      config.rep_index = static_cast<std::uint32_t>(parsed);
    } else if (take_value(argc, argv, i, value, "--stream-id", error)) {
      bool succeeded = false;
      config.stream_id =
          large_compare::parse_stream_id_arg(value.c_str(), succeeded);
      if (!succeeded) {
        error = "invalid --stream-id (need a nonzero decimal or 0x id)";
        return false;
      }
    } else if (take_value(argc, argv, i, value, "--barrier-file", error)) {
      config.barrier_file = value;
    } else if (take_value(argc, argv, i, value, "--stream-index", error)) {
      bool succeeded = false;
      const std::uint64_t parsed =
          large_compare::parse_u64_arg(value.c_str(), succeeded);
      if (!succeeded || parsed > UINT32_MAX) {
        error = "invalid --stream-index";
        return false;
      }
      config.stream_index = static_cast<std::uint32_t>(parsed);
    } else if (take_value(argc, argv, i, value, "--stream-count", error)) {
      bool succeeded = false;
      const std::uint64_t parsed =
          large_compare::parse_u64_arg(value.c_str(), succeeded);
      if (!succeeded || parsed > UINT32_MAX) {
        error = "invalid --stream-count";
        return false;
      }
      config.stream_count = static_cast<std::uint32_t>(parsed);
    } else if (take_value(argc, argv, i, value, "--jsonl", error)) {
      config.jsonl_path = value;
    } else if (take_value(argc, argv, i, value, "--artifacts", error)) {
      config.artifact_dir = value;
    } else if (take_value(argc, argv, i, value, "--label", error)) {
      config.label = value;
    } else if (take_value(argc, argv, i, value, "--redis-socket", error)) {
      config.redis_socket = value;
    } else if (take_value(argc, argv, i, value, "--redis-data-key", error)) {
      config.redis_data_key = value;
    } else if (take_value(argc, argv, i, value, "--redis-ack-key", error)) {
      config.redis_ack_key = value;
    } else if (take_value(argc, argv, i, value, "--nats-host", error)) {
      config.nats_host = value;
    } else if (take_value(argc, argv, i, value, "--nats-port", error)) {
      bool succeeded = false;
      const std::uint64_t parsed =
          large_compare::parse_u64_arg(value.c_str(), succeeded);
      if (!succeeded || parsed > 65535) {
        error = "invalid --nats-port";
        return false;
      }
      config.nats_port = static_cast<int>(parsed);
    } else if (take_value(argc, argv, i, value, "--nats-subject", error)) {
      config.nats_subject = value;
    } else if (take_value(argc, argv, i, value, "--nats-ack-subject", error)) {
      config.nats_ack_subject = value;
    } else if (take_value(argc, argv, i, value, "--iceoryx-service", error)) {
      config.iceoryx_service = value;
    } else if (take_value(argc, argv, i, value, "--iceoryx-ack-service",
                          error)) {
      config.iceoryx_ack_service = value;
    } else if (take_value(argc, argv, i, value, "--iceoryx-binary", error)) {
      config.iceoryx_binary = value;
    } else if (take_value(argc, argv, i, value, "--server-pid", error)) {
      bool succeeded = false;
      const std::uint64_t parsed =
          large_compare::parse_u64_arg(value.c_str(), succeeded);
      if (!succeeded || parsed > INT_MAX) {
        error = "invalid --server-pid";
        return false;
      }
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
      config.server_pid = static_cast<pid_t>(parsed);
    } else if (std::strcmp(argv[i], "--help") == 0) {
      usage();
      /* Help is terminal: `main` returns before starting a run. */
      help = true;
      return false;
    } else {
      error = std::string("unknown argument: ") + argv[i];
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
  if (temp != nullptr && temp[0] != '\0') {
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
  const char *bytes = static_cast<const char *>(data);
  std::size_t written = 0;
  while (written < size) {
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
    const ssize_t result = ::write(descriptor, bytes + written, size - written);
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
  char *bytes = static_cast<char *>(data);
  std::size_t read_bytes = 0;
  while (read_bytes < size) {
    const ssize_t result =
        ::read(descriptor, bytes + read_bytes, size - read_bytes);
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
  (void)std::fprintf(stderr, "large_compare barrier-smoke: %s: %s\n", case_name,
                     error.c_str());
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
      ::_exit(barrier_child_main(path, {count, index, 5000, fds[1]}));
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
      ::_exit(barrier_child_main(path, {count, index, 5000, fds[1]}));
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
    ::_exit(barrier_child_main(path, {1, 0, 20, fds[1]}));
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

auto run_stream_smoke(const std::string &self_path) -> bool {
  const std::uint32_t streams = 4;
  const std::uint64_t seed = UINT64_C(0x4f3c2b1a09d8e7f6);
  const std::string root = smoke_path("streams");
  const std::string barrier_path = root + "/barrier";
  std::error_code ignored;
  std::filesystem::create_directories(root, ignored);

  large_compare::barrier_admin admin;
  std::string error;
  if (!admin.create(barrier_path, streams, error)) {
    (void)std::fprintf(stderr, "large_compare stream-smoke: %s\n",
                       error.c_str());
    return false;
  }

  std::vector<pid_t> pids(streams, -1);
  for (std::uint32_t index = 0; index < streams; ++index) {
    const pid_t pid = ::fork();
    if (pid == 0) {
      large_compare::run_config config;
      config.self_path = self_path;
      config.adapter = "mpmc";
      config.bytes = UINT64_C(1) << 20U;
      config.chunk = UINT64_C(1) << 20U;
      config.kind = large_compare::kKindDocument;
      config.track = "object";
      config.reps = 1;
      config.warmup_reps = 0;
      config.deadline_ms = 20000;
      config.stream_id = seed;
      config.barrier_file = barrier_path;
      config.stream_index = index;
      config.stream_count = streams;
      config.artifact_dir = root + "/run-" + std::to_string(index);
      config.jsonl_path = root + "/row-" + std::to_string(index) + ".jsonl";
      config.label = "stream-smoke";
      std::string child_error;
      ::_exit(large_compare::run_supervisor(config, child_error) ? 0 : 1);
    }
    if (pid < 0) {
      (void)std::fprintf(stderr, "large_compare stream-smoke: fork: %s\n",
                         large_compare::error_text(errno).c_str());
      admin.abort();
      return false;
    }
    pids[index] = pid;
  }

  bool succeeded = true;
  const bool ready =
      admin.wait_ready(large_compare::now_ns() + UINT64_C(15000000000), error);
  const std::uint64_t go_store = large_compare::now_ns();
  if (ready) {
    admin.release_go();
  } else {
    admin.abort();
    succeeded = false;
    (void)std::fprintf(stderr, "large_compare stream-smoke: %s\n",
                       error.c_str());
  }
  admin.close();
  for (std::uint32_t index = 0; index < streams; ++index) {
    int status = 0;
    if (!wait_for_child(pids[index], status) || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      succeeded = false;
      (void)std::fprintf(
          stderr, "large_compare stream-smoke: stream %u failed\n", index);
    }
  }
  std::filesystem::remove(barrier_path, ignored);

  std::array<char, 32> expected_id{};
  (void)std::snprintf(expected_id.data(), expected_id.size(), "0x%llx",
                      static_cast<unsigned long long>(seed));
  for (std::uint32_t index = 0; index < streams; ++index) {
    const std::string row_path =
        root + "/row-" + std::to_string(index) + ".jsonl";
    std::ifstream input(row_path);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(input, line)) {
      if (!line.empty()) {
        lines.push_back(line);
      }
    }
    if (lines.size() != 1) {
      succeeded = false;
      (void)std::fprintf(
          stderr, "large_compare stream-smoke: stream %u wrote %zu rows\n",
          index, lines.size());
      continue;
    }
    const std::string &row = lines.front();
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
    if (status != "pass" || stream_id != expected_id.data() ||
        stream_index != index || stream_count != streams ||
        started_ns < go_store || finished_ns < started_ns ||
        completion_ns == 0 || first_touch != "warmup-fill-2x-ring-slots" ||
        slots != 2 || pool_slots != 2) {
      succeeded = false;
      (void)std::fprintf(stderr,
                         "large_compare stream-smoke: stream %u row mismatch\n",
                         index);
    }
  }
  std::filesystem::remove_all(root, ignored);
  return succeeded;
}

} // namespace

auto main(int argc, char **argv) -> int try {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <signal.h> to sigset_t
  sigset_t empty_mask;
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
  const std::string command = argv[1];
  if (command == "selftest") {
    std::string error;
    if (!large_compare::selftest_detail::run_selftest(error)) {
      (void)std::fprintf(stderr, "large_compare selftest: %s\n", error.c_str());
      return 1;
    }
    std::printf("large_compare selftest: ok\n");
    return 0;
  }
  if (command == "barrier-smoke") {
    if (!run_barrier_smoke()) {
      (void)std::fprintf(stderr, "large_compare barrier-smoke: failed\n");
      return 1;
    }
    std::printf("large_compare barrier-smoke: ok\n");
    return 0;
  }
  if (command == "stream-smoke") {
    if (!run_stream_smoke(executable_path(argv[0]))) {
      (void)std::fprintf(stderr, "large_compare stream-smoke: failed\n");
      return 1;
    }
    std::printf("large_compare stream-smoke: ok\n");
    return 0;
  }
  if (command == "barrier") {
    std::string path;
    std::string operation;
    std::uint32_t count = 0;
    for (int i = 2; i < argc; ++i) {
      if (std::strcmp(argv[i], "--file") == 0 && i + 1 < argc) {
        path = argv[++i];
      } else if (std::strcmp(argv[i], "--count") == 0 && i + 1 < argc) {
        char *end = nullptr;
        const std::uint64_t value = std::strtoul(argv[++i], &end, 10);
        if (end == argv[i] || *end != '\0' || value == 0 ||
            value > UINT32_MAX) {
          (void)std::fprintf(stderr,
                             "large_compare barrier: invalid --count\n");
          return 2;
        }
        count = static_cast<std::uint32_t>(value);
      } else if (std::strcmp(argv[i], "--op") == 0 && i + 1 < argc) {
        operation = argv[++i];
      } else {
        (void)std::fprintf(
            stderr, "large_compare barrier: unknown argument %s\n", argv[i]);
        return 2;
      }
    }
    if (path.empty() || count == 0 ||
        (operation != "go" && operation != "abort")) {
      (void)std::fprintf(stderr, "large_compare barrier: --file, --count, and "
                                 "--op go|abort are required\n");
      return 2;
    }
    large_compare::external_barrier barrier;
    std::string error;
    if (!barrier.open(path, count, error, operation == "abort")) {
      (void)std::fprintf(stderr, "large_compare barrier: %s\n", error.c_str());
      return 1;
    }
    if (operation == "go" && !barrier.release_go()) {
      (void)std::fprintf(
          stderr, "large_compare barrier: release refused: aborted or not "
                  "all streams are ready\n");
      return 1;
    }
    if (operation == "go") {
      std::printf("%llu\n",
                  static_cast<unsigned long long>(large_compare::now_ns()));
      return 0;
    }
    if (operation == "abort") {
      barrier.abort();
      if (barrier.go_value() != UINT64_C(2) &&
          barrier.go_value() != UINT64_C(1)) {
        (void)std::fprintf(
            stderr, "large_compare barrier: abort did not reach a terminal "
                    "state\n");
        return 1;
      }
    }
    return 0;
  }
  if (command == "worker") {
    std::string config_path;
    for (int i = 2; i < argc; ++i) {
      if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
        config_path = argv[++i];
      } else {
        (void)std::fprintf(
            stderr, "large_compare worker: unknown argument %s\n", argv[i]);
        return 2;
      }
    }
    if (config_path.empty()) {
      (void)std::fprintf(stderr,
                         "large_compare worker: --config is required\n");
      return 2;
    }
    large_compare::worker_config config;
    std::string error;
    if (!large_compare::read_worker_config(config_path, config, error)) {
      (void)std::fprintf(stderr, "large_compare worker: %s\n", error.c_str());
      return 1;
    }
    const int result = large_compare::run_worker(config, error);
    if (result != 0) {
      (void)std::fprintf(stderr, "large_compare worker: %s\n", error.c_str());
    }
    return result;
  }
  if (command == "run") {
    large_compare::run_config config;
    config.self_path = executable_path(argv[0]);
    bool help = false;
    std::string error;
    if (!parse_run(argc, argv, config, help, error)) {
      if (help) {
        return 0;
      }
      (void)std::fprintf(stderr, "large_compare run: %s\n", error.c_str());
      return 2;
    }
    (void)std::signal(SIGINT, on_signal);
    (void)std::signal(SIGTERM, on_signal);
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <signal.h> to SIGHUP
    (void)std::signal(SIGHUP, on_signal);
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <signal.h> to SIGQUIT
    (void)std::signal(SIGQUIT, on_signal);
    if (!large_compare::run_supervisor(config, error)) {
      (void)std::fprintf(stderr, "large_compare run: %s\n", error.c_str());
      return 1;
    }
    return 0;
  }
  usage();
  return 2;
} catch (const std::exception &e) {
  (void)std::fprintf(stderr, "large_compare: uncaught exception: %s\n",
                     e.what());
  return 1;
} catch (...) {
  (void)std::fprintf(stderr, "large_compare: uncaught unknown exception\n");
  return 1;
}
