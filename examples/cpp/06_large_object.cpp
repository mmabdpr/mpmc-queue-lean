// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// Scenario: stream a 4 GiB or 8 GiB logical object through a dedicated
// shared-memory channel without materializing the object.
//
// Usage:
//   bazel run -c opt //examples/cpp:06_large_object -- \
//     --bytes 64M --chunk 4M --slots 8 --kind records
//
// The default is small for CI; pass 4G or 8G for a production-sized run.
// The wire format is documented in examples/large_object/README.md.

#include "mpmc/shm.hpp"

#include <atomic>
#include <chrono>
#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>

namespace {

constexpr std::uint64_t kHeaderBytes = 64;
constexpr std::uint64_t kMagic = UINT64_C(0x4d504d434c415247);
constexpr std::uint32_t kVersion = 1;
constexpr std::uint16_t kKindArray = 1;
constexpr std::uint16_t kKindRecords = 2;
constexpr std::uint16_t kFlagLast = 1;
constexpr std::uint64_t kHashOffset = UINT64_C(0xcbf29ce484222325);
constexpr std::uint64_t kHashPrime = UINT64_C(0x100000001b3);
constexpr std::uint64_t kValuePrime = UINT64_C(0x9e3779b97f4a7c15);
constexpr std::uint64_t kWaitMs = 120000;

struct run {
  mpmc::shm::channel *channel = nullptr;
  std::uint64_t total = 0;
  std::uint64_t chunk = 0;
  std::uint64_t chunk_count = 0;
  std::uint64_t stream_id = 0;
  std::uint16_t kind = kKindRecords;
  std::atomic<bool> failed{false};
  std::mutex error_mutex;
  std::string error;
};

void fail(run &state, std::string message) {
  std::lock_guard<std::mutex> lock(state.error_mutex);
  if (!state.failed.exchange(true)) {
    state.error = std::move(message);
  }
}

std::uint64_t monotonic_ms() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

void put_u32(std::uint8_t *p, std::uint32_t value) {
  p[0] = static_cast<std::uint8_t>(value);
  p[1] = static_cast<std::uint8_t>(value >> 8);
  p[2] = static_cast<std::uint8_t>(value >> 16);
  p[3] = static_cast<std::uint8_t>(value >> 24);
}

void put_u64(std::uint8_t *p, std::uint64_t value) {
  put_u32(p, static_cast<std::uint32_t>(value));
  put_u32(p + 4, static_cast<std::uint32_t>(value >> 32));
}

std::uint32_t get_u32(const std::uint8_t *p) {
  return static_cast<std::uint32_t>(p[0]) |
         (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) |
         (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t get_u64(const std::uint8_t *p) {
  return static_cast<std::uint64_t>(get_u32(p)) |
         (static_cast<std::uint64_t>(get_u32(p + 4)) << 32);
}

std::uint64_t hash_update(std::uint64_t hash, const std::uint8_t *data,
                          std::size_t len) {
  std::size_t i = 0;
  for (; i + 8 <= len; i += 8) {
    hash = (hash ^ get_u64(data + i)) * kHashPrime;
  }
  for (; i < len; ++i) {
    hash = (hash ^ data[i]) * kHashPrime;
  }
  return hash;
}

void write_header(std::uint8_t *p, const run &state, std::uint64_t offset,
                  std::uint64_t payload, std::uint32_t index, bool last,
                  std::uint64_t checksum) {
  std::memset(p, 0, kHeaderBytes);
  put_u64(p + 0, kMagic);
  put_u32(p + 8, kVersion);
  put_u32(p + 12, static_cast<std::uint32_t>(kHeaderBytes));
  put_u64(p + 16, state.stream_id);
  put_u64(p + 24, state.total);
  put_u64(p + 32, offset);
  put_u32(p + 40, static_cast<std::uint32_t>(payload));
  put_u32(p + 44, index);
  put_u32(p + 48, static_cast<std::uint32_t>(state.chunk_count));
  p[52] = static_cast<std::uint8_t>(state.kind);
  p[54] = static_cast<std::uint8_t>(last ? kFlagLast : 0);
  put_u64(p + 56, checksum);
}

bool read_header(const std::uint8_t *p, const run &state, std::uint64_t &offset,
                 std::uint64_t &payload, std::uint32_t &index, bool &last,
                 std::uint64_t &checksum) {
  if (get_u64(p + 0) != kMagic || get_u32(p + 8) != kVersion ||
      get_u32(p + 12) != kHeaderBytes || get_u64(p + 16) != state.stream_id ||
      get_u64(p + 24) != state.total ||
      get_u32(p + 48) != state.chunk_count || p[52] != state.kind || p[53] != 0 ||
      p[55] != 0 || (p[54] & ~kFlagLast) != 0) {
    return false;
  }
  offset = get_u64(p + 32);
  payload = get_u32(p + 40);
  index = get_u32(p + 44);
  last = (p[54] & kFlagLast) != 0;
  checksum = get_u64(p + 56);
  const std::uint64_t expected =
      state.total - offset < state.chunk ? state.total - offset : state.chunk;
  if (index >= state.chunk_count ||
      offset != static_cast<std::uint64_t>(index) * state.chunk ||
      offset >= state.total || payload != expected ||
      last != (index + 1 == state.chunk_count)) {
    return false;
  }
  return true;
}

std::uint64_t array_value(std::uint64_t stream_id, std::uint64_t index) {
  return stream_id ^ (index * kValuePrime);
}

void fill_payload(const run &state, std::uint8_t *data, std::uint64_t offset,
                  std::size_t len) {
  if (state.kind == kKindArray) {
    for (std::size_t i = 0; i + 8 <= len; i += 8) {
      put_u64(data + i, array_value(state.stream_id, (offset + i) / 8));
    }
  } else {
    for (std::size_t i = 0; i + 32 <= len; i += 32) {
      const std::uint64_t index = (offset + i) / 32;
      const std::uint64_t value = index * kValuePrime;
      put_u64(data + i + 0, index);
      put_u64(data + i + 8, value);
      put_u64(data + i + 16, state.stream_id);
      put_u64(data + i + 24, index ^ value);
    }
  }
}

bool check_payload(const run &state, const std::uint8_t *data,
                   std::uint64_t offset, std::size_t len) {
  if (state.kind == kKindArray) {
    for (std::size_t i = 0; i + 8 <= len; i += 8) {
      if (get_u64(data + i) != array_value(state.stream_id, (offset + i) / 8)) {
        return false;
      }
    }
  } else {
    for (std::size_t i = 0; i + 32 <= len; i += 32) {
      const std::uint64_t index = (offset + i) / 32;
      const std::uint64_t value = index * kValuePrime;
      if (get_u64(data + i + 0) != index ||
          get_u64(data + i + 8) != value ||
          get_u64(data + i + 16) != state.stream_id ||
          get_u64(data + i + 24) != (index ^ value)) {
        return false;
      }
    }
  }
  return true;
}

void consume(run &state) {
  try {
    std::uint64_t received = 0;
    std::uint64_t hash = kHashOffset;
    std::uint64_t deadline = monotonic_ms() + kWaitMs;
    while (received < state.chunk_count) {
      if (state.failed.load()) {
        return;
      }
      mpmc::shm::message message;
      const mpmc::shm::status status = state.channel->try_recv(message);
      if (status == mpmc::shm::status::empty) {
        if (monotonic_ms() > deadline) {
          fail(state, "consumer timed out");
          return;
        }
        std::this_thread::yield();
        continue;
      }
      if (status != mpmc::shm::status::ok) {
        fail(state, "receive failed");
        return;
      }
      bool valid = false;
      if (message.size() >= kHeaderBytes) {
        std::uint64_t offset = 0;
        std::uint64_t payload = 0;
        std::uint32_t index = 0;
        bool last = false;
        std::uint64_t checksum = 0;
        if (read_header(message.data(), state, offset, payload, index, last,
                        checksum) &&
            message.size() == kHeaderBytes + payload &&
            index == received) {
          hash = hash_update(hash, message.data() + kHeaderBytes, payload);
          valid = hash == checksum &&
                  check_payload(state, message.data() + kHeaderBytes, offset,
                                payload) &&
                  last == (index + 1 == state.chunk_count);
        }
      }
      if (!valid) {
        fail(state, "invalid chunk " + std::to_string(received));
        return;
      }
      ++received;
      deadline = monotonic_ms() + kWaitMs;
    }
  } catch (const std::exception &error) {
    fail(state, error.what());
  }
}

void produce(run &state) {
  std::uint64_t hash = kHashOffset;
  std::uint64_t deadline = monotonic_ms() + kWaitMs;
  for (std::uint64_t index = 0; index < state.chunk_count; ++index) {
    if (state.failed.load()) {
      throw std::runtime_error("consumer failed");
    }
    const std::uint64_t offset = index * state.chunk;
    const std::uint64_t payload =
        state.total - offset < state.chunk ? state.total - offset : state.chunk;
    for (;;) {
      if (state.failed.load()) {
        throw std::runtime_error("consumer failed");
      }
      std::uint64_t checksum = 0;
      const mpmc::shm::status status = state.channel->send_with(
          [&](std::uint8_t *buffer, std::uint64_t capacity) {
            if (capacity < kHeaderBytes + payload) {
              throw std::runtime_error("reserved slot is too small");
            }
            fill_payload(state, buffer + kHeaderBytes, offset, payload);
            checksum = hash_update(hash, buffer + kHeaderBytes, payload);
            write_header(buffer, state, offset, payload,
                         static_cast<std::uint32_t>(index),
                         index + 1 == state.chunk_count, checksum);
            return kHeaderBytes + payload;
          });
      if (status == mpmc::shm::status::no_buffer) {
        if (monotonic_ms() > deadline) {
          throw std::runtime_error("producer timed out");
        }
        std::this_thread::yield();
        continue;
      }
      if (status != mpmc::shm::status::ok) {
        throw std::runtime_error("send failed");
      }
      hash = checksum;
      deadline = monotonic_ms() + kWaitMs;
      break;
    }
  }
}

std::uint64_t parse_size(const char *text) {
  if (text == nullptr || text[0] < '0' || text[0] > '9') {
    throw std::runtime_error("invalid size");
  }
  char *end = nullptr;
  errno = 0;
  unsigned long long value = std::strtoull(text, &end, 10);
  if (errno != 0 || end == text || value == 0) {
    throw std::runtime_error("invalid size");
  }
  std::uint64_t multiplier = 1;
  if (*end == 'k' || *end == 'K' || *end == 'm' || *end == 'M' ||
      *end == 'g' || *end == 'G') {
    multiplier = *end == 'g' || *end == 'G'
                     ? UINT64_C(1) << 30
                     : (*end == 'm' || *end == 'M' ? UINT64_C(1) << 20
                                                   : UINT64_C(1) << 10);
    ++end;
  }
  if (*end == 'i' || *end == 'I') {
    ++end;
  }
  if (*end == 'b' || *end == 'B') {
    ++end;
  }
  if (*end != '\0' || value > UINT64_MAX / multiplier) {
    throw std::runtime_error("invalid size");
  }
  return value * multiplier;
}

void usage(std::FILE *out) {
  std::fprintf(out,
               "usage: 06_large_object [--bytes N] [--chunk N] [--slots N] "
               "[--kind array|records]\n"
               "  defaults: --bytes 64M --chunk 4M --slots 2 --kind records\n"
               "  suffixes: K, M, G (powers of 1024)\n");
}

} // namespace

int main(int argc, char **argv) {
  run state;
  state.total = UINT64_C(64) << 20;
  state.chunk = UINT64_C(4) << 20;
  std::uint64_t slots = 2;
  state.kind = kKindRecords;

  std::string channel_name;
  try {
    for (int i = 1; i < argc; ++i) {
      if (std::strcmp(argv[i], "--bytes") == 0 && i + 1 < argc) {
        state.total = parse_size(argv[++i]);
      } else if (std::strcmp(argv[i], "--chunk") == 0 && i + 1 < argc) {
        state.chunk = parse_size(argv[++i]);
      } else if (std::strcmp(argv[i], "--slots") == 0 && i + 1 < argc) {
        char *end = nullptr;
        if (argv[i + 1][0] < '0' || argv[i + 1][0] > '9') {
          throw std::runtime_error("invalid --slots");
        }
        slots = std::strtoull(argv[++i], &end, 10);
        if (end == argv[i] || *end != '\0') {
          throw std::runtime_error("invalid --slots");
        }
      } else if (std::strcmp(argv[i], "--kind") == 0 && i + 1 < argc) {
        const std::string kind = argv[++i];
        if (kind == "array") {
          state.kind = kKindArray;
        } else if (kind == "records") {
          state.kind = kKindRecords;
        } else {
          throw std::runtime_error("invalid --kind");
        }
      } else if (std::strcmp(argv[i], "--help") == 0) {
        usage(stdout);
        return 0;
      } else {
        usage(stderr);
        return 2;
      }
    }

    const std::uint64_t width = state.kind == kKindArray ? 8 : 32;
    if (state.total % width != 0 || state.chunk % width != 0 ||
        state.chunk < kHeaderBytes ||
        state.chunk > (UINT64_C(1) << 30) - kHeaderBytes || slots < 2 ||
        slots > (UINT64_C(1) << 24) || (slots & (slots - 1)) != 0) {
      throw std::runtime_error("invalid geometry or object width");
    }
    state.chunk_count = state.total / state.chunk +
                        (state.total % state.chunk != 0);
    if (state.chunk_count == 0 || state.chunk_count > UINT32_MAX) {
      throw std::runtime_error("object needs too many chunks");
    }
    const std::uint64_t slot_size = state.chunk + kHeaderBytes;
    if (slot_size > (UINT64_C(1) << 30) ||
        slots > (UINT64_C(64) << 30) / slot_size) {
      throw std::runtime_error("channel geometry exceeds the mapping limit");
    }

    const auto now = std::chrono::system_clock::now().time_since_epoch();
    state.stream_id =
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(::getpid()))
         << 32) ^
        static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
    char name[MPMC_SHM_NAME_MAX + 1];
    std::snprintf(name, sizeof(name), "mpmc-large-%ld-%" PRIx64,
                  static_cast<long>(::getpid()), state.stream_id);

    std::fprintf(stderr, "06_large_object: channel=%s\n", name);
    mpmc::shm::channel channel = mpmc::shm::channel::connect(
        name, {slots, slot_size, mpmc::shm::peers::same_uid});
    channel_name = name;
    state.channel = &channel;
    std::thread consumer([&] { consume(state); });
    try {
      produce(state);
    } catch (const std::exception &error) {
      fail(state, error.what());
      state.failed.store(true);
      consumer.join();
      std::string message;
      {
        std::lock_guard<std::mutex> lock(state.error_mutex);
        message = state.error.empty() ? error.what() : state.error;
      }
      throw std::runtime_error(message);
    }
    consumer.join();
    if (state.failed.load()) {
      std::lock_guard<std::mutex> lock(state.error_mutex);
      throw std::runtime_error(state.error.empty() ? "consumer failed"
                                                   : state.error);
    }

    std::printf("06_large_object: kind=%s bytes=%" PRIu64 " chunks=%" PRIu64
                " chunk=%" PRIu64 " slots=%" PRIu64 " stream=%" PRIx64 "\n",
                state.kind == kKindArray ? "array" : "records", state.total,
                state.chunk_count, state.chunk, slots, state.stream_id);
    const mpmc::shm::status removed = mpmc::shm::channel::remove(name);
    if (removed != mpmc::shm::status::ok &&
        removed != mpmc::shm::status::not_found) {
      std::fprintf(stderr, "warning: remove %s failed\n", name);
    }
    return 0;
  } catch (const std::exception &error) {
    if (!channel_name.empty()) {
      (void)mpmc::shm::channel::remove(channel_name);
    }
    std::fprintf(stderr, "06_large_object failed: %s\n", error.what());
    return 1;
  }
}
