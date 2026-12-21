# Snowfox QMK

Independent QMK firmware for the **Kemove Snowfox 61M v1.5**. It supports wired USB, three Bluetooth hosts, per-connection Mac and Windows layouts, RGB lighting, and a battery gauge. The VIA build adds USB configuration for keymaps, macros, lighting, and host preferences.

I wanted the Snowfox to feel like it had shipped with QMK. That meant thinking through what happens when I switch from a Mac to a Windows PC, reach for arrow keys on a 60% board, or need to check the battery with the backlight off. The shortcuts and status lights are built into the keyboard, so I can use them with VIA closed or over Bluetooth.

## Before you install

Check the PCB revision before flashing. This release targets the **Snowfox 61M v1.5** with an **LPC11U35/401**. The tested board is marked `TURING_KB61-11U35-48P XGD V1.5`. Kemove used the DK61 name for several hardware revisions, so use the PCB marking to confirm yours.

- **Still on Kemove firmware?** Start with [First install from stock](#first-install-from-stock).
- **Already using the v1.5 OpenKemove USB DFU bootloader?** You can update with the case closed. [Update over USB](#flash-with-fnb)

## Downloads

### Stable · v0.9.8

| Build | Choose it if you want | Download |
| --- | --- | --- |
| Default | The built-in QMK keymap and controls | [Default firmware](https://github.com/ygtarslan/snowfox-qmk/releases/download/v0.9.8/kemove_snowfox_v1_5_default.bin) |
| VIA | The same built-in layout with VIA remapping and settings over USB | [VIA firmware](https://github.com/ygtarslan/snowfox-qmk/releases/download/v0.9.8/kemove_snowfox_v1_5_via.bin) |

Both builds support USB, Bluetooth, RGB, and the battery gauge. [v0.9.8 release and changelog](https://github.com/ygtarslan/snowfox-qmk/releases/tag/v0.9.8)

### Release candidate · v0.10.0-rc.1

The VIA build matches the full application readback from my keyboard. Both binaries passed the offline checks. The new lighting cues, the full host-switching and wake matrix, and VIA settings restore still have hardware checks open. The RC reports USB device version 0.9.8.

| Build | Download |
| --- | --- |
| Default | [RC Default firmware](https://github.com/ygtarslan/snowfox-qmk/releases/download/v0.10.0-rc.1/kemove_snowfox_v1_5_default.bin) |
| VIA | [RC VIA firmware](https://github.com/ygtarslan/snowfox-qmk/releases/download/v0.10.0-rc.1/kemove_snowfox_v1_5_via.bin) · [Matching VIA JSON](https://github.com/ygtarslan/snowfox-qmk/releases/download/v0.10.0-rc.1/snowfox-v1.5.json) |

[Prerelease notes and SHA-256 checksums](https://github.com/ygtarslan/snowfox-qmk/releases/tag/v0.10.0-rc.1)

## First install from stock

1. Open the keyboard, disconnect the battery, and use the PCB's ISP pads to enter LPC USB ISP. The community guide has photos of the pads and the commands for the installer volume. [Community first-install guide](https://github.com/milouk/kemove-dk61-qmk/blob/2b21497be4e643bdd0f4f884d0d765765d4aa2fb/README.md#first-install)
2. Read and verify a backup of the original 64 KiB of MCU flash before writing anything. Keep that device-specific backup for stock recovery. The flash backup covers the loader and application. The MCU EEPROM and Bluetooth radio have separate storage.
3. Build the v1.5 OpenKemove loader following the community guide and verify that it fits in 8 KiB. Assemble the full ISP image using that loader and your chosen Snowfox QMK `.bin` from the download section above. Follow the guide's flash layout and protection-word checks. [Bootloader build instructions](https://github.com/milouk/kemove-dk61-qmk/blob/2b21497be4e643bdd0f4f884d0d765765d4aa2fb/README.md#build)
4. Write the full image through USB ISP, then re-enter ISP and compare the entire readback with the image before booting normally. Check that the keyboard types over USB. If you chose VIA, [load the matching definition](#via-setup). Future updates can use the installed loader with the case closed.

## Flash with Fn+B

Use this procedure with the v1.5 OpenKemove USB DFU bootloader already installed.

1. Download your chosen `.bin` and put it in the same folder as the updater script. Install PyUSB in your Python 3 environment with `python3 -m pip install pyusb` and install the native libusb library (`brew install libusb` on macOS with Homebrew). [Download `sfdfu.py`](https://raw.githubusercontent.com/milouk/kemove-dk61-qmk/2b21497be4e643bdd0f4f884d0d765765d4aa2fb/tools/sfdfu.py)
2. Connect the keyboard with a **USB data cable**. If you use VIA, export your current layout from **Save + Load** before updating.
3. On Snowfox QMK's built-in layout, hold **Fn** and tap **B**. The keyboard enters USB update mode as **OpenKemove SFDFU** (`FEED:6969`). On macOS, allow the USB accessory if prompted. If the shortcut is unavailable, hold **Esc** while reconnecting USB from a fully powered-off state. Switch off battery power first so the loader runs at startup.
4. Run the updater from the folder containing the script and binary. This example uses VIA. For Default, substitute `kemove_snowfox_v1_5_default.bin`.

   ```sh
   python3 sfdfu.py kemove_snowfox_v1_5_via.bin
   ```

   If PyUSB cannot locate Homebrew’s libusb on macOS, add `--libusb "$(brew --prefix libusb)/lib/libusb-1.0.dylib"` to the updater command.
5. Keep USB connected while the updater writes and verifies the image. After it reboots into normal USB mode, check that you can type over USB. If you chose the VIA build, open VIA and check your saved layout.

## Features

The Default build has a fixed Enhanced keymap. The VIA build lets you change all four layers and save macros on the keyboard. Both builds work over USB and Bluetooth with VIA closed.

### VIA setup

1. Plug in with a USB data cable and open VIA in a browser with WebHID support, such as desktop Chrome or Edge. [Open VIA](https://usevia.app/)
2. In **Settings**, turn on **Show Design tab**. Under **Design**, leave **Use V2 definitions** off and load the JSON that matches your firmware. [RC definition](https://github.com/ygtarslan/snowfox-qmk/releases/download/v0.10.0-rc.1/snowfox-v1.5.json) · [v0.9.8 definition](https://raw.githubusercontent.com/ygtarslan/snowfox-qmk/v0.9.8/via-userspace/snowfox-v1.5.json)
3. Open **Configure** and authorize **Snowfox 61M**. This port uses a local definition. Some older Kemove firmware shares its USB ID, so check which firmware is installed if the layout or menus look wrong.

| Where in Configure | What you can change |
| --- | --- |
| **Keymap** | Layers 0 and 1 are the Windows and Mac base layouts, 2 is the shared Fn layer, and 3 is F-row lock. Snowfox-specific keycodes include Bluetooth slots, layouts, battery, screenshot, reset and update. |
| **Macros** | Edit macros and assign them to keys. The macro text is stored on the keyboard. |
| **Save + Load** | Export your layout before updating or replacing Fn bindings. Keep the export private if it contains macros. Record lighting and connection options separately and keep Bluetooth pairings on the host. |
| **Keyboard → Fn Layout** (RC) | See **Classic**, **Enhanced** or **Custom**. Both Apply buttons replace the entire Fn layer, including your Fn edits. Release all keys first. Your base layers, F-row layer and macros stay in place. |
| **Connections → USB** | Use **Rollover** in v0.9.8 or **Key rollover** in the RC. Choose **6-key compatibility** or **N-key rollover** for USB. Bluetooth uses six-key rollover. |
| **Connections → Bluetooth** | See link status and choose one of the three slots under **Host slot** in v0.9.8 or **Bluetooth slot** in the RC. Selecting a slot attempts to connect. |
| **Connections → Bluetooth** (v0.9.8) or **Bluetooth actions** (RC) | Pair, connect or disconnect the selected slot. Disconnect pauses automatic reconnect until you select or connect a slot again. |
| **Connections → OS profiles** (v0.9.8) or **Mac / Windows layouts** (RC) | Choose Mac or Windows independently for USB and each Bluetooth slot. **Remember USB layout** recalls the last USB layout. **Keep current layout** leaves the active layout in place when that Bluetooth slot connects. |
| **Lighting → RGB Matrix** (v0.9.8) or **Backlight** (RC) | Set brightness, effect, speed and color. The 17 effects include solid color, breathing, rainbow, heatmap and reactive modes. The color control applies to the effect as a whole. |
| **Power → Battery** | Set **RGB idle timeout** (v0.9.8) or **Backlight idle timeout** (RC) to Off, 1, 3, 5 or 10 minutes. The default is three minutes. The timer blanks decorative RGB on battery when idle, and typing brings it back. |

### Classic and Enhanced Fn

v0.9.8 ships with Enhanced. The RC adds Classic as a VIA preset and as a separate build target.

With either built-in layout, hold the right-hand **Fn** or the physical **Caps Lock** key to reach the Fn layer. Both layouts share the same Mac and Windows base maps. On the Mac layout, Command sits next to Space.

**Classic** follows the factory-style shortcuts. On the RC VIA build, a fresh installation with erased settings or a completed factory reset starts in Classic. An upgrade keeps saved Fn bindings. VIA's keymap-only reset restores the compiled Enhanced keymap and leaves macros and board settings in place.

**Enhanced** puts arrows under `I J K L` and media keys across the home row. It's the fixed layout in the Default build. There is also a buildable `:classic` keymap for a fixed Classic layout.

| Function | Classic with Fn held | Enhanced with Fn held |
| --- | --- | --- |
| Arrows | Slash Up, right Alt Left, Menu Down, right Ctrl Right | `I J K L` or the Classic arrow positions |
| Home / End, Page Up / Down | `K` / `,`, `L` / `.` | `U` / `O`, `P` / `;` |
| Insert / Delete, grave | `J` / `M`, `Esc` | `Y` / Backspace, `Esc` |
| F1–F12 and F-row lock | `1` through `=`, Space to toggle lock | Same |
| Previous / Play-Pause / Next | `S` / `A` / `D` | `A` / `S` / `D` |
| Mute / Quieter / Louder | `F` / `G` / `H` | Same |
| OS layout and screenshot | Set the layout in VIA | `Q` Mac, `W` Windows, `V` area screenshot for the active layout |
| Other shortcuts | `U` Print Screen, `I` Scroll Lock, `O` Pause, left Win toggles GUI lock | `Tab` toggles Caps Lock |
| Bluetooth | `Z` / `X` / `C` | Same, plus `E` to connect or disconnect |
| RGB toggle and brightness | Backspace, `P` / `[` | Backslash, `[` / `]` |
| RGB speed, effect and hue | `;` / `'` for speed, Backslash for next effect, Caps Lock for hue | `N` / `M` for speed, `,` / `.` for effects, `'` for hue |
| Battery and update | Right Shift for the gauge, `B` for USB update mode | Same |
| Factory reset | Hold `Tab` for three seconds, then release it with Fn still held | Same using `R` |

### USB and Bluetooth

Tap **Fn+Z**, **Fn+X** or **Fn+C** to connect to a saved host. To pair, hold the shortcut for three seconds, release it, then choose **Kemove61M** in the host's Bluetooth settings. Unplug the USB data cable to use Bluetooth. USB takes priority while it has an active data connection.

### What the lights mean

Status lights can appear with the decorative backlight switched off. When a cue clears, the key returns to the running effect or goes dark if the effect is off.

| Where | What you'll see |
| --- | --- |
| `Q` or `W` while holding Fn | Violet for the Mac layout or cyan for Windows. A profile change can also briefly tint the keyboard. |
| Physical Caps Lock | Steady red when the active host reports Caps Lock on. |
| Right-hand Fn | Slow amber pulse while F-row lock is on. |
| `Z`, `X` or `C` | Blue breathing while connecting, lighter and faster blue while pairing, a brief green confirmation, red on failure, or steady orange while Fn is held and the slot is disconnected. On the RC, unattended automatic reconnects keep the slot dark after ten seconds without typing. Holding Fn brings the current cue back while it is active. |
| Tab row | A red sweep runs from Tab to Backslash and back when a USB data connection becomes active. |
| `1` through `0` | Hold Fn first, then hold Right Shift. On the RC, a dim white breath on `1` means the gauge is waiting for a reading. Steady white on `1` and `0` means the reading is unavailable. The estimate fills up to ten bars, red at 1–2, yellow at 3–6 and green at 7–10. Over USB, a highlight can glide through the estimated range. Release either key to dismiss it. |
| `1` during normal use | One red pulse at a two-bar estimate or two pulses at one bar. The warning waits for recent typing and yields to the gauge and connection cues. |

The battery gauge estimates charge from voltage. Its bars and warnings give an indication of charge, and the board's hardware handles charging and protection.

## Security and privacy

**Keystrokes and settings.** The QMK application sends key reports to the active USB host or through the factory Bluetooth radio. It has no account, cloud service, telemetry or persistent keystroke log. Keymaps, user-entered macros, lighting and connection preferences are stored on the keyboard. Use macros for shortcuts and text you are comfortable storing on the device. Reactive lighting uses recent key activity on the keyboard.

**VIA access.** The VIA build exposes keymaps, macros and device settings to a wired host through USB Raw HID. A site you authorize through WebHID can use that interface. Firmware has no separate password or approval step for VIA changes. The Default build omits the VIA interface. The loader still accepts updates over USB. VIA's website and the host OS have their own privacy and permission settings. [WebHID permissions](https://developer.chrome.com/docs/capabilities/hid) · [QMK Raw HID](https://docs.qmk.fm/features/rawhid)

**Bluetooth.** This project controls the factory module for slot selection and pairing and passes it the key reports for wireless typing. The module runs its original firmware and keeps the pairing records. Its firmware and over-the-air security have not been independently verified by this project.

**Updates and recovery.** The OpenKemove USB loader is a separate project. It accepts unsigned application images, so use update mode on a trusted USB host. A matching build hash or flash readback verifies the bytes against a reference image. The loader provides no secure boot or firmware signature check. Its USB update code has known input-validation gaps and should be treated as legacy code. Application readback and rollback cover the application flash only. EEPROM settings and Bluetooth bonds live separately. [RC EEPROM fault recovery](https://github.com/ygtarslan/snowfox-qmk/blob/v0.10.0-rc.1/SNOWFOX.md#recovery-from-an-eeprom-io-error)

## Build

Clone the project and initialize the pinned dependencies. The commands below build v0.9.8. For the RC, check out `v0.10.0-rc.1` in the same step. Use GNU Make (`gmake` on macOS with Homebrew), the QMK CLI, and `arm-none-eabi-gcc`. The tested toolchain is Arm GCC 13.3.1 with QMK CLI 1.2.0. [Upstream QMK setup](https://docs.qmk.fm/newbs_getting_started)

```sh
git clone https://github.com/ygtarslan/snowfox-qmk.git
cd snowfox-qmk
git switch --detach v0.9.8
git submodule update --init lib/chibios lib/chibios-contrib lib/lufa lib/printf
```

From a fresh checkout, apply the two LPC patches to the pinned ChibiOS-Contrib checkout once.

```sh
git -C lib/chibios-contrib apply ../../tools/snowfox/lpc11uxx-usb.patch
git -C lib/chibios-contrib apply ../../tools/snowfox/lpc11uxx-serial-notify.patch
make -j4 SKIP_GIT=yes kemove/snowfox/v1_5:default
make -j4 SKIP_GIT=yes QMK_USERSPACE=via-userspace kemove/snowfox/v1_5:via
python3 tools/snowfox/check_image.py .build/kemove_snowfox_v1_5_via.elf \
    .build/kemove_snowfox_v1_5_via.bin --via
```

## Thanks

Huge thanks to **OpenKemove** for the early QMK work on these boards and the USB DFU bootloader that makes closed-case updates possible. Thanks also to **milouk** for documenting the v1.5 hardware and first install, and for writing the `sfdfu.py` updater. [OpenKemove](https://openkemove.github.io/), [OpenKemove USB DFU bootloader](https://github.com/OpenKemove/kemove_lpc_dfu), [milouk's DK61 port](https://github.com/milouk/kemove-dk61-qmk)

And a big thank-you to the **QMK Firmware** contributors. QMK is the foundation of this port, from the keymaps and layers to the keyboard, RGB, and VIA support. This project starts from upstream QMK commit `b74d9c19`. [QMK Firmware](https://github.com/qmk/qmk_firmware), [Upstream base commit](https://github.com/qmk/qmk_firmware/commit/b74d9c19d07000d4cb3ebec36ca518b6d1b302df)

[Implementation and hardware validation notes](SNOWFOX.md) · [License notices](LICENSE)
