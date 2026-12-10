# Firmware changelog

## v41 — Optional piezo feedback

- Add a short piezo beep for detected keypad and left-knob presses.
- Play a higher, longer piezo tone when a guided pour reaches its target. See the firmware notes for wiring.

## v40 — Responsive menu navigation

- Reduce Back and Enter debounce from 25 ms to 12 ms.
- Discover Bluetooth scales in the background and defer pairing while the main menu is open.

## v39 — Home clock and shortcuts

- Show Eastern time and battery percentage on Home. Sync the clock using saved WiiM Wi-Fi at startup and in WiiM mode, and show `--:--` until synced.
- Add direct shortcuts for Recipes and Scale Setup alongside Coffee, Spiritello Bridge, and WiiM. Enter still opens the full menu.

## v38 — Pour progress lights

- Light keys 1–9 at the start of each guided pour, then fade them from 9 to 1 while changing from green through yellow to red as the target approaches.
- Turn off the keypad lights at the target during the wait or final drawdown.
