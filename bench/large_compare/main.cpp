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

#include "common/selftest.h"
#include "common/supervisor.h"
#include "common/worker.h"
#include "common/worker_config.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits.h>
#include <string>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace {

std::string executable_path(const char *argv0) {
#if defined(__APPLE__)
  char buffer[PATH_MAX];
  std::uint32_t size = sizeof(buffer);
  if (_NSGetExecutablePath(buffer, &size) == 0) {
    char resolved[PATH_MAX];
    if (realpath(buffer, resolved) != nullptr) {
      return std::string(resolved);
    }
    return std::string(buffer);
  }
#elif defined(__linux__)
  char buffer[PATH_MAX];
  const ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
  if (length > 0) {
    buffer[length] = '\0';
    return std::string(buffer);
  }
#endif
  char resolved[PATH_MAX];
  if (argv0 != nullptr && realpath(argv0, resolved) != nullptr) {
    return std::string(resolved);
  }
  return argv0 == nullptr ? std::string() : std::string(argv0);
}

void on_signal(int signal_number) {
  (void)signal_number;
  large_compare::g_supervisor_interrupted = 1;
}

void usage() {
  std::fputs(
      "usage: large_compare selftest\n"
      "       large_compare worker --config PATH\n"
      "       large_compare run --adapter NAME --bytes N --chunk N\n"
      "              [--kind document|records|array]\n"
      "              [--track object|transport] [--reps N] [--warmup N]\n"
      "              [--window N] [--slots N] [--deadline-ms N] [--prezero]\n"
      "              [--rep-index N]\n"
      "              [--jsonl FILE] [--artifacts DIR] [--label TEXT]\n"
      "              [--redis-socket PATH] [--redis-data-key K]\n"
      "              [--redis-ack-key K] [--nats-host H] [--nats-port N]\n"
      "              [--nats-subject S] [--nats-ack-subject S]\n"
      "              [--iceoryx-service S] [--iceoryx-ack-service S]\n"
      "              [--server-pid PID]\n",
      stderr);
}

bool take_value(int argc, char **argv, int &index, std::string &value,
                const char *name, std::string &error) {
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

bool parse_run(int argc, char **argv, large_compare::run_config &config,
               std::string &error) {
  for (int i = 2; i < argc; ++i) {
    std::string value;
    if (take_value(argc, argv, i, value, "--adapter", error)) {
      config.adapter = value;
    } else if (take_value(argc, argv, i, value, "--bytes", error)) {
      bool ok = false;
      config.bytes = large_compare::parse_size_arg(value.c_str(), ok);
      if (!ok) {
        error = "invalid --bytes";
        return false;
      }
    } else if (take_value(argc, argv, i, value, "--chunk", error)) {
      bool ok = false;
      config.chunk = large_compare::parse_size_arg(value.c_str(), ok);
      if (!ok) {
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
      bool ok = false;
      const std::uint64_t parsed = large_compare::parse_u64_arg(value.c_str(),
                                                                ok);
      if (!ok || parsed > UINT32_MAX) {
        error = "invalid --reps";
        return false;
      }
      config.reps = static_cast<std::uint32_t>(parsed);
    } else if (take_value(argc, argv, i, value, "--warmup", error)) {
      bool ok = false;
      const std::uint64_t parsed = large_compare::parse_u64_arg(value.c_str(),
                                                                ok);
      if (!ok || parsed > UINT32_MAX) {
        error = "invalid --warmup";
        return false;
      }
      config.warmup_reps = static_cast<std::uint32_t>(parsed);
    } else if (take_value(argc, argv, i, value, "--window", error)) {
      bool ok = false;
      config.window_override = large_compare::parse_u64_arg(value.c_str(), ok);
      if (!ok) {
        error = "invalid --window";
        return false;
      }
    } else if (take_value(argc, argv, i, value, "--slots", error)) {
      bool ok = false;
      config.slots_override = large_compare::parse_u64_arg(value.c_str(), ok);
      if (!ok) {
        error = "invalid --slots";
        return false;
      }
    } else if (take_value(argc, argv, i, value, "--deadline-ms", error)) {
      bool ok = false;
      config.deadline_ms = large_compare::parse_u64_arg(value.c_str(), ok);
      if (!ok) {
        error = "invalid --deadline-ms";
        return false;
      }
    } else if (std::strcmp(argv[i], "--prezero") == 0) {
      config.prezero = true;
    } else if (take_value(argc, argv, i, value, "--rep-index", error)) {
      bool ok = false;
      const std::uint64_t parsed = large_compare::parse_u64_arg(value.c_str(),
                                                                ok);
      if (!ok || parsed > UINT32_MAX) {
        error = "invalid --rep-index";
        return false;
      }
      config.rep_index = static_cast<std::uint32_t>(parsed);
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
      bool ok = false;
      const std::uint64_t parsed = large_compare::parse_u64_arg(value.c_str(),
                                                                ok);
      if (!ok || parsed > 65535) {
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
      bool ok = false;
      const std::uint64_t parsed = large_compare::parse_u64_arg(value.c_str(),
                                                                ok);
      if (!ok || parsed > INT_MAX) {
        error = "invalid --server-pid";
        return false;
      }
      config.server_pid = static_cast<pid_t>(parsed);
    } else if (std::strcmp(argv[i], "--help") == 0) {
      usage();
      std::exit(0);
    } else {
      error = std::string("unknown argument: ") + argv[i];
      return false;
    }
  }
  return true;
}

} // namespace

int main(int argc, char **argv) {
  std::signal(SIGPIPE, SIG_IGN);
  if (argc < 2) {
    usage();
    return 2;
  }
  const std::string command = argv[1];
  if (command == "selftest") {
    std::string error;
    if (!large_compare::selftest_detail::run_selftest(error)) {
      std::fprintf(stderr, "large_compare selftest: %s\n", error.c_str());
      return 1;
    }
    std::printf("large_compare selftest: ok\n");
    return 0;
  }
  if (command == "worker") {
    std::string config_path;
    for (int i = 2; i < argc; ++i) {
      if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
        config_path = argv[++i];
      } else {
        std::fprintf(stderr, "large_compare worker: unknown argument %s\n",
                     argv[i]);
        return 2;
      }
    }
    if (config_path.empty()) {
      std::fprintf(stderr, "large_compare worker: --config is required\n");
      return 2;
    }
    large_compare::worker_config config;
    std::string error;
    if (!large_compare::read_worker_config(config_path, config, error)) {
      std::fprintf(stderr, "large_compare worker: %s\n", error.c_str());
      return 1;
    }
    const int result = large_compare::run_worker(config, error);
    if (result != 0) {
      std::fprintf(stderr, "large_compare worker: %s\n", error.c_str());
    }
    return result;
  }
  if (command == "run") {
    large_compare::run_config config;
    config.self_path = executable_path(argv[0]);
    std::string error;
    if (!parse_run(argc, argv, config, error)) {
      std::fprintf(stderr, "large_compare run: %s\n", error.c_str());
      return 2;
    }
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::signal(SIGHUP, on_signal);
    std::signal(SIGQUIT, on_signal);
    if (!large_compare::run_supervisor(config, error)) {
      std::fprintf(stderr, "large_compare run: %s\n", error.c_str());
      return 1;
    }
    return 0;
  }
  usage();
  return 2;
}
