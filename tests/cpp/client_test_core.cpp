// SPDX-License-Identifier: MIT
// Tests of the portable client core: RTP parsing, jitter buffer, settings, status JSON.
#include "client_check.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "jitter_buffer.hpp"
#include "mixer.hpp"
#include "rtp.hpp"
#include "settings.hpp"

using namespace ds5client;

namespace {

  constexpr std::size_t kSamplesPerBlock = kFramesPerPacket * kOutChannels;  // 192

  using Bytes = std::vector<std::uint8_t>;

  void put16(Bytes &v, std::uint16_t x) {
    v.push_back(static_cast<std::uint8_t>(x >> 8));
    v.push_back(static_cast<std::uint8_t>(x & 0xFF));
  }

  void put32(Bytes &v, std::uint32_t x) {
    put16(v, static_cast<std::uint16_t>(x >> 16));
    put16(v, static_cast<std::uint16_t>(x & 0xFFFF));
  }

  void put_sample(Bytes &v, int value) { put16(v, static_cast<std::uint16_t>(static_cast<std::int16_t>(value))); }

  // 12-byte RTP fixed header.
  Bytes rtp_header(std::uint8_t b0, std::uint8_t pt, std::uint16_t seq, std::uint32_t ts, std::uint32_t ssrc) {
    Bytes v{b0, pt};
    put16(v, seq);
    put32(v, ts);
    put32(v, ssrc);
    return v;
  }

  // 48 frames, 2 channels: L = 100 + f, R = -(100 + f).
  void put_stereo_payload(Bytes &v) {
    for (int f = 0; f < 48; ++f) {
      put_sample(v, 100 + f);
      put_sample(v, -(100 + f));
    }
  }

  Bytes stereo_packet(std::uint8_t b0, std::uint8_t pt) {
    Bytes v = rtp_header(b0, pt, 1, 2, 3);
    put_stereo_payload(v);
    return v;
  }

  RtpPacket block(std::uint16_t seq, std::uint32_t ssrc, int value) {
    RtpPacket p;
    p.seq = seq;
    p.ssrc = ssrc;
    p.channels = 4;
    p.frames.fill(static_cast<std::int16_t>(value));
    return p;
  }

  std::vector<std::int16_t> pull_blocks(JitterBuffer &jb, std::size_t blocks) {
    std::vector<std::int16_t> out(blocks * kSamplesPerBlock);
    jb.pull(out);
    return out;
  }

  void test_rtp() {
    // 2 channels: frames {0, 0, L, R}, seq/ts/ssrc decoded.
    {
      Bytes pkt = rtp_header(0x80, 127, 0x1234, 0x01020304, 0xAABBCCDD);
      put_stereo_payload(pkt);
      const auto p = parse_rtp(pkt);
      CHECK(p.has_value());
      if (p) {
        CHECK(p->seq == 0x1234);
        CHECK(p->timestamp == 0x01020304u);
        CHECK(p->ssrc == 0xAABBCCDDu);
        CHECK(p->channels == 2);
        CHECK(p->frames[0] == 0 && p->frames[1] == 0);
        CHECK(p->frames[2] == 100 && p->frames[3] == -100);
        CHECK(p->frames[47 * 4 + 0] == 0 && p->frames[47 * 4 + 1] == 0);
        CHECK(p->frames[47 * 4 + 2] == 147 && p->frames[47 * 4 + 3] == -147);
      }
    }
    // 4 channels: samples copied as they are.
    {
      Bytes pkt = rtp_header(0x80, 127, 65535, 7, 9);
      for (int k = 0; k < 192; ++k) put_sample(pkt, k * 3 - 500);
      const auto p = parse_rtp(pkt);
      CHECK(p.has_value());
      if (p) {
        CHECK(p->channels == 4);
        CHECK(p->seq == 65535);
        bool same = true;
        for (int k = 0; k < 192; ++k) {
          if (p->frames[static_cast<std::size_t>(k)] != k * 3 - 500) same = false;
        }
        CHECK(same);
      }
    }
    // Wrong version, wrong payload type.
    CHECK(!parse_rtp(stereo_packet(0x40, 127)).has_value());
    CHECK(!parse_rtp(stereo_packet(0x00, 127)).has_value());
    CHECK(!parse_rtp(stereo_packet(0x80, 96)).has_value());
    CHECK(parse_rtp(stereo_packet(0x80, 0x80 | 127)).has_value());  // marker bit ignored
    // Truncated payload and other sizes.
    {
      Bytes pkt = stereo_packet(0x80, 127);
      pkt.pop_back();  // 191 bytes of payload
      CHECK(!parse_rtp(pkt).has_value());
      Bytes header_only = rtp_header(0x80, 127, 1, 2, 3);
      CHECK(!parse_rtp(header_only).has_value());
      Bytes short_header{0x80, 127, 0, 1};
      CHECK(!parse_rtp(short_header).has_value());
      Bytes extra = stereo_packet(0x80, 127);
      extra.push_back(0);  // 193 bytes of payload
      CHECK(!parse_rtp(extra).has_value());
    }
    // CSRC list + extension + padding, all together.
    {
      Bytes pkt = rtp_header(0x80 | 0x20 | 0x10 | 0x02, 127, 7, 8, 9);
      put32(pkt, 0x11111111);  // two CSRC
      put32(pkt, 0x22222222);
      put16(pkt, 0xBEDE);  // extension profile
      put16(pkt, 1);       // one 32-bit word
      put32(pkt, 0xDEADBEEF);
      put_stereo_payload(pkt);
      pkt.push_back(0);
      pkt.push_back(0);
      pkt.push_back(3);  // padding: 3 bytes, the last one counts them
      const auto p = parse_rtp(pkt);
      CHECK(p.has_value());
      if (p) {
        CHECK(p->seq == 7);
        CHECK(p->ssrc == 9);
        CHECK(p->channels == 2);
        CHECK(p->frames[2] == 100 && p->frames[3] == -100);
      }
      Bytes bad_pad = pkt;
      bad_pad.back() = 0;  // padding count 0
      CHECK(!parse_rtp(bad_pad).has_value());
      bad_pad.back() = 200;  // more padding than payload
      CHECK(!parse_rtp(bad_pad).has_value());
    }
  }

  void test_jitter_priming_and_order() {
    JitterBuffer jb(20);
    CHECK(jb.target_ms() == 20);
    for (std::uint16_t i = 0; i < 19; ++i) jb.push(block(i, 1, i + 1));
    // Priming: silence until fill >= target.
    auto out = pull_blocks(jb, 1);
    bool silent = true;
    for (const auto s : out) {
      if (s != 0) silent = false;
    }
    CHECK(silent);
    CHECK(!jb.stats().playing);

    jb.push(block(19, 1, 20));
    out = pull_blocks(jb, 1);
    CHECK(out.front() == 1 && out.back() == 1);
    CHECK(jb.stats().playing);

    // Playback order, one block per pull.
    for (int b = 1; b < 20; ++b) {
      out = pull_blocks(jb, 1);
      CHECK(out.front() == b + 1);
    }
  }

  void test_jitter_peaks_and_stats() {
    JitterBuffer jb(5);
    RtpPacket loud;
    loud.seq = 0;
    loud.ssrc = 1;
    loud.channels = 4;
    const std::array<std::int16_t, 4> pattern{-32768, 0, 7, -3};
    for (std::size_t i = 0; i < loud.frames.size(); ++i) loud.frames[i] = pattern[i % 4];
    jb.push(loud);
    for (std::uint16_t i = 1; i < 5; ++i) jb.push(block(i, 1, 0));

    auto out = pull_blocks(jb, 1);  // primes (5 queued) and plays the loud block
    CHECK(out.front() == -32768);
    const JitterStats first = jb.stats();
    CHECK(first.peak[0] == 32768);
    CHECK(first.peak[1] == 0);
    CHECK(first.peak[2] == 7);
    CHECK(first.peak[3] == 3);
    CHECK(first.fill_ms == 4);
    CHECK(first.target_ms == 5);
    CHECK(first.channels == 4);
    CHECK(first.received == 5);
    const JitterStats second = jb.stats();  // peaks were reset
    CHECK(second.peak[0] == 0 && second.peak[2] == 0);
  }

  void test_jitter_underrun() {
    JitterBuffer jb(5);
    for (std::uint16_t i = 0; i < 5; ++i) jb.push(block(i, 1, i + 1));
    auto out = pull_blocks(jb, 5);
    CHECK(out.front() == 1 && out.back() == 5);
    CHECK(jb.stats().underruns == 0);

    out = pull_blocks(jb, 1);  // empty while playing
    CHECK(out.front() == 0);
    JitterStats st = jb.stats();
    CHECK(st.underruns == 1);
    CHECK(!st.playing);

    out = pull_blocks(jb, 1);  // still priming, not a new underrun
    CHECK(out.front() == 0);
    CHECK(jb.stats().underruns == 1);

    for (std::uint16_t i = 5; i < 10; ++i) jb.push(block(i, 1, i + 1));
    out = pull_blocks(jb, 1);
    CHECK(out.front() == 6);
    CHECK(jb.stats().playing);
  }

  void test_jitter_gaps_and_duplicates() {
    // Gap of 3 (<= target 5): lost 3, three silent blocks inserted.
    JitterBuffer jb(5);
    for (std::uint16_t i = 0; i < 5; ++i) jb.push(block(i, 1, i + 1));
    auto out = pull_blocks(jb, 1);
    CHECK(out.front() == 1);
    jb.push(block(8, 1, 9));
    CHECK(jb.stats().lost == 3);
    out = pull_blocks(jb, 8);
    const std::array<int, 8> expected{2, 3, 4, 5, 0, 0, 0, 9};
    bool order_ok = true;
    for (std::size_t b = 0; b < expected.size(); ++b) {
      if (out[b * kSamplesPerBlock] != expected[b]) order_ok = false;
    }
    CHECK(order_ok);
    CHECK(jb.stats().underruns == 0);

    // Gap bigger than target: lost counted, nothing inserted.
    JitterBuffer big(5);
    big.push(block(0, 1, 1));
    big.push(block(7, 1, 8));  // 6 missing
    const JitterStats bs = big.stats();
    CHECK(bs.lost == 6);
    CHECK(bs.fill_ms == 2);

    // Duplicates and older packets are late and dropped.
    JitterBuffer dup(5);
    dup.push(block(0, 1, 1));
    dup.push(block(1, 1, 2));
    dup.push(block(0, 1, 1));
    dup.push(block(1, 1, 2));
    const JitterStats ds = dup.stats();
    CHECK(ds.late == 2);
    CHECK(ds.received == 2);
    CHECK(ds.lost == 0);

    // Sequence numbers wrap around without loss.
    JitterBuffer wrap(5);
    wrap.push(block(65535, 1, 1));
    wrap.push(block(0, 1, 2));
    CHECK(wrap.stats().received == 2);
    CHECK(wrap.stats().lost == 0);
  }

  void test_jitter_resets() {
    JitterBuffer jb(5);
    for (std::uint16_t i = 0; i < 5; ++i) jb.push(block(i, 1, 1));
    pull_blocks(jb, 1);
    CHECK(jb.stats().resets == 0);  // first stream is not a reset

    jb.push(block(100, 2, 1));  // new SSRC
    JitterStats st = jb.stats();
    CHECK(st.resets == 1);
    CHECK(!st.playing);
    CHECK(st.fill_ms == 1);

    jb.push(block(2000, 2, 1));  // seq jump > 1000
    CHECK(jb.stats().resets == 2);
  }

  void test_jitter_overflow() {
    // Target 5: fill is capped at target + 15 = 20 blocks, oldest dropped.
    JitterBuffer jb(5);
    for (std::uint16_t i = 0; i < 50; ++i) jb.push(block(i, 1, i + 1));
    const JitterStats st = jb.stats();
    CHECK(st.dropped == 30);
    CHECK(st.fill_ms == 20);
    CHECK(st.received == 50);
    auto out = pull_blocks(jb, 1);
    CHECK(out.front() == 31);  // seq 30 is the oldest left
  }

  void test_jitter_drift() {
    // Fill stays above target + 5 (19 > 10): one block is dropped every 20 pulled blocks, never a long hole.
    JitterBuffer jb(5);
    for (std::uint16_t i = 0; i < 20; ++i) jb.push(block(i, 1, i + 1));
    std::uint16_t seq = 20;
    pull_blocks(jb, 1);  // boundary 1
    for (int i = 0; i < 18; ++i) {  // boundaries 2..19
      jb.push(block(seq, 1, seq + 1));
      ++seq;
      pull_blocks(jb, 1);
    }
    CHECK(jb.stats().dropped == 0);
    jb.push(block(seq, 1, seq + 1));
    ++seq;
    pull_blocks(jb, 1);  // boundary 20: one block dropped
    CHECK(jb.stats().dropped == 1);
    for (int i = 0; i < 20; ++i) {  // boundaries 21..40: fill 18 > 10, one more
      jb.push(block(seq, 1, seq + 1));
      ++seq;
      pull_blocks(jb, 1);
    }
    CHECK(jb.stats().dropped == 2);
  }

  void test_jitter_short_excess_is_kept() {
    // An excess shorter than 20 blocks (a burst) is not cut.
    JitterBuffer jb(5);
    for (std::uint16_t i = 0; i < 20; ++i) jb.push(block(i, 1, 1));
    pull_blocks(jb, 10);  // 10 left: not above target + 5
    std::uint16_t seq = 20;
    for (int i = 0; i < 40; ++i) {
      jb.push(block(seq++, 1, 1));
      pull_blocks(jb, 1);
    }
    CHECK(jb.stats().dropped == 0);
  }

  void test_jitter_target() {
    JitterBuffer jb;
    CHECK(jb.target_ms() == 20);
    jb.set_target_ms(1);
    CHECK(jb.target_ms() == 5);
    jb.set_target_ms(500);
    CHECK(jb.target_ms() == 200);
    jb.set_target_ms(50);
    CHECK(jb.target_ms() == 50);
    CHECK(jb.stats().target_ms == 50);
  }

  void test_jitter() {
    test_jitter_priming_and_order();
    test_jitter_peaks_and_stats();
    test_jitter_underrun();
    test_jitter_gaps_and_duplicates();
    test_jitter_resets();
    test_jitter_overflow();
    test_jitter_drift();
    test_jitter_short_excess_is_kept();
    test_jitter_target();
  }

  void test_settings_parse() {
    const Settings s = parse_settings(
        "# comment line\n"
        "\n"
        "   latency_ms = 12   \n"
        "port=46100 # inline comment\n"
        "backend=alsa\r\n"
        "latency_ms=500\n"  // out of range: ignored
        "port=0\n"          // invalid: ignored
        "backend=jack\n"    // invalid: ignored
        "unknown=3\n"
        "latency_ms=abc\n"  // invalid: ignored
        "latency_ms=30\n"); // later valid line wins
    CHECK(s.latency_ms.has_value() && *s.latency_ms == 30);
    CHECK(s.port.has_value() && *s.port == 46100);
    CHECK(s.backend.has_value() && *s.backend == "alsa");

    // Output keys: gain in [0.25, 4], speaker percent in [0, 100], paused 0 or 1.
    const Settings mix = parse_settings("haptics_gain = 2.5\nspeaker_volume=50\npaused=1\n");
    CHECK(mix.haptics_gain.has_value() && *mix.haptics_gain == 2.5f);
    CHECK(mix.speaker_volume.has_value() && *mix.speaker_volume == 50);
    CHECK(mix.paused.has_value() && *mix.paused);
    const Settings mix_edges = parse_settings("haptics_gain=0.25\nspeaker_volume=0\npaused=0\n");
    CHECK(mix_edges.haptics_gain.has_value() && *mix_edges.haptics_gain == 0.25f);
    CHECK(mix_edges.speaker_volume.has_value() && *mix_edges.speaker_volume == 0);
    CHECK(mix_edges.paused.has_value() && !*mix_edges.paused);
    const Settings mix_bad = parse_settings(
        "haptics_gain=5\nhaptics_gain=0.1\nhaptics_gain=nan\nhaptics_gain=1x\n"
        "speaker_volume=101\nspeaker_volume=-1\npaused=yes\npaused=2\n");
    CHECK(!mix_bad.haptics_gain && !mix_bad.speaker_volume && !mix_bad.paused);

    const Settings empty = parse_settings("");
    CHECK(!empty.latency_ms && !empty.port && !empty.backend);
    const Settings bad = parse_settings("port=65536\nlatency_ms=4\nbackend=auto\n");
    CHECK(!bad.port && !bad.latency_ms);
    CHECK(bad.backend.has_value() && *bad.backend == "auto");
    CHECK(!load_settings("/nonexistent/ds5-usbip-test/none.conf").port);
  }

  void test_settings_store() {
    const std::string root = "/tmp/ds5client-core-test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::string path = root + "/nested/client.conf";

    CHECK(store_setting(path, "port", "46100"));
    CHECK(store_setting(path, "latency_ms", "20"));
    CHECK(store_setting(path, "port", "46200"));
    const Settings s = load_settings(path);
    CHECK(s.port.has_value() && *s.port == 46200);
    CHECK(s.latency_ms.has_value() && *s.latency_ms == 20);
    CHECK(!s.backend);
    CHECK(!std::filesystem::exists(path + ".tmp"));

    // Comments and other keys survive a rewrite.
    CHECK(write_file_atomically(path, "# keep me\nother=1\nport=9\n"));
    CHECK(store_setting(path, "port", "10"));
    std::ifstream in(path);
    std::stringstream text;
    text << in.rdbuf();
    const std::string content = text.str();
    CHECK(content.find("# keep me\n") != std::string::npos);
    CHECK(content.find("other=1\n") != std::string::npos);
    CHECK(content.find("port=10\n") != std::string::npos);
    CHECK(content.find("port=9") == std::string::npos);
    CHECK(load_settings(path).port.value_or(0) == 10);
    std::filesystem::remove_all(root, ec);
  }

  void test_status() {
    Status st;
    st.backend = "pipewire";
    st.device = "hw:2 (DualSense)";
    st.device_found = true;
    st.port = 46100;
    st.updated_ms = 1768000000000;
    st.jitter.channels = 4;
    st.jitter.playing = true;
    st.jitter.target_ms = 20;
    st.jitter.fill_ms = 19;
    st.jitter.received = 1234;
    st.jitter.underruns = 1;
    st.jitter.peak = {16384, 0, 21925, 21925};
    st.paused = false;
    st.receiving = true;
    st.haptics_gain = 1.5f;
    st.speaker_volume = 50;

    const std::string json = status_json(st);
    const std::string expected =
        "{\"backend\":\"pipewire\",\"device\":\"hw:2 (DualSense)\",\"device_found\":true,"
        "\"paused\":false,\"receiving\":true,\"port\":46100,\"haptics_gain\":1.5,\"speaker_volume\":50,"
        "\"channels\":4,\"playing\":true,\"target_ms\":20,\"fill_ms\":19,\"received\":1234,\"lost\":0,"
        "\"late\":0,\"underruns\":1,\"dropped\":0,\"resets\":0,\"peak_db\":[-6.0,-120.0,-3.5,-3.5],"
        "\"updated_ms\":1768000000000}";
    CHECK(json == expected);

    const auto back = parse_status_json(json);
    CHECK(back.has_value());
    if (back) {
      CHECK(back->backend == "pipewire");
      CHECK(back->device == "hw:2 (DualSense)");
      CHECK(back->device_found);
      CHECK(!back->paused && back->receiving);
      CHECK(back->port == 46100);
      CHECK(back->haptics_gain == 1.5f);
      CHECK(back->speaker_volume == 50);
      CHECK(back->updated_ms == 1768000000000);
      CHECK(back->jitter.channels == 4);
      CHECK(back->jitter.playing);
      CHECK(back->jitter.target_ms == 20);
      CHECK(back->jitter.fill_ms == 19);
      CHECK(back->jitter.received == 1234);
      CHECK(back->jitter.underruns == 1);
      CHECK(back->jitter.peak[0] > 16400 && back->jitter.peak[0] < 16450);  // -6.0 dB
      CHECK(back->jitter.peak[1] == 0);
      CHECK(back->jitter.peak[2] > 21850 && back->jitter.peak[2] < 22000);  // -3.5 dB
    }

    // Escapes survive a round trip; unknown keys are skipped.
    Status esc;
    esc.device = "a\"b\\c\nd";
    const auto esc_back = parse_status_json(status_json(esc));
    CHECK(esc_back.has_value() && esc_back->device == "a\"b\\c\nd");
    const auto extra = parse_status_json(R"({"foo":[1,{"a":"b"}],"port":5,"device_found":false})");
    CHECK(extra.has_value() && extra->port == 5 && !extra->device_found);

    // Missing keys keep defaults; malformed input is refused.
    const auto defaults = parse_status_json("{}");
    CHECK(defaults.has_value() && defaults->port == 0 && defaults->backend.empty());
    CHECK(defaults->haptics_gain == 1.0f && defaults->speaker_volume == 100);
    CHECK(!defaults->paused && !defaults->receiving);
    CHECK(!parse_status_json("{\"paused\":1}").has_value());
    CHECK(!parse_status_json("[1,2]").has_value());
    CHECK(!parse_status_json("{\"port\":\"x\"}").has_value());
    CHECK(!parse_status_json("{\"device_found\":1}").has_value());
    CHECK(!parse_status_json("{\"port\":1").has_value());
    CHECK(!parse_status_json("{\"peak_db\":[1,2,3]}").has_value());
    CHECK(!parse_status_json("{} trailing").has_value());
  }

  void test_mixer() {
    // Gain 1 is the identity; gain 2 is linear below half scale and soft-clips above.
    CHECK(shape_haptic(12345, 1.0f) == 12345);
    CHECK(shape_haptic(-32768, 1.0f) == -32768);
    CHECK(shape_haptic(1000, 2.0f) == 2000);
    const std::int16_t loud = shape_haptic(16000, 2.0f);
    CHECK(loud > 16000 && loud < 32767);
    CHECK(shape_haptic(32767, 4.0f) > 30000);
    CHECK(shape_haptic(-32767, 4.0f) < -30000);

    Mixer mixer;
    CHECK(mixer.get().haptics_gain == 1.0f && mixer.get().speaker_volume == 1.0f);
    // Interleaved FL FR RL RR: [1000, -1000, 1000, -1000].
    std::array<std::int16_t, 8> frames{1000, -1000, 1000, -1000, 1000, -1000, 1000, -1000};
    mixer.apply(frames);
    CHECK(frames[0] == 1000 && frames[2] == 1000);  // defaults change nothing

    mixer.set(MixSettings{1.0f, 0.0f});  // speaker muted, haptics untouched
    CHECK(mixer.get().speaker_volume == 0.0f);
    mixer.apply(frames);
    CHECK(frames[0] == 0 && frames[1] == 0);
    CHECK(frames[2] == 1000 && frames[3] == -1000);

    mixer.set(MixSettings{2.0f, 0.5f});
    std::array<std::int16_t, 4> one{1000, -1000, 1000, -1000};
    mixer.apply(one);
    CHECK(one[0] == 500 && one[1] == -500);
    CHECK(one[2] == 2000 && one[3] == -2000);
  }

  void test_jitter_last_push() {
    JitterBuffer jb(20);
    CHECK(jb.ms_since_last_push() > 1000000000000LL);  // never pushed: "very long ago"
    jb.push(block(0, 1, 1));
    CHECK(jb.ms_since_last_push() < 1000);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const std::int64_t ms = jb.ms_since_last_push();
    CHECK(ms >= 50 && ms < 2000);
  }

  void test_settings_and_status() {
    test_settings_parse();
    test_settings_store();
    test_status();
    test_mixer();
    test_jitter_last_push();
  }

}  // namespace

void test_core() {
  test_rtp();
  test_jitter();
  test_settings_and_status();
}
