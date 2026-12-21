# Snowfox QMK

Independent QMK firmware for the **Kemove Snowfox 61M v1.5**. It supports wired USB, three Bluetooth hosts, per-connection Mac and Windows layouts, RGB lighting, and a battery gauge. The VIA build adds USB configuration for keymaps, macros, lighting, and host preferences.

I wanted the Snowfox to feel like it had shipped with QMK. That meant thinking through what happens when I switch from a Mac to a Windows PC, reach for arrow keys on a 60% board, or need to check the battery with the backlight off. The shortcuts and status lights are built into the keyboard, so I can use them with VIA closed or over Bluetooth.

## Before you install

Check the PCB revision before flashing. This release targets the **Snowfox 61M v1.5** with an **LPC11U35/401**. The tested board is marked `TURING_KB61-11U35-48P XGD V1.5`. Kemove used the DK61 name for several hardware revisions, so use the PCB marking to confirm yours.

- **Still on Kemove firmware?** Start with [First install from stock](#first-install-from-stock).
- **Already using the v1.5 OpenKemove USB DFU bootloader?** You can update with the case closed. [Update over USB](#flash-with-fnb)

## Download v0.9.8

| Build | Choose it if you want | Download |
| --- | --- | --- |
| Default | The built-in QMK keymap and controls | [Default firmware](https://github.com/ygtarslan/snowfox-qmk/releases/download/v0.9.8/kemove_snowfox_v1_5_default.bin) |
| VIA | The same built-in layout with VIA remapping and settings over USB | [VIA firmware](https://github.com/ygtarslan/snowfox-qmk/releases/download/v0.9.8/kemove_snowfox_v1_5_via.bin) |

Both builds support USB, Bluetooth, RGB, and the battery gauge. [v0.9.8 release and changelog](https://github.com/ygtarslan/snowfox-qmk/releases/tag/v0.9.8)

## First install from stock

1. Open the keyboard, disconnect the battery, and use the PCB's ISP pads to enter LPC USB ISP. The community guide has photos of the pads and the commands for the installer volume. [Community first-install guide](https://github.com/milouk/kemove-dk61-qmk/blob/2b21497be4e643bdd0f4f884d0d765765d4aa2fb/README.md#first-install)
2. Read and verify a backup of the original 64 KiB of MCU flash before writing anything. Keep that device-specific backup for stock recovery. The flash backup covers the loader and application. The MCU EEPROM and Bluetooth radio have separate storage.
3. Build the v1.5 OpenKemove loader following the community guide and verify that it fits in 8 KiB. Assemble the full ISP image using that loader and your chosen Snowfox QMK `.bin` from the download section above. Follow the guide's flash layout and protection-word checks. [Bootloader build instructions](https://github.com/milouk/kemove-dk61-qmk/blob/2b21497be4e643bdd0f4f884d0d765765d4aa2fb/README.md#build)
4. Write the full image through USB ISP, then re-enter ISP and compare the entire readback with the image before booting normally. Check that the keyboard types over USB. If you chose VIA, [load the matching definition](#set-up-via). Future updates can use the installed loader with the case closed.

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

### Set up VIA

1. Connect the keyboard over USB with the VIA build running. Download the matching JSON file. [v0.9.8 Snowfox definition](https://raw.githubusercontent.com/ygtarslan/snowfox-qmk/v0.9.8/via-userspace/snowfox-v1.5.json)
2. In VIA, enable **Show Design tab** in **Settings**, then open **Design** and load the JSON with **Use V2 definitions** turned off. [Open VIA](https://usevia.app/)
3. Open **Configure** and authorize the Snowfox. Use **Connections → OS profiles** to set a layout for USB and each Bluetooth slot. Remaps and macros are stored on the keyboard.

## Why I made the Enhanced Fn layer

I kept the regular typing layout familiar and took more liberties with Fn. I use arrows and editing keys often enough that I wanted them under my right hand, with Caps Lock acting as a left-hand Fn key. I kept the original right-hand Fn key too. The printed legends follow the factory layout, so some shortcuts will take a little relearning.

I grouped shortcuts by what I do with them. Navigation sits around `I J K L`, playback and volume are in two groups of three across the home row, and `Z X C` are the three Bluetooth slots. Pairing takes a longer hold so tapping a slot stays a simple way to switch devices. Mac and Windows share the same Fn shortcuts, while the base layer puts Command next to Space on Mac and uses the familiar modifier order on Windows.

I also wanted the lights to tell me what the keyboard was doing. Hold Fn to see `Q` light up violet for Mac or `W` light up cyan for Windows. The Bluetooth slot key gives connection feedback, and a slow amber pulse on the right Fn key shows that F-row lock is on. Those cues work with decorative RGB switched off.

### Built-in shortcuts in v0.9.8

Hold the physical **Fn** or **Caps Lock** key to use this layer. In the VIA build, you can remap the layer to suit the way you type.

| Function | Keys to press while holding Fn |
| --- | --- |
| Arrows | `I` Up, `J` Left, `K` Down, `L` Right |
| Navigation and editing | `U` / `O` Home / End, `P` / `;` Page Up / Down, `Y` Insert, `Backspace` Forward Delete |
| Function keys | `1` through `=` for F1–F12, `Space` to toggle F-row lock |
| Caps Lock | `Tab` |
| Playback and volume | `A` / `S` / `D` Previous / Play-Pause / Next, `F` / `G` / `H` Mute / Quieter / Louder |
| OS layout and screenshot | `Q` Mac, `W` Windows, `V` area screenshot for the active OS layout |
| Bluetooth | Tap `Z` / `X` / `C` to select slot 1 / 2 / 3, hold for three seconds to pair, `E` to connect or disconnect the selected slot |
| Lighting | Backslash toggles RGB, `[` / `]` adjust brightness, `N` / `M` adjust speed, `,` / `.` change effects |
| Battery and updates | Hold `Right Shift` to see the battery gauge on the number row, tap `B` to enter USB update mode |

For a new Bluetooth pairing, hold the slot shortcut and then select **Kemove61M** in your device's Bluetooth settings. Unplug the USB data cable to test wireless typing. USB takes priority while it has an active data connection.

## Build

Clone the project and initialize the pinned dependencies needed for this board. Use GNU Make (`gmake` on macOS with Homebrew), the QMK CLI, and `arm-none-eabi-gcc`. The tested toolchain is Arm GCC 13.3.1 with QMK CLI 1.2.0. [Upstream QMK setup](https://docs.qmk.fm/newbs_getting_started)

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
