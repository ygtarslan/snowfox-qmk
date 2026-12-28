# Snowfox 61M v1.5 independent QMK port

The goal is a Snowfox that feels as though it shipped with QMK and VIA. The stock key layout should feel familiar, and VIA edits should persist across ordinary USB reconnects and compatible firmware updates.

The wired milestone starts from upstream QMK commit `b74d9c19d07000d4cb3ebec36ca518b6d1b302df` and its pinned ChibiOS, ChibiOS-Contrib, LUFA and printf dependencies. The board uses QMK's keyboard and VIA stacks, with a board-specific scanner, LPC11U35 EEPROM driver and OpenKemove bootloader handoff. The switch positions and pin map are the hardware data for the confirmed v1.5 board. The VIA build and [local definition](via-userspace/snowfox-v1.5.json) live in QMK External Userspace.

The wired base provides USB typing, the ANSI 61-key layout, the Fn layer, media keys, VIA remaps and macros. The local VIA definition requires one import in the Design tab.

## First hardware run

On 2026-12-13, holding Esc while reconnecting the assembled keyboard entered OpenKemove USB DFU. The v0.1.0 image matched its full flash readback but stalled before USB enumeration. The default ChibiOS scheduler selected a free-running timer, while the LPC11Uxx system timer driver only implements periodic SysTick. The USB startup delay never completed. The Esc procedure recovered DFU, and the previous application and all eight VIA layers were restored and verified.

The v0.1.1 image selects periodic SysTick and the image check verifies that handler in the vector table. Its full application readback matched. macOS registered the wired keyboard and the VIA interface. The owner typed a test message over USB. VIA reported four layers and 16 macro slots, and the physical Fn+B shortcut entered DFU. A temporary remap on an unused layer survived the reboot from DFU. Its original value was restored and read back.

## Wired RGB v0.2.0

The SLED1734x driver programs the two chips from the PCB channel map, sends changed PWM ranges, and lowers the LED sink current at reduced brightness. It disables the drivers after a second of darkness and during USB suspend. Fn indicators follow QMK momentary and layer-tap keys and use the live VIA bindings. Caps Lock has an amber indicator. The indicator keys work with the main lighting switched off.

The v0.2.0 application readback matched. macOS registered the keyboard and VIA. All four VIA layers, layout options and macros matched the pre-flash state. VIA round-trips passed for all 18 effect choices, including Off, and for brightness, speed and color. The lighting menu in the [updated definition](via-userspace/snowfox-v1.5.json) was generated from the compiled QMK effect order. The owner confirmed the blue backlight and that only shortcut keys lit when holding Fn. Coil noise and USB suspend still need comparison on the keyboard.

The v0.2.0 defaults used Fn+Q to toggle the lights, Fn+W/E for effect selection and Fn+T/Y for brightness. v0.3.5 moves these actions to the factory positions.

## Battery diagnostics v0.2.1

The wired diagnostics collect eight conversions from the v1.5 battery-sense input and report the raw average, minimum and maximum, conversion count and USB VBUS status. The ADC powers up only for a diagnostic request. A failed conversion is represented separately from a successful zero count. The [USB reader](tools/snowfox/read_battery.py) uses the same Python HIDAPI environment as the existing VIA tools. Use raw readings under known conditions before deriving a percentage.

The v0.2.1 application readback matched and the VIA keymap, layout options, macros and RGB settings were verified after reboot. With USB VBUS present and the keyboard's power switch off, the first reading was 970 counts. Subsequent requests returned zero with eight completed conversions per request, both at the normal RGB setting and with the main lighting switched off. After the owner turned the keyboard on with USB still connected, repeated requests averaged 579–582 counts, each with eight completed conversions. This establishes that the switch changed the usable reading under USB power. The test did not establish the voltage-to-charge relationship.

## Unplugged battery capture v0.3.4

The v0.3.3 wired baseline on 2026-12-13 started at 1004 counts, then settled at 591–595 counts across nine requests. Each request completed all eight conversions. The first reading and the wired range are both raw diagnostics.

Arm a capture over VIA just before unplugging the keyboard. Leave its power switch on and use it normally. The capture starts when USB data goes inactive, waits six seconds, then discards a warm-up batch. Sampling begins a second later. The capture logs up to 16 batches, with elapsed time, the raw average and range, valid conversion count and the configured RGB brightness. USB reconnect ends the capture. The samples are stored in RAM until the next capture or reset.

For a quick check, run the [USB reader](tools/snowfox/read_battery.py) with `--arm --interval 5`, unplug for about 30 seconds, then reconnect USB and run it with `--capture` to export CSV. For longer sessions, choose an interval between 5 and 3600 seconds. A capture started after a normal full charge and subsequent captures during routine use will show which raw levels are reproducible before choosing gauge thresholds.

The v0.3.4 application readback matched. USB, VIA settings and Bluetooth input were verified. The first unplugged capture contained nine samples at an RGB brightness setting of 80, from 7 to 47 seconds after detaching USB. The raw average settled from 574 to 571 counts with all eight conversions valid in every sample. Immediately after reconnecting USB, three wired requests returned 592 counts. The battery charge level at the time of this test was unknown. The capture establishes how much the ADC reading changes with USB attached on this unit under these conditions.

## Bluetooth v0.3.0

The independent driver uses the factory radio and gives USB priority when a data cable is connected. The default Fn+Z, Fn+X and Fn+C shortcuts select hosts 1–3. Hold a shortcut for at least 1.5 seconds and release to enter pairing mode for that host. VIA also exposes host selection, pairing and link status.

The application readback matched. The VIA keymap, layout options, macros and RGB settings matched the pre-flash state. macOS still had the existing `Kemove61M` pairing. After a pairing request from VIA and a connection from Bluetooth Settings, macOS registered `Kemove61M` as a Bluetooth keyboard. It stayed registered when USB was unplugged, but the owner could not type over Bluetooth in this test.

## Bluetooth event parsing v0.3.1

The parser accepts four-digit, zero-padded event values used by the factory radio. VIA request `08 00 33` exposes the last parsed event, the USB power and output-selection state, and counts of UART bytes and keyboard reports for troubleshooting.

The application readback matched and the VIA keymap, layout options, macros and RGB settings were verified after reboot. VIA reported event `0x04` and a connected radio using the existing Mac pairing.

After a cold start on battery, macOS registered the Bluetooth keyboard using the saved pairing. The owner's keystrokes did not reach macOS. After USB was restored, VIA reported a connected radio and zero keyboard reports passed to the Bluetooth driver. The backlight was also dark during the battery test.

## USB power detection v0.3.2

The board setup biases the USB VBUS sense input low when the cable is absent. VIA diagnostics record whether VBUS has been observed as present or absent since boot.

The application readback matched. macOS registered the wired keyboard and VIA interface. The VIA keymap, layout options, macros and RGB settings matched the pre-flash state.

Wireless typing still failed. After the unplug and replug test, VIA reported the radio connected, zero Bluetooth keyboard reports and only the VBUS-present state observed.

## USB data handoff v0.3.3

Auto mode follows QMK's active USB data state for Bluetooth selection and reconnect. A connected Bluetooth link can also restore the LEDs when the USB driver is suspended. The v0.3.3 application readback matched. The VIA keymap, layout options, macros and RGB settings matched after reboot.

After USB was unplugged, the owner confirmed wireless typing and media keys. macOS listed `Kemove61M` as a Bluetooth keyboard, and a separate USB registry check showed no wired Snowfox.

## Factory Fn baseline v0.3.5

The shared Fn layer follows the original wired and Bluetooth Snowfox reference layout. QMK keycodes implement F1–F12, media, navigation, Print Screen, Scroll Lock, Pause, RGB controls, and GUI lock. Fn+Space toggles an F-row layer. Fn+Tab resets settings when Tab is released after three seconds with Fn still held. Fn+B remains the closed-case USB update shortcut.

Fn+Q/W/E/R/T are reserved for profiles, Fn+Right Shift for the battery gauge, and Fn+`]` for the factory custom-lighting function. Standard QMK effects advance with Fn+Backslash. Profile 1 for Mac and Profile 2 for Windows will build on this shared layer.

The upgrade keeps the four-layer VIA layout and replaces only Fn bindings that match earlier shipped defaults. It adds the F-row lock only if the corresponding VIA layer has no live bindings. The migration records its progress so it can finish an interrupted keycode write on the next boot. Existing base keys, user remaps, macros, layout options and RGB settings are preserved.

The v0.3.5 flash readback matched. The first boot required a USB replug for macOS to open the keyboard and VIA interfaces. The live keymap matched all 25 expected Fn changes and the 12 F-row lock entries. The base and spare layers, macros, layout options and RGB settings matched the pre-flash backup. Battery diagnostics still responded.

VIA reported the expected RGB off/on changes from Fn+Backspace and brightness decreasing and increasing from Fn+P and Fn+`[`. The physical reset action was covered by a host test that verified the hold and release rules.

## Fn highlight brightness v0.3.6

The Fn highlights previously stayed at the same level whenever the RGB brightness was 80 or higher. Their output now scales across the full brightness range with the same maximum intensity. An offline test verified that every 16-point dimming step changes the highlight and that brightness zero turns it off. With the backlight switched off, the Fn indicators still use their separate low level.

The v0.3.6 flash readback matched. USB and VIA registered after reboot, and all four layers, layout options, macros and RGB settings matched the pre-flash state. VIA recorded the first dimming step from 255 to 239, and the owner confirmed the Fn highlights looked right.

## Bluetooth host controls v0.4.0

Tap Fn+Z, Fn+X or Fn+C to select and connect to host 1, 2 or 3. Hold the same shortcut for three seconds to pair. The pairing request starts at the end of the hold. Fn+V connects or disconnects the selected host, and a manual disconnect pauses automatic reconnect until a host is selected or connected again. The selected slot and pause state survive a restart. In Auto mode, a connected USB data cable still wins for typing. The VIA Bluetooth menu exposes the same host selection, pairing, connection and disconnect operations.

The selected slot has a brief status light, including with the backlight switched off. Hold Fn to see the selected slot during ordinary use.

| Slot light | Meaning |
| --- | --- |
| Slow blue blink | Switching hosts or connecting |
| Fast cyan blink | The radio has started pairing |
| Brief green | The radio confirmed a connection |
| Brief amber | Bluetooth was disconnected manually |
| Brief red | The attempt failed or the radio did not acknowledge a host change |

The handoff releases the old host's keys before sending a disconnect command. The new host stays blocked until the radio confirms the selection and reports a connected link. A missed acknowledgment disables automatic handoff until the user retries. Upgrades add Fn+V only where it was transparent in the prior layout.

On v0.4.0, hardware confirmed disconnect, paused reconnect, resume and selection of the alternate slot. Switching back while that slot was still paging showed that the radio sent `OK` without a link-down event. Host 1 reconnected after a retry. v0.4.1 accepts this acknowledgment while paging and still waits for a link-down event whenever the radio has reported an established connection.

On v0.4.1 a settled Mac link switched to Host 2 and back successfully. An immediate switch following a fresh connection could still miss a disconnect event. v0.4.2 gives the UART application time to settle on boot, retries an unacknowledged slot or disconnect command once, and applies the [LPC UART notification fix](tools/snowfox/lpc11uxx-serial-notify.patch) so the serial interrupt sees a complete queued packet.

On v0.4.2 the full flash readback and all VIA settings matched. The Mac link disconnected, remained paused, and resumed. Immediately after reconnecting, the radio switched from Host 1 to Host 2 and back to the saved Host 1 pairing while USB typing stayed selected. Holding Fn+X started pairing on Host 2. With USB unplugged, the owner confirmed typing on the second device and switching back to the Mac with Fn+Z. macOS registered the Bluetooth keyboard without a USB Snowfox present.

## Full-range indicator brightness v0.4.3

At VIA brightness 255, the main backlight already requests the documented factory current register `0x99` on both drivers and full PWM for a saturated solid color. The Fn, Caps Lock and Bluetooth indicators previously limited their brightest channel to 80 out of 255. They now follow the configured brightness through the full range. The low indicator level still applies when the backlight is switched off.

VIA request `08 00 40` followed by a layout LED index reads both chips' current and display registers without changing them. The reply also includes the last RGB PWM values sent for that LED. The SLED17341 does not support live frame-register reads while lit, so the PWM values come from the firmware's transmitted-frame buffer.

The v0.4.3 flash readback and saved VIA settings matched. At brightness 255 the transmitted PWM was `(255, 18, 0)` with the normal red backlight, `(63, 170, 255)` on a highlighted Fn key, and `(0, 170, 255)` on the selected Bluetooth host key. The driver requested `0x99` for both chips. The function-register read attempts returned zero on both chips, so this test establishes the outgoing values and does not establish a hardware register readback or a measured light level.

## Independent Bluetooth status brightness v0.4.4

Each lit phase of the Z, X and C Bluetooth status lights uses full brightness, including when RGB is off or set to zero. The connection, pairing and selection cues keep their existing timing. The driver applies factory current `0x99` on the chip with the lit indicator and adjusts PWM on its other keys to preserve their brightness.

The regular Fn highlights follow the main RGB brightness and go dark when RGB is off.

After installing v0.4.4, the full application flash readback matched. With Fn held, the selected host key transmitted `(0, 170, 255)` and requested `0x99` at backlight brightness 255, 64 and 0, and with RGB switched off. The highlighted `1` key transmitted `(63, 170, 255)` at brightness 255, `(16, 42, 64)` at 64 and `(0, 0, 0)` in both dark cases. The pre-flash active effect and color were reapplied through VIA without an EEPROM save.

## Live RGB preview with Fn v0.4.5

The main RGB effect stays visible while Fn is held, so brightness, color and effect changes can be previewed as they happen. The Caps Lock indicator stays visible when Caps Lock is on. The selected Bluetooth host key and Bluetooth status cues still use full brightness independently of the RGB settings.

After the v0.4.5 flash readback matched, VIA diagnostics confirmed that the main RGB frame switched from solid red to solid green, dimmed, and turned off with Fn held. The selected Bluetooth host key kept the same full-brightness cyan output. The original lighting settings were restored after the test.

## Independent Caps Lock brightness v0.4.6

The amber Caps Lock indicator uses full brightness whenever Caps Lock is on, including with RGB switched off or set to zero. Caps Lock and Bluetooth status can light simultaneously, while the other keys follow the configured RGB effect and brightness.

After the v0.4.6 flash readback matched, VIA diagnostics on the connected Snowfox showed Caps Lock at `(255, 85, 0)` and the selected Bluetooth host key at `(0, 170, 255)` simultaneously. Both requested factory current `0x99` at RGB brightness 255, 64 and 0, and with RGB switched off. The pre-flash RGB settings were restored.

In v0.4.7, the Caps Lock indicator uses pure red `(255, 0, 0)`. After the flash readback matched, VIA diagnostics confirmed that output with RGB dimmed and switched off. The pre-flash RGB settings were restored.

## Number-row battery gauge v0.4.8

The first gauge displayed the estimated charge level on `1` through `0` for three seconds, including with RGB switched off. A red `1` indicates the lowest step. The upgrade populates the reserved shortcut when its previous binding was disabled or transparent. The VIA definition also exposes the gauge as a custom keycode.

The first estimate maps the v1.5 reference range of 546–640 raw counts to ten steps. On battery power, the gauge discards a warm-up batch and takes the median of three valid batches. A second unplugged capture at maximum configured RGB brightness returned 584–590 counts in 15 of 16 batches, with one batch at 579. Immediately before unplugging, the wired ADC settled at 629–630 counts. Charge level was unknown during the capture. The range is provisional until the board has been observed from a known full charge through ordinary discharge.

The v0.4.8 flash readback matched. The Fn+Right Shift mapping migrated, and the remaining VIA bindings, macros, and lighting settings matched the backup. Wired diagnostics with RGB switched off confirmed the blue end keys and automatic dismissal. The owner observed the green bar on battery power.

After an extended USB charge, the likely-full v0.4.8 capture recorded 629–633 counts from 22 seconds after unplugging onward, with RGB switched off. Wired readings immediately before unplugging were 649–651 counts. v0.4.9 lowers the first ten-bar reading from 631 to 628 counts so that the observed likely-full range maps to ten bars. The empty reference still needs a discharge measurement.

The v0.4.9 flash readback and VIA settings matched. The owner confirmed all ten keys lit after about 30 seconds on battery power. The seven logged samples were 630–634 counts with RGB off.

Starting in v0.5.0, hold Fn+Right Shift on battery power until the bar appears, usually within a second. It stays visible at full brightness until either key is released, even with RGB dimmed or switched off. The normal lighting stays visible while the ADC settles and while the keyboard has an active USB connection.

The v0.5.0 flash readback and VIA settings matched. With RGB off, the owner confirmed the number row stayed dark on USB and the battery bar stayed bright for a six-second hold before clearing when Fn was released. The driver test confirmed full PWM at factory current on the lit number keys.

A paired v0.5.0 capture on battery power recorded 607–619 counts with RGB at brightness 255, then 631–634 counts after RGB was switched off in the same session. The median with RGB on maps to eight bars. All readings with RGB off map to ten bars. The estimate follows the battery voltage under the current lighting load.

In v0.5.1 the battery sampler prepares an estimate in the background after unplugging and refreshes it about every 15 seconds. The shortcut shows the latest valid estimate immediately after the initial sample is ready. Sampling pauses while the bar is visible so the gauge LEDs stay out of the measurement.

The v0.5.1 flash readback and VIA settings matched. The owner confirmed the bar appeared immediately after pressing the shortcut on battery power once the background sampler had its first reading.

## Wired battery estimate v0.5.2

Hold Fn+Right Shift to show the same number-row gauge over USB. The wired scale starts from a provisional reference of 566 ADC counts and uses nine steps before the measured high point of 649 counts. Once the tenth bar appears, a three-count margin prevents it from flickering at that boundary. The gauge clears its estimate on a USB-to-battery transition and starts a fresh sample for the new power source. Zero and near-zero USB readings leave the row in its normal state, as seen with the battery switch off.

Ten bars over USB mean the ADC reached the likely-full reference. The v1.5 stock image samples PIO0_17 when processing the battery ADC, but its electrical role needs verification across a charge cycle. The raw reader and captures report that input in v0.5.2.

The v0.5.2 flash readback and VIA settings matched. Hardware diagnostics showed ten full-brightness green bars over USB with RGB off and a dark row on release. The ADC read 654–657 during the USB test and 634–640 in the subsequent unplugged capture. PIO0_17 read low in both conditions. A measurement during active charging at lower charge is still needed to identify a termination transition.

## Load compensation v0.5.3

On battery power, each ADC batch is corrected using the transmitted PWM and configured sink current. The paired RGB-on and RGB-off capture under the solid effect provides a reference of about 20 ADC counts of sag. The correction scales up to that measured load and is capped there. The correction is preliminary across other effects and charge levels. The USB estimate uses its separate wired calibration. The gauge uses red for 1–2 bars, yellow for 3–6, and green for 7–10, all at full output.

The USB reader supports time-stamped relative charge logs with `--csv --count N --period SECONDS`. The readings include the ADC, PIO0_17, and the cached bar count on v0.5.3. Verified charger completion still requires a lower-charge charging session that captures a transition.

The v0.5.3 flash readback and VIA settings matched. The owner observed the same bar count with RGB on and off in one unplugged session. The raw ADC readings still differed, at 618–627 counts with RGB on and 641–646 with RGB off. PIO0_17 stayed low during the capture.

## Wired gauge animation v0.5.4

While Fn+Right Shift is held on USB, a highlight glides left to right from `1` through `0` over the estimated level. It fades out at the right edge, pauses, and starts again on the left. Filled bars remain at full brightness; unfilled keys show only the passing blue highlight. The wired animation continues at ten estimated bars. Its charge-complete state awaits a verified charger transition. On battery power the bar is steady.

The v0.5.4 flash readback and VIA settings matched. On USB with RGB off, live PWM diagnostics observed the highlight at `1`, then `0`, twice in order over ten green bars. The row cleared on release.

Starting in v0.5.5, the wired glide keeps the selected red, yellow, or green hue and varies only brightness. The closest key to the moving highlight reaches full PWM at factory current throughout the sweep. The filled part stays visible at a lower brightness between passes. On battery power the filled keys use steady full output.

On the connected Snowfox, the v0.5.5 verification observed pure green PWM `(0, 255, 0)` at factory current on both end keys in two successive passes. A follow-up read confirmed the row was dark, and the VIA settings matched the prior backup.

The v0.5.6 glide starts before `1` and passes beyond `0`. Its brightness falloff is eased, so the ends transition gradually to and from the battery bar. The moving peak still reaches full PWM while crossing the row.

On USB, v0.5.6 diagnostics confirmed an intermediate rise on `1`, full output on both end keys as the highlight crossed them, and an intermediate fall on `0` before it settled back to the base brightness. Releasing the shortcut cleared the gauge.

Starting in v0.5.7, the wired bar consists of the moving trail alone. It sweeps from `1` to the last key in the estimated level, then fades to darkness. A six-bar estimate ends at `6`; a ten-bar estimate ends at `0`. The tail and peak share the battery level's hue, and the peak reaches full output as it crosses the filled range.

On USB, v0.5.7 reached full green output at `1` and `0`, went dark across all ten keys between passes, and restarted at `1`. Releasing the shortcut cleared the gauge. Offline tests checked the one-, six-, and ten-key sweeps.

## F-row lock indicator v0.5.8

The physical right-hand Fn key glows steady amber while F-row lock is active. The indicator uses full output independently of RGB brightness and stays visible with RGB off. Fn+Space toggles the lock.

On v0.5.8, the flash readback matched and VIA diagnostics confirmed `(255, 85, 0)` at factory current on the right Fn key with RGB off. The indicator returned to `(0, 0, 0)` after unlocking.

## Native Mac and Windows profiles v0.6.0

Fn+Q selects Mac and Fn+W selects Windows. QMK stores the active default layer in EEPROM. The four VIA layers are Windows (0), Mac (1), F-row (2), and shared Fn (3). The Mac base puts Command next to Space, and the Windows base uses the standard Ctrl, Win, and Alt positions. On both bases, physical Caps and right Fn activate the same Fn layer while held. Fn+Tab toggles Caps Lock. Fn+Space toggles F-row, with the right Fn key serving as the amber status light.

The shared map follows the personalized layout. I/J/K/L are arrows, U/O are Home/End, P/semicolon are Page Up/Down, and Backspace is Forward Delete. A/S/D are track controls, F/G/H are audio controls, brackets set RGB brightness, and backslash toggles RGB. Fn+Z/X/C selects or pairs Bluetooth hosts, Fn+E controls the active connection, Fn+V opens the current OS's area screenshot tool, Fn+B enters USB DFU, Fn+R is the guarded factory reset, and Fn+Right Shift shows the battery gauge.

The update keeps the existing four-layer EEPROM allocation and macro addresses. It clones the previous base into the Mac base and applies Mac defaults where the old base was unchanged. The migration preserves customized bindings, moves layer references with their layers, applies the agreed Fn map at previous defaults, and starts on Windows to retain the previous base modifier order. If downgrading, restore the matching pre-upgrade VIA backup as part of the rollback.

On the connected Snowfox, the v0.6.0 flash readback matched. All four VIA layers matched the migration result, and the layout options, macro data and lighting matched the backup. Caps+Q selected Mac, right Fn+W selected Windows, and Caps+Q returned to Mac. Right Fn+B entered USB DFU and the Mac profile persisted after restarting.

The owner also confirmed that the Bluetooth shortcut and Windows-host operation worked on v0.6.0.

## Profile lighting v0.6.1

Holding either Fn key lights `Q` violet for Mac or `W` cyan for Windows, at full output even with RGB off. Changing the active profile blends the current RGB frame toward that profile's solid color for one 800 ms breath. With RGB off it rises from black and returns to black. The pulse uses a 250 ms rise and a 550 ms fade. It leaves the keyboard status indicators visible and retargets smoothly if the profile changes during the pulse. Boot, a repeated selection of the same profile, and Bluetooth host selection leave the pulse idle.

On v0.6.1 with RGB off, live PWM diagnostics confirmed both full-output profile markers and both breaths returning to black after a switch. Releasing Fn cleared the marker. The flash readback and VIA settings matched.

The v0.6.2 profile breath rises for 330 ms to the full violet or cyan color, holds that peak for 120 ms, and fades back to the underlying lighting over 600 ms.

With RGB off, live PWM diagnostics observed the full cyan `(0, 255, 164)` and violet `(156, 0, 255)` peaks across nine samples apiece at an ordinary key. Both breaths returned to black, and releasing Fn cleared the profile marker.

## Factory radio firmware and battery reporting

The tested board is marked `TURING_KB61-11U35-48P XGD V1.5`. U8 is consistent with the ITON module based on a BCM/CYW20730 reported by [OpenKemove](https://openkemove.github.io/install/theory.html). The exact module variant is unreadable in those photos. macOS reports Bluetooth HID device version `0x011B`, consistent with the `1.1.11` on the community reference board.

The old DK61 [APEX package](https://www.dieryatech.com/support/) updates the LPC application according to the [documented updater analysis](https://github.com/milouk/kemove-dk61-qmk/blob/2b21497be4e643bdd0f4f884d0d765765d4aa2fb/docs/hardware-notes.md#vendor-update-protocol). No newer public radio image or verified case-closed radio update route for this board was found. Infineon describes [direct serial programming](https://www.infineon.com/assets/row/public/documents/30/42/infineon-an214822-cyw20730-downloading-firmware-to-cyw20730-modules-using-bluetool-applicationnotes-en.pdf) and optional [over-the-air updates](https://www.infineon.com/assets/row/public/documents/30/42/infineon-an214820-eeprom-format-information-and-firmware-upgrading-applicationnotes-en.pdf). A USB bridge would require verifying that the LPC can reach the module's programming interface and obtaining an image and a radio recovery path for the exact module.

The live Classic HID report descriptor has no standard Battery Strength or Battery System usage, and macOS exposes no battery property for the HID device. Showing a native wireless percentage would require a compatible battery report in the radio's profile and a way to feed it the calibrated reading from QMK. Support for that path on the stock radio is unverified.

## Feature parity before a custom bootloader

- Measure the ADC on battery power across a discharge to refine the number-row thresholds and calibrate any future percentage or low-battery alert.
- Measure idle battery behavior with RGB off before tuning idle power use. Compare lighting color mapping, coil noise across brightness levels and suspend current against the previous port. A baseline ADC capture gives a voltage trend; direct current draw needs a meter.

Expose user-facing options in VIA wherever they make sense. Use VIA's native keymap and RGB controls for standard features, and add board settings for preferences such as the battery RGB timeout or a preferred profile for each Bluetooth host. Give settings useful defaults, persist them across power cycles, and preserve the existing VIA settings when adding new ones. Hardware calibration and recovery internals belong in diagnostics or firmware.

On v0.6.2 the owner verified Bluetooth reconnect after toggling the Mac's Bluetooth off and on. A separate Mac system-sleep test included a 137-second sleep interval in the power log. The owner did not observe a disconnect and confirmed the first keystroke worked after wake while the Snowfox was still unplugged. The test did not require the Snowfox itself to wake the host.

## Battery RGB idle timeout v0.6.3

VIA Power → Battery → RGB idle timeout offers Off, 1, 3, 5, and 10 minutes. Three minutes is the default, and VIA saves the setting in EEPROM alongside the existing board preferences. The timer turns off the main RGB effect when USB data is inactive. Matrix activity resumes the effect without intercepting the key event. A held key keeps the effect awake. Manually disabled RGB stays disabled, and lock and on-demand indicators can still display while the main effect is idle.

On v0.6.7, the owner verified on the Mac that both a quick tap and a modifier shortcut worked on the first attempt after the RGB idle timeout.

On v0.6.7 with USB unplugged, the owner tested a tap with the Mac's Bluetooth switched off and a second tap after reconnect. TextEdit showed both taps in order in two trials (`ab` and `xy`). For the second trial, macOS had already removed the Snowfox Bluetooth HID device before the test tap and registered it again after Bluetooth was restored. The host trace confirms the disconnect. It does not identify which layer retained the first tap.

The equivalent Windows test failed twice. After the owner tapped `A` once with Windows Bluetooth off, Notepad received repeated `A` input after reconnect until the keyboard was disconnected. The second test also accepted `B` before `A` continued repeating. The result is consistent with a held key report whose release did not take effect. The LPC-to-radio and on-air report sequences were not captured in these tests.

The short v0.6.2 unplugged capture completed with RGB off. The 16 batches over 7–82 seconds had a median of 650 ADC counts and a range of 639–653. PIO0_17 stayed low. The wired baseline immediately before unplugging reported ten bars and 656–662 counts. This short run establishes a near-full starting point for the idle and discharge tests.

## Host profiles and VIA labels v0.6.4

VIA **Connections → OS profiles** offers a Mac or Windows layout for USB and for each of the three Bluetooth slots. USB defaults to **Remember wired layout**, initialized from the existing saved base. Bluetooth slots default to **Keep current layout**. A fixed Bluetooth preference applies once its link and slot are confirmed and Bluetooth is the typing output. A connected USB data host still has priority in Auto mode.

Fn+Q and Fn+W select Mac and Windows on either connection. On USB they also update the remembered wired layout. A fixed preference takes effect again when that connection becomes active. A manual Bluetooth choice does not modify the wired layout or any VIA host preference. Q/W indicators and the existing profile breath follow the actual active base.

The matching VIA definition labels the default Fn bindings **Mac**, **Win**, **F Lock**, and **Update**, and groups Bluetooth controls and host profiles in **Connections**. The upgrade relabels the four original bindings at their default positions. Customized cells, all other bindings, macros, and lighting settings keep their existing storage. The new settings use the VIA keymap's QMK user word. After downgrading, restore the pre-upgrade VIA backup so the four actions use the keycodes supported by the older firmware.

Offline checks covered USB priority, automatic and manual layout changes, persistence, failed writes, and resuming a partially written VIA keycode. Hardware checks should confirm switching between paired Mac and Windows hosts, the first modified keystroke at each destination, persistence across power cycles, and the behavior of the four labeled Fn actions.

On the connected Snowfox, the full v0.6.4 application readback matched. VIA returned the four expected keycodes. The rest of the keymap, all 1,367 macro bytes, layout options, and RGB settings matched the pre-flash backup. The USB profile applied both choices live, then returned to the remembered Mac layout. Bluetooth host 1 was set to Mac and host 2 to Windows for the handoff test.

With USB unplugged, the owner verified typing on Mac and Windows across a Mac → Windows → Mac switch. The violet Q and cyan W profile indicators followed their assigned hosts without using the manual profile shortcuts.

## Battery gauge calibration v0.6.5

At the two-red-bar checkpoint, seven unplugged batches with RGB brightness at 255 averaged 546–558 ADC counts, with a median of 554. A brief USB connection armed the logger before that capture. The first 30 wired samples after reconnecting had a median of 591. The final 15 minutes on USB ranged from 648 to 654, with a median of 651. PIO0_17 stayed low in all 1,999 wired samples over about five and a half hours.

The wired gauge now maps the 591-count low-charge reference to two bars and keeps the ten-bar threshold at 649. Each bar has a three-count margin before dropping, on USB and on battery. The unplugged scale and lighting-load compensation use their existing calibration. The USB sweep keeps running at ten estimated bars. PIO0_17 remains available in diagnostics and has no role in the gauge.

The installed v0.6.5 application matched its complete flash readback. The keymaps, macros, layout options, RGB, selected host, host profiles, and RGB idle choice matched the backup. USB diagnostics reported ten bars across 650–652 ADC counts after the reboot. PIO0_17 read high in those six post-reboot samples, outside the continuous charging run. The owner confirmed the green sweep reached `0` and cleared on release.

## Steady green at the wired voltage plateau v0.6.6

The gauge sweeps until the ten-bar band holds across two windows of 57 valid estimates and the second window's mean is at most two ADC counts above the first. Each window takes about 15 minutes at the normal sampling cadence. Holding the shortcut pauses sampling. Leaving the ten-bar band, losing valid readings, or changing the USB data connection resets the estimate.

Once the plateau qualifies, holding Fn+Right Shift lights all ten number keys at full green and releasing the shortcut clears them. This is a voltage-based full-charge estimate. Replay of the recorded charge trace first qualified at about two hours and 34 minutes and stayed steady through the end of the run. Offline checks also covered a rising voltage, reset after a voltage drop, the sweep, and the unplugged bar.

The installed v0.6.6 application matched the full flash readback. The keymap, macros, layout options, RGB, selected host, host profiles, and RGB idle choice matched the verified v0.6.5 snapshot. USB diagnostics reported ten bars across 651–653 ADC counts after startup.

The owner verified the sweep immediately after the update and later observed the steady green gauge while the Snowfox was still plugged in.

## USB rollover control v0.6.7

VIA **Connections → USB → Rollover** shows the saved QMK setting and offers **6-key compatibility** and **N-key rollover**. The update preserves the existing setting. Selecting a mode uses QMK's native NKRO action to clear both report buffers and save the setting. USB boot protocol still uses 6-key rollover. The matching definition hides the USB section on older firmware.

The connected Snowfox's stock Bluetooth HID descriptor declares report ID 1 with eight modifier bits and an array of six ordinary key usages. Its other reports cover media, system control, and non-keyboard data. The descriptor has no NKRO keyboard report, and the LPC-to-radio driver uses the six-slot format. The USB setting leaves Bluetooth rollover at six ordinary keys plus modifiers.

The installed v0.6.7 image matched the full flash readback. The keymaps, macros, layout options, RGB, selected host, host profiles, and RGB idle choice matched the verified v0.6.6 snapshot. VIA initially read 6-key compatibility and successfully read both choices after setting them. The owner confirmed that A, S, D, F, J, K, and L all registered simultaneously in VIA Key Tester over USB with NKRO enabled.

## Bluetooth reconnect key-state sync v0.6.8

The firmware still clears the report queue when the radio confirms a new link. It then resends the current keyboard state three times at staggered intervals, starting once the selected Bluetooth link is the typing output and the ordinary report queue has cleared. Retries take the live state at send time. A held key remains held, a released key remains absent, and a slot change or manual disconnect cancels the sync. Offline checks exercised the spacing, release and held-key cases, UART backpressure, output changes, and timer wrap.

The installed v0.6.8 image matched its full flash readback and USB NKRO remained enabled. In the Windows retest, Notepad still showed `ab` followed by repeated `A` input after reconnect. The added state reports did not resolve the observed issue.

The v0.6.9 diagnostic build can record the last 24 events of an explicitly armed reconnect test in RAM. The trace distinguishes radio events, QMK keyboard state, and keyboard frames queued to UART. It records only the presence of the two test keys A and B, any other key, and modifiers. It cannot observe the module's actual Bluetooth transmissions.

## USB plug-in lighting cue v0.7.2

When the USB data connection becomes active, a pure red sweep goes left to right and back once over physical rows 2, 3, and 4. Each pass takes 840 ms. The leading band reaches full PWM at factory LED current even when regular RGB is off or dimmed. Leaving wired mode clears the sweep and arms it for the next activation.

On the tested board, the USB controller and GPIO pad reports both stayed high across cable changes. v0.7.1 played the cue on battery startup and failed the live replug test. v0.7.2 uses the USB-active state that already gives typing priority to USB. The resulting cue requires a USB data host. Offline checks verified all 39 LEDs, one sweep per USB activation, a quiet battery startup, replug, disconnect, and suspend. This build also includes the Bluetooth reconnect trace.

On a Mac replug, v0.7.2 played one round trip over the correct rows after a brief red flash on Tab, Caps Lock, and left Shift. v0.7.3 waits for 200 ms of continuous wired mode, then wakes the LED drivers with the sweep rows dark for 64 ms before starting the same animation. Offline timing checks cover a transient activation, one complete round trip, replug, and cancellation on disconnect or suspend.

The v0.7.3 flash readback and VIA settings matched. On a Mac replug with regular RGB off, the owner confirmed one smooth round trip without the initial flash.

The owner later reported a red sweep during unplugged Bluetooth slot selection on v0.7.3. v0.7.4 requires advances in the USB controller's frame counter throughout the wired settle window. A wake event or stale active state without ongoing host traffic cannot start the cue. Offline checks cover an unplugged wake, counter rollover, a sustained connection, disconnect, replug, and suspend.

On v0.7.4 the owner confirmed that the red sweep only played on the Mac replug and reported extra violet and cyan profile breaths after connecting the cable. In v0.7.5 the USB handoff still applies its profile immediately and leaves the visual confirmation to the red sweep. Manual profile changes play their usual breath. An automatic Bluetooth profile change applies immediately and plays its breath after the slot stays active for 300 ms.

On v0.7.5, replugging from the Mac profile showed just the red sweep. Replugging from an established Windows Bluetooth connection still briefly lit the board cyan. v0.7.6 compares Bluetooth profile feedback with the last settled Bluetooth profile and suppresses automatic Bluetooth breaths when USB traffic is present. Simulated tests covered a temporary return to the same Windows slot between USB activations and a genuine Bluetooth profile change.

The v0.7.6 flash readback and VIA settings matched. The owner confirmed one red round trip when replugging from a working Windows Bluetooth connection into the Mac.

## Windows reconnect trace on v0.7.6

The Windows test again produced `ab` followed by repeated `a`. At 44.16 s QMK reported A and B together, and the same state was queued to the radio UART. At 44.30 s QMK released B while still reporting A. The first subsequent all-up QMK report was at 50.33 s, followed by radio disconnect events at 50.68 s and 50.70 s. This places the held A in QMK's report before the radio link. The 24-entry trace was full and did not retain the original A tap. It does not show whether the matrix registered the release or why A stayed in the report.

v0.7.7 added the physical A switch, debounced A state, A action dispatch, and both QMK keyboard report buffers to the trace. The first captured tap went through press, release, and an empty UART report. The buffer filled on a second press before its release. On v0.7.8, the explicitly armed trace starts with Fn+Right Shift. It records only changes in A/B report presence and preserves the earliest events if the buffer fills.

The v0.7.8 capture showed a clean physical A press at 14.04 s and release at 14.17 s. QMK registered the press in 6KRO. USB briefly became active before the release, which was dispatched in NKRO, leaving A in the 6KRO buffer. After reconnect, the B press and release sent A+B and then A to the radio. v0.7.9 removes a released key from both report buffers and clears both on a keyboard reset. The report-level regression reproduced the stale A with the previous implementation and passed with the fix, including the inverse NKRO-to-6KRO transition and the build without NKRO.

The v0.7.9 application readback matched. On the Windows retest, Notepad showed only the B tapped after reconnect. The A tapped while Bluetooth was off produced no text or repeat. The post-test trace returned zero entries. VIA settings matched the backup with Bluetooth Host 2 selected, and wired NKRO remained enabled.

## Production firmware v0.8.0

The production build removes the Bluetooth key-event trace and counters, raw LED register readback, raw profile inspection, and ADC calibration capture and readback. The battery gauge, Bluetooth status and controls, per-host profiles, lighting, and QMK key-release fix remain available. Archived captures and the v0.7.9 application are retained locally under `build/independent-snowfox/`. The battery diagnostic utility requires the archived diagnostic firmware.

The VIA build uses 49,904 application bytes and leaves 608 bytes of RAM outside static allocations and stacks, freeing 1,952 bytes of flash and 416 bytes of RAM compared with v0.7.9. The full on-device readback matched. All 15 controls in the existing VIA definition replied over USB. Live tests changed and restored wired NKRO, RGB effect speed, RGB idle timeout, and the Host 3 profile. The former six diagnostic IDs returned VIA's unhandled response on read and write.

The owner confirmed the wired battery gauge, typing after switching to both Bluetooth hosts, and a single red sweep on the Mac replug.

## USB sweep v0.8.1

The plug-in cue uses a fast fade-in and a longer afterglow for each key. The outgoing trail overlaps the return at the right edge, and the final trail fades away on the left. The staggered end keys peak together across the three rows. The cue still runs once at full red on a wired connection, and the regular backlight fades back in as the trail clears. Offline checks exercised the timings, all 39 target LEDs, and the USB trigger.

The application readback and VIA settings matched. With regular RGB off, the owner confirmed a smooth left entry, right turnaround, and final left fade on a Mac replug. With RGB on, the owner confirmed that the regular backlight faded back in smoothly.

## Single-row USB sweep experiment v0.8.2

The plug-in cue runs across the 13 keys from Caps Lock to Enter. It follows the same timing and brightness curve as v0.8.1. The v0.8.1 three-row build remains available locally.

The full application readback and VIA settings matched. On a Mac replug with regular RGB off, the owner confirmed one smooth round trip confined to the Caps Lock row.

## Tab row USB sweep v0.8.3

The final plug-in cue runs across the 14 keys from Tab to Backslash and back once. A single row gives the scanner a thin red bar across the keyboard. The v0.8.2 Caps Lock row build remains available locally for comparison.

The full application readback matched. The first reboot loaded brightness 159. Restoring the pre-flash brightness of 255 brought all VIA settings back to the backup. The owner confirmed one smooth round trip confined to the Tab row.

## Bluetooth reconnect retest on v0.8.3

The owner ran one Bluetooth-off/on trial each on macOS and Windows with the Snowfox unplugged. They tapped A while host Bluetooth was off, then tapped B once after reconnect and Shift+C five seconds later. TextEdit and Notepad each showed `bC` with no repeats. The Mac's Bluetooth HID interface disappeared and returned throughout the test without a USB connection. The Windows result came from Notepad. These trials verified the first tap and modifier input after reconnect.

## Lighting cue priorities v0.8.4

The regular RGB effect supplies the background. The USB sweep can replace that background on the Tab row, while a profile-change breath can tint the whole board. Dedicated indicators take precedence on their own keys, including the Q/W profile marker during a USB sweep. A held battery gauge or an active USB sweep cancels the decorative profile breath. The gauge and sweep can appear together on their separate rows.

Offline checks reproduced the marker and animation overlaps on v0.8.3 and passed with the new priorities. They also checked independent Caps Lock, F-row lock, and Bluetooth pairing indicators with the main RGB off.

The v0.8.4 application readback and VIA settings matched. The owner confirmed that the active profile marker stayed visible through a Mac replug sweep while holding Fn, and that requesting the battery gauge cleared an active profile breath.

## Bluetooth reconnect timing on v0.8.4

Three same-slot reconnects to the Mac were triggered via VIA while USB stayed attached. VIA reported Connecting by 0.09–0.12 s. Both the radio's connected status and the Mac's Bluetooth HID interface were visible at 2.35–2.48 s. VIA state and HID registration were sampled together, so this measures their combined delay. USB kept typing priority during these trials.

A switch to Host 2 entered Connecting at 1.02 s and reported failure at 12.41 s. The Windows host's availability was unverified during the trial. A switch back to Host 1 entered Connecting at 0.82 s and showed connected status and Mac HID at 2.55 s. Host 1 was selected and connected at the end.

The QMK driver waits 1.8 s after changing the UART rate at power-on and 650 ms after sending a slot selection command, including when the acknowledgement arrives earlier. Automatic retries wait 3 s initially and back off to 48 s after unsuccessful attempts. The manual same-slot reconnect on a running radio bypasses these waits. These timings distinguish firmware scheduling from the combined radio and host connection time.

## Confirmed-slot handoff v0.8.5

A normal connection request can proceed as soon as the radio names the requested slot in a `+KEYBOARD:n` reply. A bare `OK`, pairing, or a request replaced by a newer slot selection still uses the 650 ms settle interval. The automatic reconnect backoff and the slot selection retry are unchanged. Offline checks covered an exact reply, a bare acknowledgement, a wrong or malformed reply, a missing acknowledgement, pairing, rapid selection, and reconnect backoff.

The full v0.8.5 readback and VIA settings matched. The Mac link was explicitly reconnected after the flash to establish the same baseline as v0.8.4. Three wired VIA round trips between Mac Host 1 and Windows Host 3 passed on each build. Median time to Connecting was 1.00 s toward Windows and 1.12 s toward Mac on v0.8.4, and 1.04 s and 1.09 s on v0.8.5. The live timings are consistent with the fallback. The VIA test did not capture the UART reply text. With USB unplugged, the owner confirmed first-key and Shift input without repeats after switching with Fn+C and returning with Fn+Z.

## Slot handoff with disconnect acknowledgement v0.8.6

A UART capture on v0.8.5 showed `+EVENT:0008` 13 ms after each slot command, followed by `OK` at 36 ms for Fn+C and 37 ms for Fn+Z. Both commands took the 650 ms fallback. v0.8.6 accepts that ordered reply on the first attempt for the current connect request while the radio is idle. A bare `OK`, an out-of-order reply, pairing, or a superseded request still uses the fallback. The slot retry and reconnect backoff are unchanged.

Both builds and the offline slot checks passed. The application readback and VIA settings matched. In three wired VIA round trips, median time to Connecting fell from 1.04 s to 0.47 s toward Windows Host 3 and from 1.09 s to 0.49 s toward Mac Host 1. Median time to the connected state fell from 2.80 s to 2.05 s toward Windows and from 2.68 s to 1.96 s toward Mac. These are VIA and host observations sampled with USB attached.

With USB unplugged, the owner confirmed that the first letter and Shift+C registered without repeats after Fn+C to Windows and Fn+Z back to Mac.

## Lighting during Bluetooth host switches v0.8.7

An explicit Bluetooth slot change keeps the enabled base RGB awake until the handoff ends. The selected host key blinks independently. The Mac and Windows profile breaths continue to overlay the RGB effect. Both builds, the lighting regression checks, the firmware readback, and the VIA settings comparison passed. With USB unplugged, the owner confirmed continuous base RGB and visible cyan and violet breaths.

## Profile feedback during a Bluetooth handoff v0.8.8

A manual Mac or Windows selection between Bluetooth links now updates the profile used for the next automatic breath comparison. A manual Windows selection while Host 1 was reconnecting previously played cyan but could leave the comparison on Mac, suppressing the violet breath when Host 1 restored its saved layout. The regression test reproduces this sequence and checks that v0.8.8 shows both cues. Both builds passed, and the installed image and VIA settings matched their expected readbacks.

With USB unplugged, the owner confirmed cyan after pressing Fn+W during the Fn+Z handoff, violet when Host 1 connected, and working typing on the Mac.

## Bluetooth indicator breathing v0.8.9

Connecting and pairing breathe from black to full blue at different speeds. While any Bluetooth cue is active, it owns the selected Z, X, or C LED, including the black part of a breath. Base RGB and profile tint return to that key when the cue clears. The steady status colors retain their existing timing. Both builds and offline lighting tests passed, including hue isolation with a red base, full peaks with RGB off, and overlap with a profile tint. Firmware readback and VIA settings matched.

With USB unplugged and the red base active, the owner confirmed that C and Z breathed from black to blue while connecting and returned to red after the cue cleared.

## Connected indicator fade v0.9.0

When the steady green Bluetooth confirmation ends, its key eases to black over 320 ms. The live RGB effect then eases back in on that key over 220 ms. A new Bluetooth cue takes over immediately. Offline checks covered a changing RGB effect, RGB disabled, and an interrupted fade. Both firmware builds passed, and the flash readback and VIA settings matched.

The owner confirmed the green-to-black-to-red transition with USB unplugged on v0.9.0. v0.9.1 also eases into green over 220 ms from the last displayed frame of the connecting or pairing pulse. Offline checks covered connections during both a partially lit frame and a black frame. Both builds, the firmware readback, and the VIA settings comparison passed.

The owner confirmed the complete blue-to-green-to-black-to-red sequence on C and Z with v0.9.1. In v0.9.2, the Q and W layout markers still appear immediately. Each marker now uses the same 320 ms fade to black and 220 ms return to the current lighting when Fn is released or the active layout changes. The outgoing marker can finish fading while the other marker is already lit. Both builds, the offline lighting checks, the firmware readback, and the VIA settings comparison passed.

The owner confirmed that both Q and W lit immediately and faded smoothly on release on v0.9.2.


## Advisory low-battery warning v0.9.3

Two consecutive valid low gauge estimates qualify the warning. At two bars, physical `1` breathes red once; at one bar it breathes twice, with a short dark interval. The peak is half the indicator's full red intensity. The respective repeat intervals are five and two minutes, with immediate escalation from two bars to one after qualification. Failed ADC estimates are unknown, not empty, and cancel a warning without resetting the repeat interval.

The warning is non-blocking and uses the existing indicator compositor, including when RGB is disabled. It starts only within ten seconds of physical matrix activity and is interrupted or deferred for Fn, the manual battery gauge, OS-profile and Bluetooth cues, USB plug-in animation, or suspend. It does not consume any keyboard reports, alter RGB preferences, write EEPROM or touch radio, charger or protection logic. It follows the existing USB-data-based gauge state; the cutoff experiment did not establish reliable independent VBUS detection on this board, so charging-only connections may still show the advisory. A one-bar estimate does not establish a safe electrical cutoff voltage or exact remaining runtime.

Both default and VIA firmware builds and image checks passed. The VIA image is 51,892 bytes, with 544 bytes outside static allocations and reserved stacks (404 bytes of flash and 16 bytes of static RAM more than v0.9.2). The native host-side warning test checks qualification, the two patterns, unknown readings, interrupted warnings, escalation, rate limiting, reset and timer rollover:

```sh
cc -std=c11 -Wall -Wextra -Werror -Ikeyboards/kemove/snowfox/v1_5 \
    tools/snowfox/test_battery_warning.c -o /tmp/snowfox-test-battery-warning
/tmp/snowfox-test-battery-warning
```

The installed v0.9.3 image matched the full 57,344-byte application readback. The keyboard rebooted over USB, and the VIA keymaps, macros, layout options, RGB and board settings matched the pre-flash backup. After USB was unplugged, macOS registered the Bluetooth keyboard as `Kemove61M`. The verified v0.9.2 application and its full flash readback remain available for rollback.

With USB unplugged, the owner confirmed that Fn+Right Shift showed the battery gauge, Bluetooth typing worked, and the red low-battery warning appeared on the `1` key. The return to the live effect with RGB on and to darkness with RGB off still needs a visual check.

## Bluetooth indicator polish v0.9.4

Z, X and C breathe blue while connecting. When the selected host is idle and disconnected, holding Fn shows an orange breath instead of the previous steady blue marker. The brief manual-disconnect cue uses the same orange breath. When an orange cue clears, it fades from its current brightness to black and blends back into the live lighting. Green confirmation, red failure feedback and reconnect timing retain their existing behavior.

Both firmware builds passed image verification. A host-side check exercised the connecting and disconnected states, blue and orange breath phases, orange release, and the red failure state. The installed v0.9.4 image matched the full application readback, the keyboard rebooted over USB, and VIA settings matched the pre-flash backup. With an offline host, the owner confirmed blue breathing during connection, orange breathing while holding Fn, and the orange fade on release.

## Steady disconnected indicator v0.9.5

The disconnected cue stays solid orange while active, including when holding Fn on an idle, offline slot. When the cue clears, it fades to black and blends back into the live lighting. Blue continues to breathe during connection and pairing.

Both firmware images passed verification. The host-side check confirmed steady orange, its release fade and continued blue breathing. The installed v0.9.5 image matched the full flash readback, and all VIA settings matched the backup.

## Held Fn profile markers v0.9.6

The active Q or W marker stays lit while Fn is held, even when the USB sleep check blanks the background with the cable unplugged and all Bluetooth hosts offline. Releasing Fn fades the marker to black and returns to the available background lighting. The full-keyboard profile cue still follows the USB sleep check.

Both firmware images passed verification. A host-side check exercised both markers through simulated USB sleep, a three-minute hold, their release fades and firmware suspend. The installed v0.9.6 image matched the full application readback, and the keyboard rebooted over USB. The owner confirmed that the active marker stayed lit while holding Fn and faded on release with USB unplugged and all hosts offline.

## Lock indicator transitions v0.9.7

The Caps Lock indicator eases in over 320 ms and stays at full red while active. The right Fn key eases into a four-second amber pulse for F-row lock, ranging from about 35% to 56% of full indicator intensity. Each lock fades out from its current brightness when disabled, then blends back into the available background.

Both firmware images passed verification. A host-side check covered the lock transitions, the Fn pulse range, rapid toggling and sleep. The installed v0.9.7 image matched the full application readback, and the keyboard rebooted over USB. The owner confirmed the Caps Lock fades and found the Fn Lock pulse too subtle to see clearly.

## More visible Fn Lock pulse v0.9.8

The four-second amber pulse now ranges from about 8% to 63% of full indicator output. The low point keeps a small amber glow, with a deeper dip between peaks.

Both firmware images passed verification, and the host-side check confirmed the pulse endpoints and timing. The installed v0.9.8 image matched the full application readback, and the keyboard rebooted over USB. The owner confirmed that the amber pulse was clearly visible and still felt gentle.

## Host wake-up test

**PASS.** The owner confirmed that pressing a key on the Kemove Snowfox woke the sleeping host and described the result as “perfect.”

## Firmware state verification on 2026-12-20

Both v0.9.8 images rebuilt byte for byte from the committed sources in an isolated output directory, reproducing the archived hashes `539556…` (VIA) and `bc9891…` (default). The image checks and the low-battery warning host test passed. The VIA build measures 52,200 bytes, leaving 5,144 bytes of application flash and 520 bytes of RAM outside static allocations and the reserved stacks.

The connected board enumerates over USB as Snowfox 61M by Kemove, `1EA7:9005`, with device version `0x0098` (0.9.8). A read-only Raw HID backup of the keymap, macros, layout options, RGB and board settings matched the 2026-12-19 snapshot byte for byte and was saved as `backups/snowfox-settings-independent-v0.9.8-2026-12-20.json`. The Raw HID interface opened without the earlier macOS permission denial. A full application readback, which needs bootloader entry, was not performed in this session.

## Automatic VIA discovery

The target is for the official VIA web app to load the Snowfox definition after USB authorization in a fresh browser profile. The published VIA index contains no entry for the Snowfox's USB ID `1EA7:9005`. The current definition passes VIA reader 1.14.4's V3 schema validation and matches all 61 QMK matrix positions.

VIA requires the keyboard in upstream QMK, its VIA keymap in VIA's [QMK Userspace](https://github.com/the-via/qmk_userspace_via), and its matching definition in [VIA Keyboards](https://github.com/the-via/keyboards). QMK's existing [LPC11U35 support proposal](https://github.com/qmk/qmk_firmware/pull/26517) and [Snowfox v1.5 proposal](https://github.com/qmk/qmk_firmware/pull/26518) are on hold for wireless support. The independent port has its own unmerged LPC and USB changes, so the two proposals are references for the dependency, rather than submissions of this firmware.

Before registry submission, verify compatibility with older VIA firmware using the same USB ID. The final acceptance test is to authorize the Snowfox on the official site from a fresh browser profile, open Configure without importing a file, and confirm the key layout and supported settings.

## Build and verify

Use GNU Make, the project's QMK Python environment and the Arm GNU toolchain. The existing workspace has xPack GCC 13.3.1 and QMK CLI 1.2.0.

The checked-out ChibiOS-Contrib dependency already has the LPC USB changes. Apply [the patch](tools/snowfox/lpc11uxx-usb.patch) when starting from a pristine dependency checkout. The controller exposes endpoints 0–4. A completed OUT transfer leaves the endpoint inactive until it is rearmed, which allows the host to retry while the firmware drains its receive queue.

Apply the [LPC UART notification fix](tools/snowfox/lpc11uxx-serial-notify.patch) when building the Bluetooth driver against a pristine ChibiOS-Contrib dependency.

From the root of `independent-qmk`:

```sh
make -j4 SKIP_GIT=yes kemove/snowfox/v1_5:default
make -j4 SKIP_GIT=yes QMK_USERSPACE=via-userspace kemove/snowfox/v1_5:via
python3 tools/snowfox/check_image.py .build/kemove_snowfox_v1_5_via.elf \
    .build/kemove_snowfox_v1_5_via.bin --via
```

The OpenKemove loader owns `0x0000–0x1FFF`. The app takes at most 56 KiB starting at `0x2000`. The loader checks the first eight vector words and handles the startup Esc key. Fn+B sets its RAM request word and resets the board.

The independent port stores data at EEPROM addresses `0x800–0xFBF`. The earlier Milouk build used the first 2 KiB. Separate ranges give each port its own settings during a rollback. The independent port changes its VIA signature only when its persistent format changes.

### Recovery from an EEPROM I/O error

The Snowfox retries an EEPROM read once. If it still fails, or an EEPROM write fails, the firmware blocks subsequent EEPROM access until restart. A fault during startup requests OpenKemove DFU directly. A fault during typing stops normal input and attempts to send neutral reports before recovery. Wired recovery can proceed automatically after USB completes the release reports on the same connection. Bluetooth packet delivery cannot be confirmed by the radio. The keyboard attempts releases, disconnects, and holds the radio in reset while it waits for wired confirmation.

If automatic recovery cannot verify releases, disconnect the keyboard on the affected host and check that held input has cleared. For Bluetooth, use the host's **Disconnect** action and keep the pairing. Connect a data USB cable to an awake host, release every key, then hold physical **Esc+B** for two seconds to request OpenKemove DFU. This chord is available only in the fault state and uses the physical matrix independently of the VIA map. Bootmagic and the normal factory reset can erase settings and should be avoided during fault recovery.

Recovery issues no further EEPROM writes after the fault. A write that completed before the fault can still have changed bytes. The next healthy boot reads saved settings and runs the normal validation and migrations. An application rollback does not reconstruct EEPROM contents and older images retain the original failed-read behavior.

A single offline check, `python3 tools/snowfox/check.py`, rebuilds both images into an isolated output directory, runs the image checks and native host tests, reports the flash/RAM budget from the linker script and map, and gates the result against the versioned baselines in [tools/snowfox/budget.json](tools/snowfox/budget.json). See [tools/snowfox/README.md](tools/snowfox/README.md) for the command, a sample result and the manual baseline procedure.

## Hardware acceptance

1. Confirm Esc can enter OpenKemove DFU on a true reset with the case closed. Verify that the current application is readable before attempting the first candidate flash.
2. Start the candidate by USB and check normal typing, modifiers, Fn shortcuts, host reboot and USB reconnect. Check all 61 physical positions.
3. Import the local VIA definition and verify the same 61 keys in Configure. Remap one key, unplug and reconnect, verify persistence, and restore the original binding.
4. Verify Fn+B returns to USB DFU. Use a full application readback to confirm that the candidate or a restored image matches the expected flash contents.

Offline checks passed for the matrix scan, EEPROM partition, VIA request lengths, linker bounds and emitted USB descriptors. The hardware run above records the checks completed on this unit.

## Fn layout presets · Phase 15.1 (offline, pending review)

Two selectable Fn layouts are added on the VIA target. **Classic** is the port's
verified v0.3.5-lineage factory-style map (the `old_fn` migration reference)
adapted to the current layer indices and keycodes. **Enhanced** is today's
compiled Snowfox Fn layer; it is not duplicated as a table. Both remain fully
remappable. The compiled keymap on both targets stays Enhanced, so no historical
migration reference changes.

**Upgrade safety.** Existing installations keep their saved Fn bytes. Classic is
installed automatically only when `via_init_kb` positively identifies fresh
storage: the VIA signature is invalid **and** every byte of the settings region
reads `0xFF` with every IAP read succeeding (`snowfox_eeprom_settings_erased`).
A valid signature, recoverable data, a failed read, a version bump or an
interrupted migration never triggers a preset. Because `EECONFIG_MAGIC_NUMBER_OFF`
is `0xFFFF` (the erased value), a completed factory reset is byte-identical to
virgin storage; both are empty and both receive Classic. The install runs once in
`eeconfig_init_kb` after QMK seeds the compiled defaults; a reboot retains edits
and writes nothing.

**Reset semantics (separate from upgrades).** The guarded Fn+Tab/factory reset
(`eeconfig_disable`) erases storage, so the next boot installs Classic — a change
from the prior reset-to-Enhanced behavior, flagged for owner acceptance. A VIA
keymap reset (`id_dynamic_keymap_reset`) re-copies the compiled Enhanced defaults
with a valid signature, so it does not install Classic.

**Deliberate switching.** VIA **Keyboard → Fn Layout** exposes a read-only status
(Classic/Enhanced/Custom derived from the live Fn bindings) and two explicit apply
buttons (content IDs `0x42`/`0x43`/`0x44`, channel 0). Apply triggers only on a
nonzero SET; GET, SAVE, a zero SET (cancel) and malformed/unsupported requests
never write. Applying an identical map writes nothing. Apply touches only the
dynamic Fn layer — no other layer, macro, setting, report buffer, layer state,
pairing or reset. The group is gated on `{id_firmware_version} >= 2`
(`VIA_FIRMWARE_VERSION` bumped 1→2; the EEPROM signature is unchanged), so older
firmware hides it. Back up custom Fn bindings with VIA's keymap export before an
intentional replacement; restore reproduces the original bytes.

**Non-VIA target.** The static `:default` target has no persistent keymap, so
fresh install and upgrade are indistinguishable there; it keeps Enhanced. A
distinctly selectable `:classic` keymap provides the factory-style map as an
explicit opt-in build. Only the VIA target can safely default to Classic and
persist a selection.

**Classic deviations / unresolved keys.** Profiles Q/W/E/R/T and Fn+`]` stay
disabled; Fn+V/Y/N stay transparent; Fn+B keeps the verified `SNOWFOX_UPDATE`
recovery shortcut; Fn+Space uses `SNOWFOX_F_ROW_LOCK` (amber indicator). Factory
cells with conflicting or missing manuals (`]`, `\`, `;`/`'`, Right Shift, stock
Fn+B, reset hold duration, A/S media order, Fn+Caps) are documented in the Phase
15.1 handoff; no mapping was invented. Reset keeps the shared 3 s hold + release-
with-Fn guard. The port has no Win-lock indicator, so Classic's Fn+Win (`GU_TOGG`)
locks Win without a dedicated cue.

Offline acceptance tests (`tools/snowfox/tests/test_fn_presets.py`) drive the real
`via_board.c`/`fn_presets.c`/`profiles.c` through a fake EEPROM, lock the Enhanced
snapshot from `keymaps/default/keymap.c` independently of the preset tables, and
include a disposable-copy mutation that overwrites an existing map to prove the
preservation tests fail. VIA client rendering/button payload and the Fn-held
highlight implementation site remain unverified offline (Phase 15 backlog).

## VIA menu polish and read-only version · Phase 16 (offline)

The local VIA definition groups everyday settings separately from Bluetooth
actions: **Lighting > Backlight**, **Power > Battery > Backlight idle timeout**,
**Connections > USB > Key rollover**, **Connections > Bluetooth** (Status and
Bluetooth slot), **Connections > Bluetooth actions** (Pair, Connect, Disconnect),
**Connections > Mac / Windows layouts** (USB layout and Bluetooth slot 1–3
layouts), and **Keyboard > Fn Layout**. Labels use consistent Mac, Windows,
Bluetooth slot and time-unit wording. Remap positions, control IDs, channel 0
values, custom keycode order, defaults and the `{id_firmware_version}` gates
are unchanged; the Fn Layout status and both apply buttons keep the warning
that applying a preset replaces saved Fn edits. Phase 15.1 preset acceptance
gates remain open (independent review and owner factory-reset decision).

The firmware release is read from the existing USB device descriptor
(`keyboard.json` `usb.device_version` `0.9.8` → generated `DEVICE_VER` →
`DeviceDescriptor.ReleaseNumber` `0x0098`). Native VIA display of a read-only
dynamic release control is unverified offline and no new protocol was added;
`tools/snowfox/firmware_version.py` is the documented read-only local fallback
and cross-checks generated `info_config.h` and built ELF descriptors. The
Phase 15 audit (`python3 tools/snowfox/via_audit.py --summary`) records the
decoded release and local fallback availability. Hardware menu rendering,
button payloads and both-host sideload smoke checks remain owner work.

## Safe power settings · Phase 17 (offline, dimming stays compile-time only)

The existing **Power > Battery > Backlight idle timeout** is unchanged. The
Phase 11 low-charge dimming option `SNOWFOX_LOW_BATTERY_DIMMING` remains a
default-off compile-time build flag; Phase 17 adds **no VIA control, no EEPROM
bit and no signature/version change**. The phase rule keeps the feature
compile-time only while any preservation or client gate is open, and three
remain open: Phase 15.1 preset acceptance (independent review + owner
factory-reset decision, including the unproven failed-read preservation path),
the hosted VIA client/V3 schema verification (Phase 15 backlog), and the Phase
11 owner hardware rechecks (nonlinear sag at max white, charger-only USB).

**What dimming dims.** When enabled, only non-indicator background effect
pixels are capped: two qualified low bars cap requested brightness at 160/255,
one bar at 96/255, with the existing 220 ms ease. It never raises a dimmer
user value, never enables disabled/sleeping LEDs, and leaves Caps/F-row,
profile markers, radio cues, the gauge, the low-battery advisory, tint and USB
sweep at full contribution. The advisory warning stays independent: dimming
does not gate, delay or replace it. Load compensation uses the effective
emitted duty, so dimming cannot self-release through sag rebound (release
needs two consecutive ≥7-bar medians). No charge percentage, cutoff control or
sleep switch is exposed (Phase 14 remains deferred).

**Enabled-path recheck on the current tree.** Both targets build and pass
image checks with `EXTRAFLAGS=-DSNOWFOX_LOW_BATTERY_DIMMING=1` (+360 B flash
each vs the default-off tree; RAM margins 1,552/1,080 B, stacks unchanged).
`test_battery_dimming` adds `scenario_idle_blanking_qualification_and_wake`:
with the background idle-blanked and a static Caps cue suppressing flushes
(Phase 13), two low medians latch the cap in RAM while the driver fade target
stays untouched and SPI writes stay at zero; the first frame after wake is the
full requested output easing to the cap over 220 ms (no lost or stuck-full
frame), and firmware suspend/wake restores the capped frame immediately.
Rebound at low charge (2→4 bars while capped, no oscillation, two-median
release, no re-entry) remains covered by `scenario_feedback_loop_high_load`.
Disposable-copy mutations (cap removed; blanking flush suppression defeated)
both fail the test; the real sources pass, including ASan/UBSan.

**Why no persistent toggle bit.** The keyboard word's validity check requires
bits 9..11 to be zero (`SNOWFOX_SETTINGS_BITS` 0x01FF, signature 0x53465000).
Allocating bit 9 would make every saved word with the toggle on fail the
*old* firmware's check, so a rollback would enter `migrate_legacy_settings`
and rewrite settings/Fn defaults — demonstrated from the real masks in
`tools/snowfox/tests/test_power_settings.py`. The VIA user word's bits 11..15
are preserved by writers but reserved by the Phase 15 audit ("do not allocate
without bumping `VIA_EEPROM_SIGNATURE`"), and bumping that signature makes
upstream QMK reseed the dynamic keymap/macros on upgrade. Profile-ready and
invalid-signature writes (`via_init_kb`, `eeconfig_init_kb`, `migrate_profiles`
final word) were re-traced: none allocates a power bit, and the known
partial-migration idle-bit drop (Phase 15 backlog) is untouched. With no safe
bit and the client gates open, exposure is deferred; the reversible manual
round trip is the build flag itself (enable with `EXTRAFLAGS`, disable by
rebuilding without it; nothing is stored, so no settings migration exists).

**Compatibility and backup.** `VIA_FIRMWARE_VERSION` stays 2 and
`VIA_EEPROM_SIGNATURE` stays 0x534601; the definition is byte-identical to
Phase 16 (18 controls, audit PASS, 0 warnings). Old JSON/new firmware and new
JSON/old firmware behavior is therefore exactly the Phase 15.1/16 evidence:
old definitions remain incompatible (keycode order/IDs), and old firmware
returns `id_unhandled` for 0x42..0x44. The settings backup surface is unchanged
(keymap/macros/layout/RGB/board IDs 0x31, 0x36..0x39, 0x3A, 0x41); dimming adds
no stored state to back up. `test_power_settings.py` (8 fixtures) locks the
compile-time-only decision, the Power menu contract, the rollback hazard and
the backup surface; healthy-upgrade/interrupted-migration/factory-reset/
failed-read preservation continues to be exercised by `test_via_audit` and
`test_fn_presets` against the real board sources.

## v0.10.0-rc.1

This source tag records the current owner build. It keeps USB device release
`0x0098` and uses VIA firmware protocol version 2 for the Fn-layout menu.
The LPC USB and UART changes are applied from the two
[committed patches](tools/snowfox/) on ChibiOS-Contrib
`5a9ad82b6ba4f649cdb800e8c2bbc9be2d3ce767`.

| Image | BIN SHA-256 | Flash used / free | RAM margin |
| --- | --- | ---: | ---: |
| Default | `9388236855be5efb72f639108d2f583caddce78fce49ce4bc37c657dfe92e8ed` | 46,976 / 10,368 B | 1,496 B |
| VIA | `152f555231f5bf010dab4439afb29cc04897531ba6b2a6b86c9220e7a30e01a1` | 55,720 / 1,624 B | 1,024 B |

The owner-installed VIA application matched a full 57,344-byte flash readback
with SHA-256
`cc10592f86eb559d071f2b5b9894a114df99ec4a797419ccd9dfe5c94f4525d0`.
That is the VIA BIN padded with `0xFF` through the end of application flash.
The keyboard booted over USB. The installation log records matching saved
keymaps, macros, layout and board settings against an earlier snapshot.
Brightness differed from the earlier snapshot, and the brightness immediately
before the update was unrecorded.

A fresh offline rebuild with Arm GCC 13.3.1 and QMK CLI 1.2.0 reproduced both
BINs. Both image checks and all seven native suites passed, including battery
warning, battery-warning integration, battery dimming, host handoff, idle work,
status lighting and USB report handling. Python discovery passed 331 tests.
The VIA contract audit passed locally. USB metadata and LED layout matched the
pre-lighting candidate. The official VIA schema and hosted discovery were
outside these checks. Both images flag flash growth, greater RAM margin and
changed hashes against v0.9.8. The margins exclude reserved stacks and give no
measurement of peak stack use.

Hardware acceptance remains open for the new lighting and battery cues,
Windows and Bluetooth wake, the full host-switching matrix, and VIA settings
restore. Use the v0.9.8 release page for the published firmware downloads.

## Safety and lighting pass after v0.10.0-rc.1

USB version 0.9.9, VIA firmware version 3. Every item below has a native or
Python test. It was flashed on 2026-12-27 with two equal readbacks and the saved
settings unchanged; the behaviour below still needs a check on the board.

Typing and safety:

- Long VIA macros no longer drop over Bluetooth. A full report queue now sends
  its oldest report, paced at 4 ms, before accepting the next one.
- A USB send timeout no longer lets the late completion of the old transfer
  discard the newest report (opt-in with `USB_IN_TRACKED_TRANSFERS`).
- LPC USB interrupt handling: SETUP is an endpoint zero event, only handled
  flags are acknowledged, and a bus reset drops stale endpoint flags.
- Removed again: holding Bluetooth while a sleeping USB computer wakes. On this
  board an unplugged cable reads the same as a sleeping computer (VBUS stays
  present), so the hold dropped letters and could leave USB looking connected.
- Cmd+Option+Esc and Ctrl+Shift+Esc send Escape.
- Remapping a held Fn key cannot latch the Fn layer.
- Update mode (Fn+B) needs a one second hold and release. Factory reset is
  unchanged at three seconds.
- A fault restarts the board (`_unhandled_exception`) instead of hanging it.
- A damaged or newer keyboard settings word no longer re-runs the layer
  migration on an already migrated keymap.
- Classic gains Caps Lock on Fn+] and Mac/Windows on Fn+Q/W.

Lights: cues blend from the live background, envelopes follow the CIE curve,
idle and USB sleep fade out and wake fades in, held Fn status waits 250 ms,
held risky actions glow and blink when armed, the USB sweep is white and plays
only on a new connection, the F-row pulse starts at its peak, the wired gauge
keeps a dim floor, Win/Cmd lock has a light, lock lights rest with the
backlight, update mode leaves only B lit, and VIA can match indicator
brightness to the backlight.

Build: `LTO_ENABLE` fits the image. USB, descriptor and LED layout objects stay
out of LTO so the image checkers can inspect them.

## Speed, battery and freeze restart pass

Released as v1.0.0 on 2026-12-28.

Found on the board on 2026-12-28: after unplugging, VBUS still reads present and
the driver can read suspended or active. The removed sleeping-computer hold
rejected keys then, and its wake signal could leave the driver active. USB now
counts as connected only while frames keep pace with the clock.
With that build, the owner typed a full test sentence over Bluetooth without a
lost letter, before and after three cable unplugs.

USB version 1.0.0. Flashed on 2026-12-27 with two equal readbacks and the saved
settings unchanged. With the watchdog armed, update mode stayed up for 20
seconds. The rest still needs a check on the board.

- A press is reported at once (`asym_eager_defer_pk`). The old global 5 ms
  settle is gone; a release still waits for 5 ms of quiet on that key. Watch for
  doubled letters on the board. Removing `DEBOUNCE_TYPE` in `rules.mk` restores
  the old behaviour.
- On battery, one second after the last key change, each main loop waits 1 ms so
  the core can sleep. The saving has not been measured.
- A watchdog restarts a frozen board after about four seconds. The main loop,
  EEPROM writes, VIA requests, the fault recovery loop and macro delays feed it.
  A loop that keeps running those paths without doing useful work is not caught.
- `send_string_wait_ms()` is a new weak hook in `quantum/send_string`. It calls
  `wait_ms()` by default, so other keyboards behave as before. The board needs it
  because a macro may pause longer than the watchdog allows. It can be removed
  if QMK gains an equivalent hook.

Check on the board before relying on it: hold Fn+B into update mode and wait ten
seconds (it must stay in `FEED:6969`); play a macro with a delay over five
seconds; do a factory reset.

Fixed after an adversarial review: settings writes
no longer read as a pulled cable (lost clock ticks), the battery nap now keys off
a live computer instead of VBUS, and a macro pause over Bluetooth sends the keys
queued before it first.

Owner report, 2026-12-28: one key press over Bluetooth woke the sleeping Mac. The owner also ran `board_check.py` on the flashed build and it passed. A 2,877 byte macro write over VIA returned every reply and left the
macros as before. A real freeze restart, the battery nap saving and a macro
pause over Bluetooth remain unchecked.
