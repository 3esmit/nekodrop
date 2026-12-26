// SPDX-License-Identifier: GPL-2.0-only
#include "mt7925_discovery.h"
#include "awdl_tx_window.h"
#include <cstdio>
#include <cstdlib>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); std::exit(1); } } while (0)

using Frame = std::vector<uint8_t>;

static Frame discovery(bool group) {
  Frame f(24 + 16 + 40 + 8, 0);
  f[0] = 0x08;
  f[4] = group ? 0x33 : 0x02;
  f[5] = group ? 0x33 : 0x03;
  f[9] = 0xfb;
  f[10] = 0x06;
  std::memcpy(&f[16], mt::kAwdlBssid, 6);
  f[22] = 0x30;
  f[23] = 0x12;
  const uint8_t snap[] = {0xaa, 0xaa, 3, 0, 0x17, 0xf2, 8, 0};
  std::memcpy(&f[24], snap, sizeof(snap));
  f[38] = 0x86;
  f[39] = 0xdd;
  f[40] = 0x60;
  f[45] = 8;
  f[46] = 17;
  f[80] = f[82] = 0x14;
  f[81] = f[83] = 0xe9; // mDNS port 5353
  f[85] = 8;
  return f;
}

int main() {
  mt::DiscoveryQos radio;
  auto send = [&](const Frame &in, uint16_t *peer = nullptr, bool ba = false, int result = 1,
                  uint16_t chip = 0x7925, bool local = false) {
    const uint8_t *f = in.data();
    size_t len = in.size();
    Frame wire;
    int calls = 0;
    int token = radio.transmit(chip, local, f, len, peer, ba, [&](const uint8_t *buf, size_t n) {
      ++calls;
      wire.assign(buf, buf + n);
      return result;
    });
    CHECK(calls == 1 && token == result);
    CHECK(wire == Frame(f, f + len)); // retries must copy the actual transmitted bytes
    return wire;
  };
  const Frame mdns = discovery(true), probe = discovery(false);
  auto group = send(mdns);
  CHECK(group.size() == mdns.size() + 2);
  CHECK(group[0] == 0x88 && group[24] == 6 && group[25] == 0);
  CHECK(std::memcmp(&group[1], &mdns[1], 23) == 0);
  CHECK(std::memcmp(&group[26], &mdns[24], mdns.size() - 24) == 0);
  auto failed = send(probe, nullptr, false, -1);
  CHECK(radio.last_seq(&probe[4]) == 0);
  auto unicast = send(probe);
  CHECK(failed == unicast && unicast[0] == 0x88 && unicast[24] == 0 && unicast[25] == 0);
  CHECK(unicast[22] == 0x10 && unicast[23] == 0);
  CHECK(std::memcmp(&unicast[26], &probe[24], probe.size() - 24) == 0);
  Frame other = probe;
  ++other[9];
  CHECK(send(other)[22] == 0x10);
  CHECK(send(probe)[22] == 0x20);
  uint16_t seq = radio.last_seq(&probe[4]);
  CHECK(seq == 2);
  CHECK(send(probe, &seq, false, -1)[22] == 0x30 && seq == 2);
  CHECK(send(probe, &seq, false, 0)[22] == 0x30 && seq == 3);
  CHECK(send(probe, &seq, true) == probe && seq == 3);
  radio.remember(&probe[4], seq);
  CHECK(send(probe)[22] == 0x40);
  CHECK(send(other)[22] == 0x20);
  seq = 4095;
  CHECK(send(probe, &seq)[22] == 0 && seq == 0);
  CHECK(send(group) == group && send(unicast) == unicast);
  for (auto chip : {0x7902, 0x7927}) {
    CHECK(send(mdns, nullptr, false, 1, static_cast<uint16_t>(chip)) == mdns);
    CHECK(send(probe, nullptr, false, 1, static_cast<uint16_t>(chip)) == probe);
  }
  CHECK(send(mdns, nullptr, false, 1, 0x7925, true) == mdns);
  for (auto index : {0, 1, 16, 22}) {
    Frame invalid = mdns;
    invalid[index] ^= 1;
    CHECK(send(invalid) == invalid);
  }
  for (auto flag : {2, 4, 8, 64, 128}) {
    Frame invalid = probe;
    invalid[1] = static_cast<uint8_t>(flag);
    CHECK(send(invalid) == invalid);
  }
  for (size_t n = 1; n <= 24; ++n) {
    Frame truncated(mdns.begin(), mdns.begin() + n);
    CHECK(send(truncated) == truncated);
  }
  Frame limit = mdns;
  limit.resize(DmaPool::kPageBytes - mt::kTxFrameOffset - 2);
  CHECK(send(limit).size() == limit.size() + 2);
  limit.push_back(0);
  CHECK(send(limit) == limit);
  Frame bulk = probe;
  bulk.resize(799);
  CHECK(send(bulk).size() == 801);
  bulk.resize(800);
  CHECK(send(bulk) == bulk);
  for (unsigned n = 1; n < 64; ++n) {
    Frame fresh = probe;
    fresh[8] = static_cast<uint8_t>(n);
    CHECK(send(fresh)[22] == 0x10);
    CHECK(send(fresh)[22] == 0x20);
  }
  CHECK(send(probe)[22] == 0x10);
  radio = {};
  CHECK(radio.last_seq(&probe[4]) == 0);
  std::puts("PASS: MT7925 discovery, peer sequencing, retries, isolation and size limits");
}
