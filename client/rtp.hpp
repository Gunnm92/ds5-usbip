// SPDX-License-Identifier: MIT
// RTP packets sent by ds5-usbip (HapticsRtpSender): L16 big-endian, 48 kHz,
// payload type 127, 48 frames (1 ms) per packet, 2 channels (haptics only) or
// 4 channels (speaker 1-2 + haptics 3-4). Portable: no OS call.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace ds5client {

  inline constexpr unsigned kRate = 48000;
  inline constexpr unsigned kFramesPerPacket = 48;
  inline constexpr unsigned kOutChannels = 4;  // the controller's sound card
  inline constexpr std::uint8_t kPayloadType = 127;

  /** @brief One decoded packet, always as 4 interleaved channels (FL FR RL RR). */
  struct RtpPacket {
    std::uint16_t seq = 0;
    std::uint32_t timestamp = 0;
    std::uint32_t ssrc = 0;
    unsigned channels = 0;  // channels in the packet: 2 or 4
    // Native-endian samples. A 2-channel packet goes to channels 3-4 (RL RR),
    // with silence on 1-2.
    std::array<std::int16_t, kFramesPerPacket * kOutChannels> frames {};
  };

  /**
   * @brief Decodes one UDP datagram.
   * Accepts RTP version 2, payload type 127 (marker bit ignored), optional CSRC
   * list, optional header extension and padding; payload of exactly 48 frames
   * of 2 or 4 channels (192 or 384 bytes).
   * @return nullopt for anything else.
   */
  std::optional<RtpPacket> parse_rtp(std::span<const std::uint8_t> datagram);

}  // namespace ds5client
