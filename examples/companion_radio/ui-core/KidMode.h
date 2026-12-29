#pragma once
// Kid mode policy shared by every frontend (ui-new, ui-lvgl) and UiCore.
// Pure and header-only (no MyMesh, no display): unit-testable on its own
// (test/test_kid_mode).
//
// Invariants:
//   - Active iff kid_mode != 0 AND a lock PIN is set (screenlock::isSet).
//     If a backup restore or damaged file leaves kid_mode == 1 with no PIN,
//     the device fails open rather than permanently locking out the owner.
//   - While active, every menu and setting stays visible (read-only) while
//     mutations, destructive actions, DMs, rooms, and every channel other
//     than kid_channel_idx are blocked.
//   - Channel enforcement fails closed: if kid_channel_idx is NO_CHANNEL
//     (unset or deleted via chanctl::onRemoved), NO channel is allowed to
//     send or receive until the owner unlocks with the PIN and picks one.

#include <stdint.h>
#include "../NodePrefs.h"

namespace kidmode {

enum EnableErr : uint8_t {
  ENABLE_OK = 0,
  ENABLE_NO_PIN,
  ENABLE_NO_CHANNEL,
};

static constexpr int SECRET_LEN = 32;

// Non-zero 31-bit FNV-1a fingerprint of a 32-byte GroupChannel secret (0 = unset).
// Masked to 31 bits (<= 0x7FFFFFFF) so ConfigSerializer's signed atol() parses
// every value identically on 32-bit ILP32 MCUs (nRF52840/ESP32) and 64-bit hosts.
static inline uint32_t secretHash(const uint8_t secret[SECRET_LEN]) {
  uint32_t h = 2166136261u;
  for (int i = 0; i < SECRET_LEN; i++) {
    h ^= secret[i];
    h *= 16777619u;
  }
  h &= 0x7FFFFFFFu;
  return h ? h : 1u;
}

static inline bool secretMatches(const NodePrefs* p, const uint8_t secret[SECRET_LEN]) {
  return p && p->kid_channel_hash != 0 && p->kid_channel_hash == secretHash(secret);
}

// Same check as screenlock::isSet without pulling Arduino.h / Utils.h into pure tests.
static inline bool hasPin(const NodePrefs* p) {
  if (!p) return false;
  for (uint8_t b : p->lock_screen_password) if (b) return true;
  return false;
}

// Active only when both requested and backed by a non-empty lock PIN.
static inline bool active(const NodePrefs* p) {
  return p && p->kid_mode != 0 && hasPin(p);
}

// Whether enabling kid mode from the UI is valid given whether `kid_channel_idx`
// currently names an existing channel slot.
static inline EnableErr checkEnable(const NodePrefs* p, bool channel_exists) {
  if (!hasPin(p)) return ENABLE_NO_PIN;
  if (p->kid_channel_idx == NodePrefs::NO_CHANNEL || !channel_exists) return ENABLE_NO_CHANNEL;
  return ENABLE_OK;
}

// Allowed channel slot while active, or NO_CHANNEL (fail closed).
static inline uint8_t allowedChannel(const NodePrefs* p, bool channel_exists) {
  if (!active(p)) return NodePrefs::NO_CHANNEL;
  if (p->kid_channel_idx == NodePrefs::NO_CHANNEL || !channel_exists) return NodePrefs::NO_CHANNEL;
  return p->kid_channel_idx;
}

// True when `ch_idx` is allowed to send, receive, notify, or open.
// When kid mode is inactive, every valid slot is allowed.
static inline bool channelAllowed(const NodePrefs* p, int ch_idx, bool allowed_channel_exists) {
  if (!active(p)) return ch_idx >= 0;
  if (ch_idx < 0) return false;
  uint8_t allow = allowedChannel(p, allowed_channel_exists);
  return allow != NodePrefs::NO_CHANNEL && ch_idx == (int)allow;
}

// Direct messages and room servers are disabled while kid mode is active.
static inline bool dmAllowed(const NodePrefs* p) {
  return !active(p);
}

// While kid mode is active, the lock PIN guards leaving kid mode (not waking
// the screen from pocket lock), so the user can wake and text freely without
// knowing the parent PIN.
static inline bool screenUnlockNeedsPin(const NodePrefs* p) {
  return hasPin(p) && !active(p);
}

}  // namespace kidmode
