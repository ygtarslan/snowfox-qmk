# Snowfox 61M v1.5 recovery

For the independent QMK port. The application occupies `0x2000`-`0xFFFF`; the
OpenKemove loader sits below it and is never written by these steps. Settings,
keymaps and macros live in MCU EEPROM `0x800`-`0xFBF`, and Bluetooth bonds live
in the radio module. Neither is part of the application image.

## Enter update mode (`FEED:6969`)

Try these in order:

1. Hold Fn, hold B for one second until it blinks, release B. Builds up to
   v0.10.0-rc.1 enter on a tap.
2. Switch the battery off, unplug, hold Esc, plug USB in.
3. After an EEPROM I/O fault only: with USB connected to an awake computer,
   release every key, then hold Esc+B for two seconds.

If the keyboard is dark and `FEED:6969` is present, it is waiting in the loader.
It is not damaged. To leave without updating, switch the battery off and unplug.

## Write an application image

Use `sfdfu.py` as described in the [README](../../readme.md#flash-with-fnb),
with a build of your target keymap. Keep the previous image for rollback.

## Rollback images

| Release | VIA BIN SHA-256 | Source |
| --- | --- | --- |
| v1.0.0 | `45853aa5508e23d1169e5b7d52051dac74bf47ae34ab0a26131b5722c2257dec` | tag `v1.0.0` |
| v0.10.0-rc.1 | `152f555231f5bf010dab4439afb29cc04897531ba6b2a6b86c9220e7a30e01a1` | tag `v0.10.0-rc.1` |
| v0.9.8 | `539556186ff37b0ab79a96540b2d094efd800af4f66b0bb4dc575249fc63bbfc` | tag `v0.9.8` |

Rollback replaces the application only. Saved settings stay, and older images
ignore settings added later. Export your VIA layout before changing builds.
