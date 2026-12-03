/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * The contents of this file are subject to the Common Public Attribution
 * License Version 1.0 (the "License"); you may not use this file except in
 * compliance with the License. You may obtain a copy of the License at
 * https://opensource.org/license/cpal-1-0.
 * The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
 * Abdollahpour. See LICENSE and NOTICE.
 */
/*
 * 04_zero_copy: reserve, write, and receive a frame in place.
 *
 * Scenario: a small vision producer publishes monochrome frames over an
 * mpmc::shm::channel.  The hot path uses send_with to reserve a slot, writes
 * the header and pixels directly into shared memory, and publishes the used
 * length; the receiver reads the bytes in place and releases the slot with
 * the mpmc::shm::message destructor.  The example validates magic, geometry,
 * length, FNV-1a checksum, and every pixel.  It also shows a copy-out receive
 * and the ordinary copy-in try_send path for comparison.
 *
 * Build and run:
 *   bazel test //examples/cpp:04_zero_copy --test_output=errors
 */
#include "mpmc/shm.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

constexpr std::uint32_t kFrameMagic = 0x4D504D43U; // "MPMC"
constexpr std::uint16_t kFrameVersion = 1;
constexpr std::uint16_t kFrameKind = 7; // monochrome frame
constexpr std::uint64_t kSlots = 4;
constexpr std::uint64_t kSlotSize = 4096;
constexpr std::uint32_t kFnvOffset = 2166136261U;
constexpr std::uint32_t kFnvPrime = 16777619U;

struct frame_header {
  std::uint32_t magic;
  std::uint16_t version;
  std::uint16_t kind;
  std::uint32_t frame_id;
  std::uint32_t width;
  std::uint32_t height;
  std::uint32_t payload_bytes;
  std::uint64_t timestamp_ns;
  std::uint32_t checksum;
  std::uint32_t reserved;
};

static_assert(sizeof(frame_header) == 40,
              "the frame header is a fixed 40-byte wire format");
static_assert(kSlotSize >= sizeof(frame_header) + std::size_t{64} * 36,
              "the largest example frame must fit one slot");

// NOLINTBEGIN(bugprone-easily-swappable-parameters): example helper parameters are role-specific; call sites pass named values
std::uint32_t fnv1a(const std::uint8_t *data, std::size_t size,
                    std::uint32_t hash) {
  for (std::size_t i = 0; i < size; ++i) {
    hash ^= static_cast<std::uint32_t>(data[i]);
    hash *= kFnvPrime;
  }
  return hash;
}
// NOLINTEND(bugprone-easily-swappable-parameters)

std::uint8_t payload_byte(std::uint32_t frame_id, std::size_t offset) {
  const std::uint32_t mixed =
      static_cast<std::uint32_t>(offset) * 31U + frame_id * 17U;
  return static_cast<std::uint8_t>(mixed & 0xFFU);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): example helper parameters are role-specific; call sites pass named values
void fill_payload(std::uint8_t *payload, std::size_t size,
                  std::uint32_t frame_id) {
  for (std::size_t i = 0; i < size; ++i) {
    payload[i] = payload_byte(frame_id, i);
  }
}

std::uint32_t frame_checksum(const frame_header &header,
                             const std::uint8_t *payload) {
  frame_header canonical = header;
  canonical.checksum = 0;
  const std::uint32_t hash =
      fnv1a(reinterpret_cast<const std::uint8_t *>(&canonical),
            sizeof(canonical), kFnvOffset);
  return fnv1a(payload, header.payload_bytes, hash);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): example helper parameters are role-specific; call sites pass named values
frame_header make_header(std::uint32_t frame_id, std::uint32_t width,
                         std::uint32_t height) {
  frame_header header{};
  header.magic = kFrameMagic;
  header.version = kFrameVersion;
  header.kind = kFrameKind;
  header.frame_id = frame_id;
  header.width = width;
  header.height = height;
  header.payload_bytes = width * height;
  header.timestamp_ns = static_cast<std::uint64_t>(frame_id) * 1000000U;
  header.checksum = 0;
  header.reserved = 0;
  return header;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters): example helper parameters are role-specific; call sites pass named values
bool validate_contents(const frame_header &header, const std::uint8_t *payload,
                       std::uint64_t available, std::uint32_t frame_id,
                       std::uint32_t width, std::uint32_t height,
                       const char *label) {
  const std::uint64_t expected_bytes =
      static_cast<std::uint64_t>(width) * height;
  if (header.magic != kFrameMagic || header.version != kFrameVersion ||
      header.kind != kFrameKind) {
    (void)std::fprintf(stderr, "04_zero_copy: %s has a bad frame header\n",
                       label);
    return false;
  }
  if (header.frame_id != frame_id || header.width != width ||
      header.height != height) {
    (void)std::fprintf(
        stderr,
        "04_zero_copy: %s geometry mismatch (id=%u %ux%u, expected "
        "id=%u %ux%u)\n",
        label, static_cast<unsigned>(header.frame_id),
        static_cast<unsigned>(header.width),
        static_cast<unsigned>(header.height), static_cast<unsigned>(frame_id),
        static_cast<unsigned>(width), static_cast<unsigned>(height));
    return false;
  }
  if (header.payload_bytes != expected_bytes || available != expected_bytes) {
    (void)std::fprintf(
        stderr,
        "04_zero_copy: %s length mismatch (header=%u available=%llu, "
        "expected=%llu)\n",
        label, static_cast<unsigned>(header.payload_bytes),
        static_cast<unsigned long long>(available),
        static_cast<unsigned long long>(expected_bytes));
    return false;
  }
  const std::uint32_t expected_checksum = frame_checksum(header, payload);
  if (header.checksum != expected_checksum) {
    (void)std::fprintf(stderr,
                       "04_zero_copy: %s checksum mismatch (0x%08x, expected "
                       "0x%08x)\n",
                       label, static_cast<unsigned>(header.checksum),
                       static_cast<unsigned>(expected_checksum));
    return false;
  }
  for (std::size_t i = 0; i < expected_bytes; ++i) {
    if (payload[i] != payload_byte(frame_id, i)) {
      (void)std::fprintf(stderr,
                         "04_zero_copy: %s payload mismatch at byte %llu\n",
                         label, static_cast<unsigned long long>(i));
      return false;
    }
  }
  return true;
}
// NOLINTEND(bugprone-easily-swappable-parameters)

bool validate_message(const mpmc::shm::message &message, std::uint32_t frame_id,
                      std::uint32_t width, std::uint32_t height,
                      const char *label) {
  if (message.size() < sizeof(frame_header)) {
    (void)std::fprintf(
        stderr, "04_zero_copy: %s is %llu bytes, shorter than the header\n",
        label, static_cast<unsigned long long>(message.size()));
    return false;
  }
  frame_header header{};
  std::memcpy(&header, message.data(), sizeof(header));
  return validate_contents(header, message.data() + sizeof(header),
                           message.size() - sizeof(header), frame_id, width,
                           height, label);
}

// Zero-copy send: the callback writes the frame directly into the reserved
// slot and returns the number of bytes to publish.  Throwing would cancel
// the reservation, but the fitted frame below never needs to throw.
bool send_reserved(mpmc::shm::channel &channel, std::uint32_t frame_id,
                   std::uint32_t width, std::uint32_t height,
                   const char *label) {
  const std::size_t payload_bytes = static_cast<std::size_t>(width) * height;
  const mpmc::shm::status status = channel.send_with(
      [&](std::uint8_t *buffer, std::uint64_t capacity) -> std::uint64_t {
        const std::size_t total = sizeof(frame_header) + payload_bytes;
        if (total > capacity) {
          throw std::length_error("frame exceeds the slot capacity");
        }
        frame_header header = make_header(frame_id, width, height);
        std::memcpy(buffer, &header, sizeof(header));
        std::uint8_t *payload = buffer + sizeof(header);
        fill_payload(payload, payload_bytes, frame_id);
        header.checksum = frame_checksum(header, payload);
        std::memcpy(buffer, &header, sizeof(header));
        return static_cast<std::uint64_t>(total);
      });
  if (status != mpmc::shm::status::ok) {
    (void)std::fprintf(stderr, "04_zero_copy: %s send_with failed: %s\n", label,
                       mpmc::shm::strerror(status));
    return false;
  }
  return true;
}

// Copy-in send: build the frame in ordinary memory and let try_send copy it
// once into shared memory.  Useful when the frame already exists elsewhere.
bool send_copy(mpmc::shm::channel &channel, std::uint32_t frame_id,
               std::uint32_t width, std::uint32_t height, const char *label) {
  const std::size_t payload_bytes = static_cast<std::size_t>(width) * height;
  std::vector<std::uint8_t> frame(sizeof(frame_header) + payload_bytes);
  frame_header header = make_header(frame_id, width, height);
  std::memcpy(frame.data(), &header, sizeof(header));
  std::uint8_t *payload = frame.data() + sizeof(header);
  fill_payload(payload, payload_bytes, frame_id);
  header.checksum = frame_checksum(header, payload);
  std::memcpy(frame.data(), &header, sizeof(header));

  const mpmc::shm::status status = channel.try_send(frame.data(), frame.size());
  if (status != mpmc::shm::status::ok) {
    (void)std::fprintf(stderr, "04_zero_copy: %s try_send failed: %s\n", label,
                       mpmc::shm::strerror(status));
    return false;
  }
  return true;
}

bool receive(mpmc::shm::channel &channel, mpmc::shm::message &message,
             const char *label) {
  const mpmc::shm::status status = channel.try_recv(message);
  if (status != mpmc::shm::status::ok) {
    (void)std::fprintf(stderr, "04_zero_copy: %s receive failed: %s\n", label,
                       mpmc::shm::strerror(status));
    return false;
  }
  return true;
}

std::string make_name() {
  char buffer[MPMC_SHM_NAME_MAX];
  const auto stamp =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const int written = std::snprintf(
      buffer, sizeof(buffer), "ex04-zerocopy-%ld-%llx",
      static_cast<long>(getpid()), static_cast<unsigned long long>(stamp));
  if (written <= 0 || static_cast<std::size_t>(written) >= sizeof(buffer)) {
    throw std::runtime_error("generated channel name is too long");
  }
  return std::string(buffer, static_cast<std::size_t>(written));
}

struct name_guard {
  std::string name;

  ~name_guard() { (void)mpmc::shm::channel::remove(name); }
};

} // namespace

int main() try {
  std::string name;
  try {
    name = make_name();
  } catch (const std::exception &e) {
    (void)std::fprintf(stderr, "04_zero_copy: %s\n", e.what());
    return 1;
  }

  name_guard guard{name};
  const mpmc::shm::config config{kSlots, kSlotSize, mpmc::shm::peers::same_uid};

  try {
    {
      mpmc::shm::channel channel = mpmc::shm::channel::connect(name, config);

      // 1. Zero-copy publish, zero-copy receive: parse in place.
      if (!send_reserved(channel, 1, 32, 32, "frame 1")) {
        return 1;
      }
      {
        mpmc::shm::message message;
        if (!receive(channel, message, "frame 1") ||
            !validate_message(message, 1, 32, 32, "frame 1 (in place)")) {
          return 1;
        }
      } // The message destructor releases the slot here.

      // 2. Zero-copy publish, copy-out receive: copy the bytes into local
      // storage, then validate the copy while the slot is still pinned.
      if (!send_reserved(channel, 2, 64, 24, "frame 2")) {
        return 1;
      }
      {
        mpmc::shm::message message;
        if (!receive(channel, message, "frame 2")) {
          return 1;
        }
        if (message.size() < sizeof(frame_header)) {
          (void)std::fprintf(
              stderr, "04_zero_copy: frame 2 is shorter than the header\n");
          return 1;
        }
        frame_header header{};
        std::memcpy(&header, message.data(), sizeof(header));
        if (header.payload_bytes != 64U * 24U ||
            message.size() != sizeof(header) + header.payload_bytes) {
          (void)std::fprintf(stderr,
                             "04_zero_copy: frame 2 has an invalid length\n");
          return 1;
        }
        std::vector<std::uint8_t> copied(header.payload_bytes);
        std::memcpy(copied.data(), message.data() + sizeof(header),
                    copied.size());
        if (!validate_contents(header, copied.data(), copied.size(), 2, 64, 24,
                               "frame 2 (copy-out)")) {
          return 1;
        }
      }

      // 3. Ordinary copy-in publish, parsed in place on receive.
      if (!send_copy(channel, 3, 16, 16, "frame 3")) {
        return 1;
      }
      {
        mpmc::shm::message message;
        if (!receive(channel, message, "frame 3") ||
            !validate_message(message, 3, 16, 16, "frame 3 (copy-in send)")) {
          return 1;
        }
      }

      mpmc::shm::message none;
      const mpmc::shm::status status = channel.try_recv(none);
      if (status != mpmc::shm::status::empty) {
        (void)std::fprintf(stderr,
                           "04_zero_copy: channel should be empty, got %s\n",
                           mpmc::shm::strerror(status));
        return 1;
      }
    } // Channel closes here.

    const mpmc::shm::status removed = mpmc::shm::channel::remove(name);
    if (removed != mpmc::shm::status::ok &&
        removed != mpmc::shm::status::not_found) {
      (void)std::fprintf(stderr, "04_zero_copy: remove failed: %s\n",
                         mpmc::shm::strerror(removed));
      return 1;
    }
  } catch (const std::exception &e) {
    (void)std::fprintf(stderr, "04_zero_copy: %s\n", e.what());
    return 1;
  }

  std::puts("04_zero_copy: ok (reserve/publish, in-place and copy-out "
            "receive, copy-in send)");
  return 0;
} catch (const std::exception &e) {
  (void)std::fprintf(stderr, "04_zero_copy: uncaught exception: %s\n",
                     e.what());
  return 1;
} catch (...) {
  (void)std::fprintf(stderr, "04_zero_copy: uncaught unknown exception\n");
  return 1;
}
