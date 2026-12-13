# Kemove Snowfox 61M v1.5

ANSI 60% wired and Bluetooth port for the `TURING_KB61-11U35-48P XGD V1.5` board with an LPC11U35/401. The stock USB ID is `1EA7:9005`. The application targets the installed OpenKemove USB DFU bootloader and links at `0x2000`.

- **Default build** `make kemove/snowfox/v1_5:default`
- **VIA build** `make QMK_USERSPACE=via-userspace kemove/snowfox/v1_5:via`
- **Bootloader** Hold Fn and tap B in the default keymap. The existing loader also checks Esc at startup.

The right-hand Fn and physical Caps Lock keys both activate the shared Fn layer. The Fn layer provides F1–F12, media controls, navigation, and the bootloader shortcut. The VIA build shares the same layout and uses onboard EEPROM for remaps and macros. Load the [VIA definition](../../../../via-userspace/snowfox-v1.5.json) in the Design tab for local testing.
