# DeepDeck Ultra

Community-development workspace for custom Arduino firmware on the ESP32-based DeepDeck Ahuyama macropad. This firmware integrates BOOKOO coffee scales, a Spiritello scale bridge and WiiM playback.

| Home control | Action |
| --- | --- |
| 1 | Coffee / Manual Brew |
| 7 | Spiritello Bridge |
| 9 | WiiM |
| Enter | Full menu |

WiiM mode can select one of three saved players and display presets 1–9. Coffee mode offers guided pour-over recipes, brew logs, and three named scale slots.

## Build and test

Use the install and build commands in [Firmware notes](FIRMWARE-NOTES.txt). 

The documented app-only flash command is for a pad with the expanded v26+ partition layout. A stock pad needs partition verification before applying these instructions. Use the USB serial port shown on your machine.

Keep real credentials, firmware binaries built with credentials, and full flash backups out of the repository and issue attachments.

## Upstream references

- [Official DeepDeck Ahuyama firmware](https://github.com/DeepSea-Developments/DeepDeck.Ahuyama.fw)
- [Ahuyama schematics](https://github.com/DeepSea-Developments/DeepDeck.Ahuyama.hw)
- [WiiM HTTP API](https://www.wiimhome.com/pdf/HTTP%20API%20for%20WiiM%20Products.pdf)

See [publication review](PUBLICATION.md) for the remaining licensing decision.

## v38

Adds a nine-key pour progress indicator driven by live scale weight.
The keys fade from 9 to 1 and shift from green to red as you approach
the target. The keypad goes dark while you wait.

## v37

Adds an estimated battery percentage to Home on the Ahuyama board.
The firmware build and battery conversion were checked. The estimate
still needs testing on physical boards.

## Firmware changelog

See [Changelog](CHANGELOG.md) for v38 and later.
