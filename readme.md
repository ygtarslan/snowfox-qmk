# Snowfox QMK

Independent QMK firmware for the **Kemove Snowfox 61M v1.5**. The tested board is marked `TURING_KB61-11U35-48P XGD V1.5`, uses an NXP LPC11U35/401, and enumerates over USB as `1EA7:9005`. Other DK61 revisions use different hardware.

The firmware supports USB and three Bluetooth hosts, Mac and Windows layouts per connection, a shared Fn layer, RGB Matrix, a number-row battery gauge, and VIA configuration. The application uses the existing OpenKemove USB DFU bootloader. See [the implementation and validation notes](SNOWFOX.md) for tested behavior and known limits.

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

The `via` build adds USB configuration for keymaps, macros, lighting, and host preferences. Import the [Snowfox VIA definition](via-userspace/snowfox-v1.5.json) in VIA’s Design tab, then authorize the wired keyboard. [VIA](https://usevia.app/)

## Update and use

These builds are application images for a v1.5 Snowfox **with the OpenKemove bootloader already installed**. Check the PCB and loader before updating. Back up the current VIA settings, connect USB, and press Fn+B to enter update mode. Use the community updater for application-only DFU and verify the flash readback before resetting. The updater uses PyUSB and libusb. The OpenKemove loader also checks Esc at a true cold start. [OpenKemove updater and first-install documentation](https://github.com/milouk/kemove-dk61-qmk/tree/2b21497be4e643bdd0f4f884d0d765765d4aa2fb)

- Hold either physical Fn or Caps Lock to access the shared Fn layer. Fn+Tab toggles Caps Lock and Fn+Space toggles F-row lock.
- Tap Fn+Z, X, or C to select a Bluetooth slot. Hold for three seconds to pair. Fn+E connects or disconnects the selected slot.
- Fn+Q selects Mac and Fn+W selects Windows. Set per-connection preferences in VIA under **Connections → OS profiles**.
- Hold Fn+Right Shift for the battery estimate. The number row shows a steady bar on battery and a sweep over USB. A sustained near-full voltage plateau replaces the sweep with ten steady green keys.
- Connecting to a USB data host plays one red sweep from Tab to Backslash and back.

## Upstream

The project preserves QMK history through upstream commit [`b74d9c19`](https://github.com/qmk/qmk_firmware/commit/b74d9c19d07000d4cb3ebec36ca518b6d1b302df). See [QMK Firmware](https://github.com/qmk/qmk_firmware), [OpenKemove](https://openkemove.github.io/), and [license notices](LICENSE).
