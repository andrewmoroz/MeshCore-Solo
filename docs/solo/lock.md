# Screen lock

The lock keeps pocket presses from doing anything. It locks the screen only:
messages still arrive, alarms still ring and the phone app still connects.
[SOS](./tools.md#sos), when switched on, also starts from a locked device.

## Locking and unlocking

**Hold Back and press Enter three times** within 3 seconds; the same locks
and unlocks. With a CardKB, **Fn+Esc** does it in one press; on the Cardputer ADV,
which has no Back to hold, **Fn+Backspace**.

**Settings › Display › Lock screen** locks the device whenever the screen
turns off by itself.

The lock screen has the status bar on top and one of two looks, set in
Settings › Display › **Lock clock**:

- **Big**: the time in large digits, the date, and how many messages are
  unread.
- **Compact**: a smaller time with the date beside it, and the Clock page's
  fields as rows below (unread messages too, if no field shows them).

The key that wakes the screen does nothing else, so a glance shows the data.
A key pressed on the lit lock screen brings up the unlock hint at the bottom
for a few seconds; it counts the presses. On e-ink the hint stays up.

> [!NOTE]
> **Wio Tracker L2:** with **Lock screen** on (Settings › Display), waking
> the screen shows a clock card with **slide to unlock**. Settings › Display
> › **Tap to wake** decides whether a tap wakes it or only the top button.

## PIN

**Settings › Display › Lock PIN** adds a PIN to unlocking, asked also right
after power-up.

- Enter on the row opens a number pad. Type the PIN (at least 4 characters),
  confirm, then type it again. The pad's keyboard key switches to letters.
- A wrong PIN shows how many tries are left; after 5 in a row, entry pauses
  for 30 seconds.
- Enter on the row again removes the PIN.

The PIN is stored as a salted hash, never as the PIN itself.

> [!NOTE]
> **Wio Tracker L2:** **Settings › Display › Screen PIN**, digits only (press OK
> to submit 4 to 7 digits; 8 digits submit automatically). With a PIN, the lock
> card comes up every time the screen wakes (in Kid mode, only when **Lock
> screen** is on), and the SD card isn't offered as a USB drive while locked or
> in Kid mode.

## Kid mode

**Settings > Display > Kid mode** keeps all menus and settings visible as
read-only while locking messaging to one channel chosen in **Kid channel**.

- Pick a channel in **Kid channel** and turn **Kid mode** on. If no PIN is set
  yet, the device prompts for one first.
- While active, all other channels, direct messages, and room servers are
  disabled on the device (blocked from opening, sending, receiving, bot
  replies, SOS/live-share alerts, and unread counts; the paired phone app and
  USB console can still connect and administer the device).
- If the chosen channel is later removed or replaced with a different secret,
  Kid mode fails closed and blocks all channels until unlocked with the PIN
  and reassigned.
- Pocket lock still wakes without the PIN so the user can text on the allowed
  channel; turning Kid mode off requires the PIN (5 tries, then a 30-second
  pause).
- In the configurator or console (**Display & power > DISPLAY**), set
  `lock.pin`, pick `lock.kid.channel`, then turn `lock.kid` on (local USB or
  Bluetooth only, refused over remote LoRa CLI; while Kid mode is active,
  remote LoRa CLI is restricted to a minimal read-only diagnostic allowlist).
  Clearing `lock.pin` turns Kid mode off, `lock.kid.channel` cannot be cleared
  to `none` while Kid mode is on, and Solo backups (`tools/solo` and on-device
  SD backup) omit `lock.kid` (like `lock.pin`) while preserving
  `lock.kid.channel` on Kid-off restores and leaving active Kid mode state
  untouched.

## Magnetic cover

A Hall or reed sensor wired to a free pin (`PIN_HALL_SENSOR`, see
[Build flags](./developer/build-flags.md)) locks and blanks the screen when a
magnetic cover closes and unlocks it when it opens (asking for the PIN, if
one is set).
