#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../examples/companion_radio/ui-core/KidMode.h"

namespace {

void initPrefs(NodePrefs& p, bool with_pin, uint8_t kid_mode, uint8_t kid_ch) {
  memset((void*)static_cast<NodePrefsFields*>(&p), 0, sizeof(NodePrefsFields));
  p.kid_mode = kid_mode;
  p.kid_channel_idx = kid_ch;
  if (with_pin) {
    // Non-zero digest satisfies kidmode::hasPin without needing crypto RNG.
    p.lock_screen_password[0] = 0x5A;
  }
}

}  // namespace

TEST(KidMode, FailsOpenWithoutPin) {
  NodePrefs p;
  initPrefs(p, false, 1, 1);
  EXPECT_FALSE(kidmode::active(nullptr));
  EXPECT_FALSE(kidmode::active(&p));
  EXPECT_EQ(kidmode::checkEnable(&p, true), kidmode::ENABLE_NO_PIN);
  EXPECT_EQ(kidmode::allowedChannel(&p, true), (uint8_t)NodePrefs::NO_CHANNEL);
  EXPECT_TRUE(kidmode::channelAllowed(&p, 0, true));
  EXPECT_TRUE(kidmode::channelAllowed(&p, 1, true));
  EXPECT_TRUE(kidmode::dmAllowed(&p));
  EXPECT_FALSE(kidmode::screenUnlockNeedsPin(&p));
}

TEST(KidMode, CheckEnableRequiresPinAndValidChannel) {
  NodePrefs no_pin, no_ch, missing_ch, ready;
  initPrefs(no_pin, false, 0, 1);
  EXPECT_EQ(kidmode::checkEnable(&no_pin, true), kidmode::ENABLE_NO_PIN);
  EXPECT_EQ(kidmode::checkEnable(&no_pin, false), kidmode::ENABLE_NO_PIN);

  initPrefs(no_ch, true, 0, NodePrefs::NO_CHANNEL);
  EXPECT_EQ(kidmode::checkEnable(&no_ch, true), kidmode::ENABLE_NO_CHANNEL);

  initPrefs(missing_ch, true, 0, 2);
  EXPECT_EQ(kidmode::checkEnable(&missing_ch, false), kidmode::ENABLE_NO_CHANNEL);

  initPrefs(ready, true, 0, 2);
  EXPECT_EQ(kidmode::checkEnable(&ready, true), kidmode::ENABLE_OK);
}

TEST(KidMode, ActiveRestrictsToSingleFamilyChannel) {
  NodePrefs p;
  initPrefs(p, true, 1, 1);
  EXPECT_TRUE(kidmode::active(&p));
  EXPECT_EQ(kidmode::allowedChannel(&p, true), 1);

  EXPECT_FALSE(kidmode::channelAllowed(&p, -1, true));
  EXPECT_FALSE(kidmode::channelAllowed(&p, 0, true));   // Public blocked when Family is slot 1
  EXPECT_TRUE(kidmode::channelAllowed(&p, 1, true));
  EXPECT_FALSE(kidmode::channelAllowed(&p, 2, true));
  EXPECT_FALSE(kidmode::dmAllowed(&p));
}

TEST(KidMode, MissingOrRemovedChannelFailsClosedNeverFallsBackToPublic) {
  NodePrefs unset, deleted;
  initPrefs(unset, true, 1, NodePrefs::NO_CHANNEL);
  EXPECT_TRUE(kidmode::active(&unset));
  EXPECT_EQ(kidmode::allowedChannel(&unset, true), (uint8_t)NodePrefs::NO_CHANNEL);
  for (int ch = -1; ch < 8; ch++) {
    EXPECT_FALSE(kidmode::channelAllowed(&unset, ch, true)) << "ch=" << ch;
  }

  initPrefs(deleted, true, 1, 1);
  EXPECT_EQ(kidmode::allowedChannel(&deleted, false), (uint8_t)NodePrefs::NO_CHANNEL);
  for (int ch = 0; ch < 8; ch++) {
    EXPECT_FALSE(kidmode::channelAllowed(&deleted, ch, false)) << "ch=" << ch;
  }
}

TEST(KidMode, ScreenUnlockSkipsPinWhileKidModeActive) {
  NodePrefs normal_pin, kid_pin, no_pin;
  initPrefs(normal_pin, true, 0, 1);
  EXPECT_TRUE(kidmode::screenUnlockNeedsPin(&normal_pin));

  initPrefs(kid_pin, true, 1, 1);
  EXPECT_FALSE(kidmode::screenUnlockNeedsPin(&kid_pin));

  initPrefs(no_pin, false, 0, 1);
  EXPECT_FALSE(kidmode::screenUnlockNeedsPin(&no_pin));
}

TEST(KidMode, SecretHashAndMatchFailClosed) {
  uint8_t sec_a[kidmode::SECRET_LEN], sec_b[kidmode::SECRET_LEN], sec_c[kidmode::SECRET_LEN];
  memset(sec_a, 0x33, sizeof(sec_a));
  memset(sec_b, 0x44, sizeof(sec_b));
  memcpy(sec_c, sec_a, sizeof(sec_c));
  sec_c[20] ^= 0xFF;   // 256-bit secret change in upper 16 bytes
  const uint32_t ha = kidmode::secretHash(sec_a);
  const uint32_t hb = kidmode::secretHash(sec_b);
  const uint32_t hc = kidmode::secretHash(sec_c);
  EXPECT_NE(ha, 0u);
  EXPECT_NE(hb, 0u);
  EXPECT_NE(hc, 0u);
  EXPECT_NE(ha, hb);
  EXPECT_NE(ha, hc);

  NodePrefs p;
  initPrefs(p, true, 1, 0);
  // Zero hash fails closed even when index is 0.
  EXPECT_FALSE(kidmode::secretMatches(&p, sec_a));
  p.kid_channel_hash = ha;
  EXPECT_TRUE(kidmode::secretMatches(&p, sec_a));
  EXPECT_FALSE(kidmode::secretMatches(&p, sec_b));
  EXPECT_FALSE(kidmode::secretMatches(&p, sec_c));
}

TEST(KidMode, SecretHashFitsSigned31BitFor32BitAtol) {
  // Verify secretHash() never sets bit 31 across 100 varied 32-byte secrets so
  // ConfigSerializer's signed atol() parses every value identically on 32-bit
  // ILP32 MCUs (nRF52840/ESP32, LONG_MAX == 0x7FFFFFFF) and 64-bit hosts.
  for (int i = 0; i < 100; i++) {
    uint8_t sec[kidmode::SECRET_LEN];
    for (int b = 0; b < kidmode::SECRET_LEN; b++) sec[b] = (uint8_t)(i * 37 + b * 13);
    const uint32_t h = kidmode::secretHash(sec);
    EXPECT_NE(h, 0u) << "i=" << i;
    EXPECT_LE(h, 0x7FFFFFFFu) << "i=" << i;
    char dec[16];
    snprintf(dec, sizeof(dec), "%lu", (unsigned long)h);
    long long parsed = strtoll(dec, nullptr, 10);
    if (parsed > 0x7FFFFFFFLL) parsed = 0x7FFFFFFFLL;   // simulate 32-bit atol() clamp
    EXPECT_EQ((uint32_t)parsed, h) << "i=" << i;
  }
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
