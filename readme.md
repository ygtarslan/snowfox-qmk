# Snowfox QMK

Independent QMK firmware for the **Kemove Snowfox 61M v1.5**. It supports wired USB, three Bluetooth hosts, per-connection Mac and Windows layouts, RGB lighting, and a battery gauge. The VIA build adds USB configuration for keymaps, macros, lighting, and host preferences.

## Download v0.9.8

| Build | Choose it if you want | Download |
| --- | --- | --- |
| Default | The built-in QMK keymap and controls | [Default firmware](https://github.com/ygtarslan/snowfox-qmk/releases/download/v0.9.8/kemove_snowfox_v1_5_default.bin) |
| VIA | The same built-in layout with VIA remapping and settings over USB | [VIA firmware](https://github.com/ygtarslan/snowfox-qmk/releases/download/v0.9.8/kemove_snowfox_v1_5_via.bin) |

Both builds support USB, Bluetooth, RGB, and the battery gauge. [v0.9.8 release and changelog](https://github.com/ygtarslan/snowfox-qmk/releases/tag/v0.9.8)

## Flash with Fn+B

These are application images for the **Snowfox 61M v1.5 with the OpenKemove USB DFU bootloader already installed**. The tested PCB is marked `TURING_KB61-11U35-48P XGD V1.5` and uses an LPC11U35/401. For a first installation from stock firmware, see the [OpenKemove installation guide](https://github.com/milouk/kemove-dk61-qmk/tree/2b21497be4e643bdd0f4f884d0d765765d4aa2fb).

1. Download your chosen `.bin` and [`sfdfu.py`, the OpenKemove updater](https://github.com/milouk/kemove-dk61-qmk/blob/2b21497be4e643bdd0f4f884d0d765765d4aa2fb/tools/sfdfu.py). Install PyUSB in your Python 3 environment with `python3 -m pip install pyusb` and install the native libusb library (`brew install libusb` on macOS with Homebrew).
2. Connect the keyboard with a **USB data cable**. If you use VIA, save your current layout before updating.
3. Hold **Fn** and tap **B**. The keyboard enters USB update mode as **OpenKemove SFDFU** (`FEED:6969`). On macOS, allow the USB accessory if prompted.
4. Run the updater from the folder containing the script and binary. This example uses VIA. For Default, substitute `kemove_snowfox_v1_5_default.bin`.

   ```sh
   python3 sfdfu.py kemove_snowfox_v1_5_via.bin
   ```

   If PyUSB cannot locate Homebrew’s libusb on macOS, add `--libusb "$(brew --prefix libusb)/lib/libusb-1.0.dylib"` to the updater command.
5. Keep USB connected while the updater writes and verifies the image. After verification it reboots the keyboard into normal USB mode.

### Set up VIA

With the VIA build running over USB, enable the Design tab in VIA and import [the v0.9.8 Snowfox definition](https://raw.githubusercontent.com/ygtarslan/snowfox-qmk/v0.9.8/via-userspace/snowfox-v1.5.json). Open Configure and authorize the Snowfox. [Open VIA](https://usevia.app/)

## Useful shortcuts

- Hold either physical Fn or Caps Lock to access the shared Fn layer. **Fn+Tab** toggles Caps Lock and **Fn+Space** toggles F-row lock.
- Tap **Fn+Z**, **Fn+X**, or **Fn+C** to select a Bluetooth slot. Hold for three seconds to pair. **Fn+E** connects or disconnects the selected slot.
- **Fn+Q** selects Mac and **Fn+W** selects Windows. Set per-connection preferences in VIA under **Connections → OS profiles**.
- Hold **Fn+Right Shift** to show the battery gauge.

## Build

Clone the project and initialize the pinned dependencies needed for this board. Use GNU Make (`gmake` on macOS with Homebrew), the QMK CLI, and `arm-none-eabi-gcc`. The tested toolchain is Arm GCC 13.3.1 with QMK CLI 1.2.0. [Upstream QMK setup](https://docs.qmk.fm/newbs_getting_started)

```sh
git clone https://github.com/ygtarslan/snowfox-qmk.git
cd snowfox-qmk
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

## Upstream

This project builds on QMK commit [`b74d9c19`](https://github.com/qmk/qmk_firmware/commit/b74d9c19d07000d4cb3ebec36ca518b6d1b302df). See the [implementation and hardware validation notes](SNOWFOX.md), [QMK Firmware](https://github.com/qmk/qmk_firmware), [OpenKemove](https://openkemove.github.io/), and [license notices](LICENSE).
