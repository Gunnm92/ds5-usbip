// SPDX-License-Identifier: MIT
#include "rtp.hpp"

#include <cstddef>
#include <cstdint>

namespace ds5client {

  namespace {

    constexpr std::size_t kFixedHeader = 12;
    constexpr std::size_t kStereoPayload = kFramesPerPacket * 2 * sizeof(std::int16_t);  // 192
    constexpr std::size_t kQuadPayload = kFramesPerPacket * 4 * sizeof(std::int16_t);    // 384

    std::uint16_t be16(const std::uint8_t *p) {
      return static_cast<std::uint16_t>((static_cast<unsigned>(p[0]) << 8) | p[1]);
    }

    std::uint32_t be32(const std::uint8_t *p) {
      return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
             (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
    }

    // Sample number `index` of a big-endian int16 payload.
    std::int16_t sample_at(const std::uint8_t *payload, std::size_t index) {
      return static_cast<std::int16_t>(be16(payload + 2 * index));
    }

  }  // namespace

  std::optional<RtpPacket> parse_rtp(std::span<const std::uint8_t> datagram) {
    const std::size_t size = datagram.size();
    if (size < kFixedHeader) return std::nullopt;
    const std::uint8_t *d = datagram.data();

    if ((d[0] >> 6) != 2) return std::nullopt;
    const bool padding = (d[0] & 0x20) != 0;
    const bool extension = (d[0] & 0x10) != 0;
    const std::size_t csrc_count = d[0] & 0x0F;
    if ((d[1] & 0x7F) != kPayloadType) return std::nullopt;

    std::size_t offset = kFixedHeader + 4 * csrc_count;
    if (size < offset) return std::nullopt;

    if (extension) {
      if (size - offset < 4) return std::nullopt;
      const std::size_t words = be16(d + offset + 2);
      offset += 4 + 4 * words;
      if (size < offset) return std::nullopt;
    }

    std::size_t end = size;
    if (padding) {
      if (size <= offset) return std::nullopt;
      const std::size_t pad = d[size - 1];
      if (pad == 0 || pad > size - offset) return std::nullopt;
      end = size - pad;
    }

    const std::size_t payload_size = end - offset;
    unsigned channels = 0;
    if (payload_size == kStereoPayload) {
      channels = 2;
    } else if (payload_size == kQuadPayload) {
      channels = 4;
    } else {
      return std::nullopt;
    }

    RtpPacket packet;
    packet.seq = be16(d + 2);
    packet.timestamp = be32(d + 4);
    packet.ssrc = be32(d + 8);
    packet.channels = channels;

    const std::uint8_t *payload = d + offset;
    for (std::size_t frame = 0; frame < kFramesPerPacket; ++frame) {
      std::int16_t *out = packet.frames.data() + frame * kOutChannels;
      if (channels == 4) {
        for (std::size_t c = 0; c < kOutChannels; ++c) out[c] = sample_at(payload, frame * 4 + c);
      } else {
        // Haptics only: silence on 1-2, the two samples on 3-4 (RL RR).
        out[0] = 0;
        out[1] = 0;
        out[2] = sample_at(payload, frame * 2);
        out[3] = sample_at(payload, frame * 2 + 1);
      }
    }
    return packet;
  }

}  // namespace ds5client
