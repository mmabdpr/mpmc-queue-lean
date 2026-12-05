/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Golden-wire and cross-language payload selftest.
 */

#ifndef LARGE_COMPARE_COMMON_SELFTEST_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define LARGE_COMPARE_COMMON_SELFTEST_H

#include "common/document.h"
#include "common/frame.h"
#include "common/payload.h"
#include "adapters/nats.h"
#include "adapters/redis.h"
#include "adapters/socket_io.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace large_compare::selftest_detail {

inline constexpr std::size_t kErrorMessageBytes = 160;
inline constexpr std::size_t kPayloadBufferBytes = 64;
inline constexpr std::size_t kDocumentSelftestBytes = 5000;
inline constexpr std::size_t kLabelBytes = 128;
inline constexpr std::size_t kRedisFrameBytes = 16;
inline constexpr std::size_t kRedisAckBytes = 8;
inline constexpr std::size_t kPongBytes = 6;
inline constexpr std::size_t kSocketLineBytes = 4096;
inline constexpr std::size_t kLongLineBytes = 200;
inline constexpr std::size_t kLineLimitBytes = 64;
inline constexpr std::size_t kShortLineLimitBytes = 16;
inline constexpr std::size_t kWordBytes = sizeof(std::uint64_t);
inline constexpr std::size_t kRedisSplitBytes = 64;
inline constexpr std::size_t kRedisSplitOffset = 17;
inline constexpr std::size_t kRedisFrameCapacity = 128;
inline constexpr std::uint64_t kCreditBoundaryChunks = 64;
inline constexpr std::uint64_t kMiBShift = 20U;
inline constexpr std::uint64_t kGiBShift = 30U;
inline constexpr std::uint64_t kTailPayloadBytes = 32;
inline constexpr std::uint64_t kTailChunkIndex = 16;
inline constexpr std::uint64_t kTailChunkCount = 17;
inline constexpr std::uint64_t kMaxTestChunkIndex = 1025;
inline constexpr std::uint8_t kPoisonByte = 0xa5;
inline constexpr std::uint64_t kHashSplitOffset = 13;
inline constexpr std::uint64_t kDocumentBoundaryIndex = 3972;
inline constexpr std::uint64_t kDocumentPrefixBytes = 32;
inline constexpr std::uint64_t kDocumentTailRemainder = 1027;
inline constexpr std::uint64_t kDocumentLargeRecordIndex = 1048583;
inline constexpr std::uint64_t kDocumentCopyOffset = 123;
inline constexpr std::uint64_t kRecordsTagOffset = 2 * sizeof(std::uint64_t);
inline constexpr std::uint64_t kPayloadMisalignedBytes = 60;
inline constexpr std::uint64_t kNatsMaxPayload = 1048576;
inline constexpr std::uint64_t kNatsMaxPending = 67108864;
inline constexpr std::uint64_t kNatsMaxControlLine = 4096;

inline auto expect(bool condition, const char *what,
                   std::string &error) -> bool {
  if (condition) {
    return true;
  }
  error = what;
  return false;
}

inline auto expect_equal(std::uint64_t actual, std::uint64_t expected,
                         const char *what, std::string &error) -> bool {
  if (actual == expected) {
    return true;
  }
  std::array<char, kErrorMessageBytes> buffer{};
  (void)std::snprintf(buffer.data(), buffer.size(),
                      "%s: got 0x%016llx, expected 0x%016llx", what,
                      static_cast<unsigned long long>(actual),
                      static_cast<unsigned long long>(expected));
  error = buffer.data();
  return false;
}

struct golden_case {
  const char *name;
  std::uint64_t stream_id;
  std::uint64_t record_index;
  std::uint64_t begin;
  std::uint64_t length;
  bool use_global_offset;
  std::uint64_t global_offset;
  std::uint64_t wire_hash;
  std::uint64_t byte_hash;
};

inline auto frame_selftest(std::string &error) -> bool {
  geometry geo;
  if (!expect(make_geometry((UINT64_C(64) << kMiBShift) + kTailPayloadBytes,
                            UINT64_C(4) << kMiBShift, kKindDocument, geo,
                            error),
              "geometry for 64 MiB + 32", error)) {
    return false;
  }
  if (!expect(geo.chunk_count == kTailChunkCount,
              "64 MiB + 32 / 4 MiB must be 17 chunks", error)) {
    return false;
  }

  frame_header last;
  last.stream_id = UINT64_C(0x0123456789abcdef);
  last.total_bytes = geo.total_bytes;
  last.offset = kTailChunkIndex * geo.chunk_bytes;
  last.payload_bytes = kTailPayloadBytes;
  last.chunk_index = kTailChunkIndex;
  last.chunk_count = kTailChunkCount;
  last.kind = kKindDocument;
  last.flags = kFlagLast;
  last.checksum = UINT64_C(0xdeadbeefcafebabe);

  std::array<std::uint8_t, kHeaderBytes> encoded{};
  encode_header(encoded, last);
  frame_header decoded;
  if (!expect(decode_header(encoded, decoded), "decode short tail", error) ||
      !expect(validate_header(decoded, geo, last.stream_id),
              "validate short tail", error)) {
    return false;
  }
  if (!expect_equal(decoded.offset, last.offset, "short tail offset", error) ||
      !expect_equal(decoded.checksum, last.checksum, "short tail checksum",
                    error)) {
    return false;
  }

  geometry big;
  if (!expect(make_geometry(UINT64_C(8) << kGiBShift, UINT64_C(4) << kMiBShift,
                            kKindDocument, big, error),
              "geometry for 8 GiB", error)) {
    return false;
  }
  frame_header above_four;
  above_four.stream_id = UINT64_C(0xfedcba9876543210);
  above_four.total_bytes = big.total_bytes;
  above_four.chunk_index = kMaxTestChunkIndex;
  above_four.chunk_count = static_cast<std::uint32_t>(big.chunk_count);
  above_four.offset =
      static_cast<std::uint64_t>(above_four.chunk_index) * big.chunk_bytes;
  above_four.payload_bytes = static_cast<std::uint32_t>(big.chunk_bytes);
  above_four.kind = kKindDocument;
  encode_header(encoded, above_four);
  if (!expect(decode_header(encoded, decoded), "decode >4 GiB offset", error) ||
      !expect(validate_header(decoded, big, above_four.stream_id),
              "validate >4 GiB offset", error) ||
      !expect_equal(decoded.offset, above_four.offset, ">4 GiB offset value",
                    error) ||
      !expect(decoded.offset > (UINT64_C(4) << kGiBShift),
              "offset is not above 4 GiB", error)) {
    return false;
  }

  const auto rejects = [&](std::span<const std::uint8_t> bytes,
                           const char *what) {
    frame_header candidate;
    const bool decoded_ok = decode_header(bytes, candidate);
    return expect(!decoded_ok ||
                      !validate_header(candidate, geo, last.stream_id),
                  what, error);
  };

  std::array<std::uint8_t, kHeaderBytes> tamper{};
  std::memcpy(tamper.data(), encoded.data(), tamper.size());
  encode_header(tamper, last);
  tamper[0] ^= 0x01U;
  if (!rejects(tamper, "tampered magic accepted")) {
    return false;
  }
  encode_header(tamper, last);
  tamper[kFrameVersionOffset] ^= 0x01U;
  if (!rejects(tamper, "tampered version accepted")) {
    return false;
  }
  encode_header(tamper, last);
  tamper[kFrameHeaderBytesOffset] = kHeaderBytes - 1;
  if (!rejects(tamper, "tampered header size accepted")) {
    return false;
  }
  encode_header(tamper, last);
  tamper[kFrameTotalBytesOffset] ^= 0x01U;
  if (!rejects(tamper, "tampered total accepted")) {
    return false;
  }
  encode_header(tamper, last);
  tamper[kFrameOffsetOffset] ^= 0x01U;
  if (!rejects(tamper, "tampered offset accepted")) {
    return false;
  }
  encode_header(tamper, last);
  tamper[kFramePayloadBytesOffset] ^= 0x01U;
  if (!rejects(tamper, "tampered payload length accepted")) {
    return false;
  }
  encode_header(tamper, last);
  tamper[kFrameChunkIndexOffset] ^= 0x01U;
  if (!rejects(tamper, "tampered index accepted")) {
    return false;
  }
  encode_header(tamper, last);
  tamper[kFrameChunkCountOffset] ^= 0x01U;
  if (!rejects(tamper, "tampered count accepted")) {
    return false;
  }
  encode_header(tamper, last);
  tamper[kFrameKindOffset] = kKindArray;
  if (!rejects(tamper, "tampered kind accepted")) {
    return false;
  }
  encode_header(tamper, last);
  tamper[kFrameFlagsOffset] = 0;
  if (!rejects(tamper, "missing final flag accepted")) {
    return false;
  }
  encode_header(tamper, last);
  tamper[kFrameFlagsOffset - 1] = 1;
  if (!rejects(tamper, "reserved byte accepted")) {
    return false;
  }

  if (!expect_equal(credit_window(kTailChunkIndex), 4, "window for 16 chunks",
                    error) ||
      !expect_equal(credit_window(kCreditBoundaryChunks), kMaxCreditWindow,
                    "window for 64 chunks", error) ||
      !expect_equal(credit_window(3), 2, "window for 3 chunks", error)) {
    return false;
  }
  return true;
}

inline auto document_selftest(std::string &error) -> bool {
  const std::array<golden_case, 11> cases = {{
      {"document record 0", UINT64_C(0x0123456789abcdef), 0, 0, kDocumentBytes,
       false, 0, UINT64_C(0x9a39af7f92a81e54), UINT64_C(0x41faa8b118934aed)},
      {"document record 1", UINT64_C(0x0123456789abcdef), 1, 0, kDocumentBytes,
       false, 0, UINT64_C(0x9d98a4ea55577dfa), UINT64_C(0x5a8973b3c96410bd)},
      {"document record 2", UINT64_C(0x0123456789abcdef), 2, 0, kDocumentBytes,
       false, 0, UINT64_C(0xd90acf88f908237e), UINT64_C(0x46d510c3db9dd5f4)},
      {"document record 2^32+3", UINT64_C(0x0123456789abcdef),
       (UINT64_C(1) << 32U) + 3, 0, kDocumentBytes, false, 0,
       UINT64_C(0xa91721e54031d2ed), UINT64_C(0xf08d327666355f81)},
      {"document record max", UINT64_C(0xfedcba9876543210), UINT64_MAX, 0,
       kDocumentBytes, false, 0, UINT64_C(0xda7340c5aadba83e),
       UINT64_C(0xc66565a442d3e0b9)},
      {"document max fields", UINT64_C(0x0123456789abcdef), 709274, 0,
       kDocumentBytes, false, 0, UINT64_C(0x3be445ba19afb131),
       UINT64_C(0xe25c346dbe725914)},
      {"document stream wrap", UINT64_C(0xfffffffffffffffd), 0, 0,
       kDocumentBytes, false, 0, UINT64_C(0x75d2e9b08f46a51a),
       UINT64_C(0x5a9c44e24e0b2c10)},
      {"document slice mid", UINT64_C(0x0123456789abcdef), 1, 1000, 1000, false,
       0, UINT64_C(0x203f89aae0dee51e), UINT64_C(0x83db7b5e7b26f431)},
      {"document slice tail 32", UINT64_C(0x0123456789abcdef), 2, 0, 32, false,
       0, UINT64_C(0xe2ef18116a836109), UINT64_C(0x75cb3371f008a3d1)},
      {"document slice tail 13", UINT64_C(0xfedcba9876543210), 3, 0, 13, false,
       0, UINT64_C(0x101a3a9effe96151), UINT64_C(0x2ace7cb85d11a1cd)},
      {"document slice above 4 GiB", UINT64_C(0x0123456789abcdef), 0, 0,
       kDocumentSelftestBytes, true, UINT64_C(4294996091),
       UINT64_C(0xe98c1482609d6797), UINT64_C(0x43acc846913f5802)},
  }};

  std::array<std::uint8_t, kDocumentBytes> record{};
  std::array<std::uint8_t, kDocumentSelftestBytes> slice{};
  std::uint64_t aggregate_wire = kHashOffset;
  std::uint64_t aggregate_byte = UINT64_C(0x84222325cbf29ce4);
  for (const golden_case &test : cases) {
    if (!expect(test.length <= kDocumentBytes || test.use_global_offset,
                "golden case is too long", error)) {
      return false;
    }
    /* Poison the destination so an unwritten byte cannot pass by matching
     * a zero-initialized buffer. */
    std::memset(record.data(), kPoisonByte, record.size());
    std::memset(slice.data(), kPoisonByte, slice.size());
    std::span<const std::uint8_t> data;
    if (test.use_global_offset) {
      document_fill_range({test.stream_id, test.global_offset, test.length},
                          slice);
      data = slice;
    } else {
      document_fill(test.stream_id, test.record_index, record);
      data = std::span<const std::uint8_t>(record).subspan(test.begin,
                                                           test.length);
    }
    const std::uint64_t wire = hash_whole(data);
    const std::uint64_t byte = hash_byte(UINT64_C(0x84222325cbf29ce4), data);
    if (!expect_equal(wire, test.wire_hash, test.name, error)) {
      return false;
    }
    std::array<char, kLabelBytes> label{};
    (void)std::snprintf(label.data(), label.size(), "%s (byte hash)",
                        test.name);
    if (!expect_equal(byte, test.byte_hash, label.data(), error)) {
      return false;
    }
    aggregate_wire = hash_update(aggregate_wire, data);
    aggregate_byte = hash_byte(aggregate_byte, data);
  }
  if (!expect_equal(aggregate_wire, UINT64_C(0x34f3b4e52e57f20b),
                    "document golden wire aggregate", error) ||
      !expect_equal(aggregate_byte, UINT64_C(0x238fb2d77ea8c547),
                    "document golden byte aggregate", error)) {
    return false;
  }

  /* The wire hash groups words per frame and carries the seed. This vector is
   * independent of the producer/consumer implementation. */
  document_fill(UINT64_C(0x0123456789abcdef), 0, record);
  std::uint64_t chunked = hash_update(
      kHashOffset,
      std::span<const std::uint8_t>(record).subspan(0, kHashSplitOffset));
  chunked = hash_update(
      chunked, std::span<const std::uint8_t>(record).subspan(kHashSplitOffset));
  if (!expect_equal(chunked, UINT64_C(0x327cc9a6152af18d), "chunked wire hash",
                    error)) {
    return false;
  }

  /* The range validator must reject a byte on either side of a document
   * boundary in the high-offset slice. */
  std::array<std::uint8_t, kDocumentSelftestBytes> document_a{};
  document_fill_range({UINT64_C(0x0123456789abcdef), UINT64_C(4294996091),
                       kDocumentSelftestBytes},
                      document_a);
  if (!expect(
          document_check_range({UINT64_C(0x0123456789abcdef),
                                UINT64_C(4294996091), kDocumentSelftestBytes},
                               document_a),
          "high-offset document check", error)) {
    return false;
  }
  document_a[kDocumentBoundaryIndex] ^= 1U;
  if (!expect(
          !document_check_range({UINT64_C(0x0123456789abcdef),
                                 UINT64_C(4294996091), kDocumentSelftestBytes},
                                document_a),
          "corruption before boundary accepted", error)) {
    return false;
  }
  document_a[kDocumentBoundaryIndex] ^= 1U;
  document_a[kDocumentBoundaryIndex + 1] ^= 1U;
  if (!expect(
          !document_check_range({UINT64_C(0x0123456789abcdef),
                                 UINT64_C(4294996091), kDocumentSelftestBytes},
                                document_a),
          "corruption after boundary accepted", error)) {
    return false;
  }

  document_fill(UINT64_C(0x0123456789abcdef), 0, record);
  const std::array<std::uint8_t, kDocumentPrefixBytes> prefix = {
      0x4d, 0x50, 0x4d, 0x43, 0x44, 0x4f, 0x43, 0x31, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0xef, 0xcd, 0xab, 0x89, 0x67, 0x45,
      0x23, 0x01, 0x00, 0x10, 0x00, 0x00, 0x1f, 0x00, 0x00, 0x00};
  if (!expect(std::memcmp(record.data(), prefix.data(), prefix.size()) == 0,
              "document prefix mismatch", error)) {
    return false;
  }

  /* The range helper must agree with a full-record slice at every boundary. */
  std::array<std::uint8_t, kDocumentSelftestBytes> document_b{};
  document_fill_range({UINT64_C(0x0123456789abcdef), UINT64_C(4294996091),
                       kDocumentSelftestBytes},
                      document_a);
  document_fill(UINT64_C(0x0123456789abcdef), kDocumentLargeRecordIndex,
                record);
  std::memcpy(
      document_b.data(),
      std::span<const std::uint8_t>(record).subspan(kDocumentCopyOffset).data(),
      kDocumentBoundaryIndex + 1);
  document_fill(UINT64_C(0x0123456789abcdef), kDocumentLargeRecordIndex + 1,
                record);
  std::memcpy(std::span<std::uint8_t>(document_b)
                  .subspan(kDocumentBoundaryIndex + 1)
                  .data(),
              record.data(), kDocumentTailRemainder);
  return expect(std::memcmp(document_a.data(), document_b.data(),
                            kDocumentSelftestBytes) == 0,
                "document boundary mismatch", error);
}

inline auto payload_selftest(std::string &error) -> bool {
  std::array<std::uint8_t, kPayloadBufferBytes> array{};
  const std::span<std::uint8_t> array_bytes(array);
  if (!expect(fill_payload(kKindArray, {UINT64_C(0x0123456789abcdef), 0},
                           array_bytes),
              "array fill", error)) {
    return false;
  }
  if (!expect_equal(get_u64(array_bytes), UINT64_C(0x0123456789abcdef),
                    "array first value", error) ||
      !expect(check_payload(kKindArray, {UINT64_C(0x0123456789abcdef), 0},
                            array_bytes),
              "array check", error) ||
      !expect(!check_payload(kKindArray, {UINT64_C(0x0123456789abcdef), 0},
                             array_bytes.first(kPayloadMisalignedBytes)),
              "array misaligned check accepted", error) ||
      !expect(!fill_payload(kKindArray, {UINT64_C(0x0123456789abcdef), 0},
                            array_bytes.first(kPayloadMisalignedBytes)),
              "array misaligned fill accepted", error)) {
    return false;
  }
  array[0] ^= 1U;
  if (!expect(!check_payload(kKindArray, {UINT64_C(0x0123456789abcdef), 0},
                             array_bytes),
              "array corruption accepted", error)) {
    return false;
  }
  /* Exercise nonzero base offsets and every 8-byte tail remainder. */
  for (const std::uint64_t offset : {UINT64_C(8), UINT64_C(16), UINT64_C(24)}) {
    for (const std::uint64_t length :
         {UINT64_C(32), UINT64_C(40), UINT64_C(48), UINT64_C(56)}) {
      std::array<std::uint8_t, kPayloadBufferBytes> tail{};
      const std::span<std::uint8_t> tail_bytes =
          std::span<std::uint8_t>(tail).first(length);
      if (!expect(fill_payload(kKindArray,
                               {UINT64_C(0x0123456789abcdef), offset},
                               tail_bytes),
                  "array offset fill", error) ||
          !expect(check_payload(kKindArray,
                                {UINT64_C(0x0123456789abcdef), offset},
                                tail_bytes),
                  "array offset check", error)) {
        return false;
      }
      for (const std::uint64_t position :
           {UINT64_C(0), (length / 2) & ~UINT64_C(7), length - 8}) {
        tail.at(position) ^= 1U;
        if (!expect(!check_payload(kKindArray,
                                   {UINT64_C(0x0123456789abcdef), offset},
                                   tail_bytes),
                    "array offset corruption accepted", error)) {
          return false;
        }
        tail.at(position) ^= 1U;
      }
    }
  }

  std::array<std::uint8_t, kPayloadBufferBytes> records{};
  const std::span<std::uint8_t> record_bytes(records);
  if (!expect(fill_payload(kKindRecords, {UINT64_C(0x0123456789abcdef), 0},
                           record_bytes),
              "records fill", error) ||
      !expect(check_payload(kKindRecords, {UINT64_C(0x0123456789abcdef), 0},
                            record_bytes),
              "records check", error)) {
    return false;
  }
  if (!expect_equal(get_u64(record_bytes), 0, "records key", error) ||
      !expect_equal(get_u64(record_bytes.subspan(kRecordsTagOffset)),
                    UINT64_C(0x0123456789abcdef), "records tag", error)) {
    return false;
  }
  if (!expect(!check_payload(kKindRecords, {UINT64_C(0x0123456789abcdef), 0},
                             record_bytes.first(kPayloadMisalignedBytes)),
              "records misaligned check accepted", error)) {
    return false;
  }
  return true;
}

struct test_socket_pair {
  std::array<int, 2> fds = {-1, -1};

  test_socket_pair() = default;
  test_socket_pair(const test_socket_pair &) = delete;
  auto operator=(const test_socket_pair &) -> test_socket_pair & = delete;
  test_socket_pair(test_socket_pair &&) = delete;
  auto operator=(test_socket_pair &&) -> test_socket_pair & = delete;

  ~test_socket_pair() { close_all(); }

  void close_all() {
    for (int &descriptor : fds) {
      if (descriptor >= 0) {
        ::close(descriptor);
        descriptor = -1;
      }
    }
  }

  auto release(int index) -> int {
    const int descriptor = fds.at(static_cast<std::size_t>(index));
    fds.at(static_cast<std::size_t>(index)) = -1;
    return descriptor;
  }

  auto open(std::string &error) -> bool {
    close_all();
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) != 0) {
      error = "socketpair failed";
      return false;
    }
    if (!set_nonblocking(fds[0]) || !set_nonblocking(fds[1])) {
      error = "could not set a socketpair end nonblocking";
      close_all();
      return false;
    }
    return true;
  }
};

inline auto write_text(int descriptor, const std::string &text,
                       std::string &error) -> bool {
  return write_all(
      {descriptor, text.data(), text.size(), now_ns() + UINT64_C(2000000000)},
      error);
}

inline auto socket_available_selftest(std::string &error) -> bool {
  {
    test_socket_pair pair;
    if (!pair.open(error)) {
      return false;
    }
    socket_reader reader(pair.fds[0]);
    if (!write_text(pair.fds[1], "MSG ac", error)) {
      return false;
    }
    std::string line;
    if (!expect(reader.read_line_available(line, kLineLimitBytes, error) == 0,
                "partial line was not deferred", error) ||
        !expect(reader.buffered(), "partial line was not retained", error)) {
      return false;
    }
    if (!write_text(pair.fds[1], "k 1 8\r\n", error)) {
      return false;
    }
    if (!expect(reader.read_line_available(line, kLineLimitBytes, error) == 1 &&
                    line == "MSG ack 1 8",
                "split line mismatch", error)) {
      return false;
    }
    if (!write_text(pair.fds[1], "PING\r\nPONG\r\n", error)) {
      return false;
    }
    if (!expect(reader.read_line_available(line, kLineLimitBytes, error) == 1 &&
                    line == "PING",
                "first queued line mismatch", error) ||
        !expect(reader.read_line_available(line, kLineLimitBytes, error) == 1 &&
                    line == "PONG",
                "second queued line mismatch", error) ||
        !expect(reader.read_line_available(line, kLineLimitBytes, error) == 0,
                "empty available read did not return 0", error)) {
      return false;
    }
  }
  {
    test_socket_pair pair;
    if (!pair.open(error)) {
      return false;
    }
    socket_reader reader(pair.fds[0]);
    if (!write_text(pair.fds[1], std::string(kLongLineBytes, 'x'), error)) {
      return false;
    }
    std::string line;
    if (!expect(reader.read_line_available(line, kShortLineLimitBytes, error) ==
                        -1 &&
                    error == "socket line is too long",
                "oversized available line was accepted", error)) {
      return false;
    }
  }
  {
    test_socket_pair pair;
    if (!pair.open(error)) {
      return false;
    }
    socket_reader reader(pair.fds[0]);
    const std::uint64_t started = now_ns();
    std::string line;
    const int result = reader.read_line_available(line, kLineLimitBytes, error);
    const std::uint64_t elapsed = now_ns() - started;
    if (!expect(result == 0,
                "available read on an empty socket did not return 0", error) ||
        !expect(elapsed < UINT64_C(500000000),
                "available read blocked on an empty socket", error)) {
      return false;
    }
  }
  return true;
}

inline auto socket_available_body_selftest(std::string &error) -> bool {
  test_socket_pair pair;
  if (!pair.open(error)) {
    return false;
  }
  socket_reader reader(pair.fds[0]);
  if (!write_text(pair.fds[1], "1234", error)) {
    return false;
  }
  std::array<std::uint8_t, kWordBytes> body{};
  std::size_t done = 0;
  if (!expect(reader.read_exact_available(body.data(), body.size(), done,
                                          error) == 0,
              "partial available body completed early", error) ||
      !expect(done == 4, "partial available body count mismatch", error)) {
    return false;
  }
  if (!write_text(pair.fds[1], "5678", error)) {
    return false;
  }
  if (!expect(reader.read_exact_available(body.data(), body.size(), done,
                                          error) == 1,
              "split available body did not complete", error) ||
      !expect(done == body.size(), "split available body count mismatch",
              error) ||
      !expect(std::memcmp(body.data(), "12345678", body.size()) == 0,
              "split available body mismatch", error)) {
    return false;
  }
  return true;
}

inline auto socket_timeout_selftest(std::string &error) -> bool {
  test_socket_pair pair;
  if (!pair.open(error)) {
    return false;
  }
  socket_reader reader(pair.fds[0]);
  const std::uint64_t started = now_ns();
  std::string line;
  const int line_result =
      reader.read_line(line, {64, now_ns() + UINT64_C(20000000)}, error);
  std::uint8_t byte = 0;
  const int exact_result =
      reader.read_exact(&byte, 1, now_ns() + UINT64_C(20000000), error);
  const std::uint64_t elapsed = now_ns() - started;
  return expect(line_result == 0 && exact_result == 0,
                "blocking readers did not report a deadline", error) &&
         expect(elapsed < UINT64_C(1000000000),
                "blocking readers overshot a short deadline", error);
}

inline auto nats_ack_selftest(std::string &error) -> bool {
  {
    test_socket_pair pair;
    if (!pair.open(error)) {
      return false;
    }
    fd_guard reader_fd(pair.release(0));
    socket_reader reader(reader_fd.get());
    nats_detail::ack_state state;
    std::uint64_t bytes = 0;
    std::string local;
    const std::uint64_t started = now_ns();
    const int empty =
        nats_detail::poll_ack(reader_fd, reader, "ack", "1", state, bytes,
                              now_ns() + UINT64_C(2000000000), local);
    if (!expect(empty == 0, "empty NATS ack poll did not return 0", error) ||
        !expect(now_ns() - started < UINT64_C(500000000),
                "empty NATS ack poll blocked", error)) {
      return false;
    }
    if (!write_text(pair.fds[1], "MSG ack 1 ", error) ||
        !expect(nats_detail::poll_ack(reader_fd, reader, "ack", "1", state,
                                      bytes, now_ns() + UINT64_C(2000000000),
                                      local) == 0,
                "partial NATS ack line completed early", error) ||
        !write_text(pair.fds[1], "8\r\nAB", error) ||
        !expect(nats_detail::poll_ack(reader_fd, reader, "ack", "1", state,
                                      bytes, now_ns() + UINT64_C(2000000000),
                                      local) == 0,
                "partial NATS ack body completed early", error) ||
        !write_text(pair.fds[1], "CDEFGH\r\n", error)) {
      return false;
    }
    const int complete =
        nats_detail::poll_ack(reader_fd, reader, "ack", "1", state, bytes,
                              now_ns() + UINT64_C(2000000000), local);
    const std::uint64_t expected = get_u64(std::span<const std::uint8_t>(
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): test wire bytes are an object representation
        reinterpret_cast<const std::uint8_t *>("ABCDEFGH"), kWordBytes));
    if (!expect(complete == 1, "split NATS ack did not complete", error) ||
        !expect(bytes == expected, "split NATS ack value mismatch", error)) {
      return false;
    }
  }
  {
    test_socket_pair pair;
    if (!pair.open(error)) {
      return false;
    }
    fd_guard reader_fd(pair.release(0));
    socket_reader reader(reader_fd.get());
    socket_reader peer(pair.fds[1]);
    nats_detail::ack_state state;
    std::uint64_t bytes = 0;
    std::string local;
    if (!write_text(pair.fds[1], "PING\r\n", error) ||
        !expect(nats_detail::poll_ack(reader_fd, reader, "ack", "1", state,
                                      bytes, now_ns() + UINT64_C(2000000000),
                                      local) == 0,
                "NATS PING was misparsed as an ack", error)) {
      return false;
    }
    std::array<std::uint8_t, kPongBytes> pong{};
    if (!expect(peer.read_exact(pong.data(), pong.size(),
                                now_ns() + UINT64_C(2000000000), local) == 1,
                "NATS PONG was not written", error) ||
        !expect(std::memcmp(pong.data(), "PONG\r\n", pong.size()) == 0,
                "NATS PONG mismatch", error)) {
      return false;
    }
    if (!write_text(pair.fds[1], "MSG ack 1 8\r\nABCDEFGH\r\n", error) ||
        !expect(nats_detail::poll_ack(reader_fd, reader, "ack", "1", state,
                                      bytes, now_ns() + UINT64_C(2000000000),
                                      local) == 1,
                "NATS ack after PING was not parsed", error)) {
      return false;
    }
  }
  {
    test_socket_pair pair;
    if (!pair.open(error)) {
      return false;
    }
    fd_guard reader_fd(pair.release(0));
    socket_reader reader(reader_fd.get());
    nats_detail::ack_state state;
    std::uint64_t bytes = 0;
    std::string local;
    if (!write_text(pair.fds[1], "MSG ack 1 7\r\n1234567\r\n", error) ||
        !expect(nats_detail::poll_ack(reader_fd, reader, "ack", "1", state,
                                      bytes, now_ns() + UINT64_C(2000000000),
                                      local) == -1,
                "wrong-size NATS ack was accepted", error)) {
      return false;
    }
  }
  {
    test_socket_pair pair;
    if (!pair.open(error)) {
      return false;
    }
    fd_guard reader_fd(pair.release(0));
    socket_reader reader(reader_fd.get());
    nats_detail::ack_state state;
    std::uint64_t bytes = 0;
    std::string local;
    if (!write_text(pair.fds[1], "-ERR 'Slow Consumer'\r\n", error) ||
        !expect(nats_detail::poll_ack(reader_fd, reader, "ack", "1", state,
                                      bytes, now_ns() + UINT64_C(2000000000),
                                      local) == -1,
                "NATS -ERR was not fatal", error) ||
        !expect(local.find("Slow Consumer") != std::string::npos,
                "NATS -ERR text was lost", error)) {
      return false;
    }
  }
  return true;
}

inline auto nats_info_selftest(std::string &error) -> bool {
  const std::string line =
      "INFO {\"server_id\":\"abc\",\"server_name\":\"n1\","
      "\"version\":\"2.15.3\",\"proto\":1,\"max_payload\":1048576,"
      "\"max_pending\":67108864,\"max_control_line\":4096,"
      "\"auth_required\":false,\"tls_required\":false}";
  nats_detail::info_fields fields;
  std::string local;
  if (!expect(nats_detail::parse_info_line(line, fields, local),
              "valid NATS INFO was rejected", error) ||
      !expect(fields.has_max_payload && fields.max_payload == kNatsMaxPayload,
              "NATS max_payload was not parsed", error) ||
      !expect(fields.has_max_pending && fields.max_pending == kNatsMaxPending,
              "NATS max_pending was not parsed", error) ||
      !expect(fields.has_max_control_line &&
                  fields.max_control_line == kNatsMaxControlLine,
              "NATS max_control_line was not parsed", error) ||
      !expect(fields.has_version && fields.version == "2.15.3",
              "NATS version was not parsed", error) ||
      !expect(fields.has_auth_required && !fields.auth_required,
              "NATS auth_required was not parsed", error)) {
    return false;
  }
  nats_detail::info_fields partial;
  if (!expect(nats_detail::parse_info_line(R"(INFO {"version":"2.15.3"})",
                                           partial, local),
              "partial NATS INFO was rejected", error) ||
      !expect(!partial.has_max_payload,
              "partial NATS INFO invented a payload limit", error)) {
    return false;
  }
  nats_detail::info_fields malformed;
  if (!expect(!nats_detail::parse_info_line(R"(INFO {"max_payload":"big"})",
                                            malformed, local),
              "string max_payload was accepted", error)) {
    return false;
  }
  nats_detail::info_fields quoted;
  return expect(nats_detail::parse_info_line(
                    R"(INFO {"note":"\"max_payload\":1"})", quoted, local),
                "INFO with a quoted key was rejected", error) &&
         expect(!quoted.has_max_payload,
                "a quoted key was mistaken for max_payload", error);
}

inline auto redis_split_reply_selftest(std::string &error) -> bool {
  test_socket_pair pair;
  if (!pair.open(error)) {
    return false;
  }
  socket_reader reader(pair.fds[0]);
  std::string body;
  for (std::size_t index = 0; index < kRedisSplitBytes; ++index) {
    body.push_back(static_cast<char>(index));
  }
  const std::string header = "*2\r\n$3\r\nkey\r\n$64\r\n";
  if (!write_text(pair.fds[1], header + body.substr(0, kRedisSplitOffset),
                  error) ||
      !write_text(pair.fds[1], body.substr(kRedisSplitOffset) + "\r\n",
                  error)) {
    return false;
  }
  std::array<std::uint8_t, kRedisFrameCapacity> frame{};
  std::int64_t length = 0;
  std::string local;
  const int result = redis_detail::read_brpop_reply(
      reader, frame.data(), frame.size(), now_ns() + UINT64_C(2000000000),
      length, local);
  return expect(result == 1, "split Redis BRPOP reply did not parse", error) &&
         expect(length == kRedisSplitBytes, "Redis BRPOP length mismatch",
                error) &&
         expect(std::memcmp(frame.data(), body.data(), body.size()) == 0,
                "Redis BRPOP body mismatch", error);
}

inline auto redis_nil_reply_selftest(std::string &error) -> bool {
  test_socket_pair pair;
  if (!pair.open(error)) {
    return false;
  }
  socket_reader reader(pair.fds[0]);
  if (!write_text(pair.fds[1], "*-1\r\n", error)) {
    return false;
  }
  std::array<std::uint8_t, kRedisFrameBytes> frame{};
  std::int64_t length = 0;
  std::string local;
  return expect(redis_detail::read_brpop_reply(
                    reader, frame.data(), frame.size(),
                    now_ns() + UINT64_C(2000000000), length, local) == 0,
                "Redis nil BRPOP reply was not reported as empty", error);
}

inline auto redis_partial_reply_selftest(std::string &error) -> bool {
  test_socket_pair pair;
  if (!pair.open(error)) {
    return false;
  }
  socket_reader reader(pair.fds[0]);
  if (!write_text(pair.fds[1], "*2\r\n", error)) {
    return false;
  }
  std::array<std::uint8_t, kRedisFrameBytes> frame{};
  std::int64_t length = 0;
  std::string local;
  const int timed_out = redis_detail::read_brpop_reply(
      reader, frame.data(), frame.size(), now_ns() + UINT64_C(20000000), length,
      local);
  return expect(timed_out == -2,
                "partial Redis reply was not distinguished from nil", error);
}

inline auto redis_ack_reply_selftest(std::string &error) -> bool {
  test_socket_pair pair;
  if (!pair.open(error)) {
    return false;
  }
  socket_reader reader(pair.fds[0]);
  std::array<std::uint8_t, kWordBytes> payload{};
  put_u64(payload, UINT64_C(0x1122334455667788));
  if (!write_text(pair.fds[1], "$8\r\n", error) ||
      !write_text(
          pair.fds[1],
          // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): test wire bytes are an object representation
          std::string(reinterpret_cast<char *>(payload.data()), kWordBytes) +
              "\r\n",
          error)) {
    return false;
  }
  std::array<std::uint8_t, kWordBytes> out{};
  std::string local;
  return expect(redis_detail::read_ack_reply(reader, out.data(),
                                             now_ns() + UINT64_C(2000000000),
                                             local) == 1,
                "Redis ack reply did not parse", error) &&
         expect(get_u64(out) == UINT64_C(0x1122334455667788),
                "Redis ack value mismatch", error);
}

inline auto redis_nil_ack_selftest(std::string &error) -> bool {
  test_socket_pair pair;
  if (!pair.open(error)) {
    return false;
  }
  socket_reader reader(pair.fds[0]);
  if (!write_text(pair.fds[1], "$-1\r\n", error)) {
    return false;
  }
  std::array<std::uint8_t, kWordBytes> out{};
  std::string local;
  return expect(redis_detail::read_ack_reply(reader, out.data(),
                                             now_ns() + UINT64_C(2000000000),
                                             local) == 0,
                "Redis nil ack reply was not reported as empty", error);
}

inline auto redis_error_reply_selftest(std::string &error) -> bool {
  test_socket_pair pair;
  if (!pair.open(error)) {
    return false;
  }
  socket_reader reader(pair.fds[0]);
  if (!write_text(pair.fds[1], "-ERR boom\r\n", error)) {
    return false;
  }
  std::array<std::uint8_t, kWordBytes> out{};
  std::string local;
  return expect(redis_detail::read_ack_reply(reader, out.data(),
                                             now_ns() + UINT64_C(2000000000),
                                             local) == -1,
                "Redis error reply was accepted", error) &&
         expect(local.find("ERR boom") != std::string::npos,
                "Redis error text was lost", error);
}

inline auto redis_malformed_reply_selftest(std::string &error) -> bool {
  test_socket_pair pair;
  if (!pair.open(error)) {
    return false;
  }
  socket_reader reader(pair.fds[0]);
  if (!write_text(pair.fds[1], "*3\r\n", error)) {
    return false;
  }
  std::array<std::uint8_t, kRedisFrameBytes> frame{};
  std::int64_t length = 0;
  std::string local;
  return expect(redis_detail::read_brpop_reply(
                    reader, frame.data(), frame.size(),
                    now_ns() + UINT64_C(2000000000), length, local) == -1,
                "malformed Redis array was accepted", error);
}

inline auto redis_reply_selftest(std::string &error) -> bool {
  return redis_split_reply_selftest(error) && redis_nil_reply_selftest(error) &&
         redis_partial_reply_selftest(error) &&
         redis_ack_reply_selftest(error) && redis_nil_ack_selftest(error) &&
         redis_error_reply_selftest(error) &&
         redis_malformed_reply_selftest(error);
}

inline auto socket_selftest(std::string &error) -> bool {
  std::array<int, 2> fds{};
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) != 0) {
    error = "socketpair failed";
    return false;
  }
  socket_reader reader;
  reader.set_fd(fds[0]);
  const std::string wire =
      ":123\r\n$8\r\nabcdefgh\r\nMSG subj 1 8\r\nABCDEFGH\r\n";
  const std::uint64_t deadline = now_ns() + UINT64_C(2000000000);
  if (!write_all({fds[1], wire.data(), wire.size(), deadline}, error)) {
    ::close(fds[0]);
    ::close(fds[1]);
    return false;
  }
  std::string line;
  if (reader.read_line(line, {kSocketLineBytes, deadline}, error) != 1 ||
      line != ":123") {
    error = "socket_reader integer line mismatch";
    ::close(fds[0]);
    ::close(fds[1]);
    return false;
  }
  if (reader.read_line(line, {kSocketLineBytes, deadline}, error) != 1 ||
      line != "$8") {
    error = "socket_reader bulk header mismatch";
    ::close(fds[0]);
    ::close(fds[1]);
    return false;
  }
  std::array<std::uint8_t, kWordBytes> body{};
  if (reader.read_exact(body.data(), body.size(), deadline, error) != 1 ||
      std::memcmp(body.data(), "abcdefgh", body.size()) != 0) {
    error = "socket_reader bulk body mismatch";
    ::close(fds[0]);
    ::close(fds[1]);
    return false;
  }
  std::array<std::uint8_t, 2> crlf{};
  if (reader.read_exact(crlf.data(), crlf.size(), deadline, error) != 1 ||
      crlf[0] != '\r' || crlf[1] != '\n') {
    error = "socket_reader bulk CRLF mismatch";
    ::close(fds[0]);
    ::close(fds[1]);
    return false;
  }
  if (reader.read_line(line, {kSocketLineBytes, deadline}, error) != 1 ||
      line != "MSG subj 1 8") {
    error = "socket_reader NATS line mismatch";
    ::close(fds[0]);
    ::close(fds[1]);
    return false;
  }
  if (reader.read_exact(body.data(), body.size(), deadline, error) != 1 ||
      std::memcmp(body.data(), "ABCDEFGH", body.size()) != 0 ||
      reader.read_exact(crlf.data(), crlf.size(), deadline, error) != 1) {
    error = "socket_reader NATS body mismatch";
    ::close(fds[0]);
    ::close(fds[1]);
    return false;
  }
  ::close(fds[0]);
  ::close(fds[1]);
  return true;
}

inline auto run_selftest(std::string &error) -> bool {
  if (!frame_selftest(error)) {
    return false;
  }
  if (!document_selftest(error)) {
    return false;
  }
  if (!payload_selftest(error)) {
    return false;
  }
  if (!socket_selftest(error)) {
    return false;
  }
  if (!socket_available_selftest(error)) {
    return false;
  }
  if (!socket_available_body_selftest(error)) {
    return false;
  }
  if (!socket_timeout_selftest(error)) {
    return false;
  }
  if (!nats_ack_selftest(error)) {
    return false;
  }
  if (!nats_info_selftest(error)) {
    return false;
  }
  return redis_reply_selftest(error);
}

} // namespace large_compare::selftest_detail

#endif // LARGE_COMPARE_COMMON_SELFTEST_H
