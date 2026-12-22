<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Device profiles

[中文](PROFILE.md)

A device profile is an optional JSON5 file that tells NullArcStatus about one device: readings that macOS's own interfaces do not provide, the device's own switches, buttons that restart into other operating systems, and the device's default settings. Without a profile, NullArcStatus shows what every Mac has.

NullArcStatus ships a built-in profile for the NullArc / ThinkBook 16 G6+ AHP (AMD Ryzen 7 8845H + Radeon 780M) at
`resources/profiles/nullarc-thinkbook-780m.json5`. It is loaded automatically on a NullArc/Phx host when no user profile
exists. A complete profile-schema example (including the OnePlus Pad-only controls and boot switch, which stay opt-in
through the profile) is [examples/onepluspad-2pro.json5](examples/onepluspad-2pro.json5).

## Where the app looks

The app reads the profile once at launch and takes the first of these that it can read and whose `schema` is 1:

1. The file given with the launch argument `-ProfilePath <path>`. With this argument the app reads only that file and not the ones below; `/dev/null` means no profile.
2. `~/Library/Application Support/NullArcStatus/profile.json5`
3. `/Library/Application Support/Nullarc/status-profile.json5`
4. `/Library/Application Support/NullArcStatus/profile.json5`
5. On a NullArc/Phx host (PhxBringup, PhxAccel or `debug.phx_*` sysctls present), the bundled `nullarc-thinkbook-780m.json5` profile.

After changing a profile, quit the app and open it again.

## Format

The file is JSON5: it may have comments, unquoted keys and trailing commas. The top level is an object:

| Key | Description |
|---|---|
| `schema` | Must be `1`. |
| `device` | The device's appearance. |
| `platform` | The operating system or firmware project the device runs. |
| `hardware` | Sources of readings. |
| `controls` | The device's own quick controls. |
| `boot_switch` | Restarting into other operating systems. |
| `default_prefs` | Default settings on this device. |

Everything except `schema` is optional. Unknown keys are ignored and written to the system log (subsystem `com.nullarc.status`, category `profile`); `log stream --predicate 'subsystem == "com.nullarc.status"'` shows them.

### Values by language

Text that the app shows (the names of controls and boot targets, `cluster_names`, `upgrade`) may be a single value or an object by language, such as `{ en: "Auto-Rotate", "zh-Hans": "自动旋转" }`. The app takes the one that best matches the user's preferred languages, else `en`.

## Sources

Each entry of `hardware` is a source, written in one of three ways:

- **A constant**: a number or a string, such as `gpu_name: "Adreno 830"`.
- **A sysctl**: `{ sysctl: "<name>", scale: <factor> }`. Reads a 32-bit or 64-bit integer and multiplies it by `scale` (default 1).
- **An IORegistry property**: `{ iokit: "<class>", key: "<property>", scale: <factor> }`. Takes the first service of that IOKit class, reads its property and multiplies it by `scale`.
  - `/` in `key` names a member of a dictionary, such as `IODisplayParameters/brightness`.
  - `{i}` in `key` expands to 0, 1, 2 and on, for as long as the service has that property (at most 16): one value per CPU cluster, for example.
  - The property may be a number or a boolean, or a dictionary with `min`, `max` and `value` (as display parameters are), which reads as a percentage.

A service or sysctl that is not found is not an error: the row or part of a row it feeds is not shown. The app looks again at every refresh and keeps the service once it finds it, so a driver that loads after the app is fine. When a service is found but one reading fails, that item shows `--`.

## device

| Key | Description |
|---|---|
| `symbol` | The SF Symbols name of the icon at the top left of the panel, such as `ipad.landscape`. By default `laptopcomputer` on a Mac with a battery, `desktopcomputer` otherwise. |
| `name` | Optional localized display name for the panel header, such as `{ en: "ThinkBook 16 G6+ AHP", "zh-Hans": "ThinkBook 16 G6+ AHP" }` (NullArcStatus addition). |

Without `name`, the device name is the `product-name` of the device tree's `/product` node, else `hw.model`.

## platform

Describes the operating system or firmware project the device runs. Everything else follows from these keys:

| Key | Description |
|---|---|
| `github` | The project's GitHub repository, `owner/name`. The name is the project's name and the owner its author, shown in the panel's title row and in About; the author pill opens the project's page; updates and release notes come from the repository's Releases. |
| `directory` | The directory of the installed release. The first line of `VERSION` is the version, optionally followed by `commit=<commit>`; `NOTICE` is linked as the third-party notices in About. With a version, the title row shows a version pill and the app checks for new versions of the project. |
| `upgrade` | The path of the upgrade guide in the repository, with an anchor if needed, by language if needed, such as `docs/INSTALL.en.md#upgrade`. The Upgrade Guide button in the release notes window opens it. |
| `manages_app` | `true` when the project installs, starts and updates ErhaiStatus: the panel then has no Open at Login, and the app does not check for its own new versions. |

## hardware

Frequencies are in MHz, temperatures in °C, the speed limit and brightness in percent. A maximum, limit or speed limit of 0 or less counts as not set.

| Slot | Unit | Where it shows |
|---|---|---|
| `cluster_freq` | MHz, one per cluster (with `{i}`) | The cluster frequencies at the bottom of the CPU card, and one row per cluster when expanded. Frequencies show per cluster only with this slot. |
| `cluster_max_freq` | MHz, one per cluster | Orders the clusters, fastest first; the limit of each cluster when there is no `cluster_limit_freq`. |
| `cluster_limit_freq` | MHz, one per cluster | Each cluster's current limit, shown as "current / limit GHz". |
| `cpu_temp` | °C | The bottom of the CPU card. |
| `cpu_speed_limit` | % | Cap in the power card's Thermal row. |
| `gpu_name` | string | The GPU row of the hardware card. Without it, the model IOAccelerator reports. |
| `gpu_max_freq` | MHz | The GPU row's frequency. |
| `gpu_limit_freq` | MHz | The GPU's current frequency limit. Shown as "limit / maximum MHz" only while it is below the maximum; otherwise the row shows the maximum alone. |
| `gpu_irq` | true when non-zero | When true, the GPU row ends in `IRQ`. |
| `gpu_temp` | °C | The GPU row. |
| `skin_temp` | °C | Body in the power card's Thermal row. |
| `refresh_rate` | Hz | The Display row's refresh rate, in place of the display mode's. |
| `brightness` | % | The Display row's brightness. |

Three more keys are not sources:

| Key | Description |
|---|---|
| `cluster_names` | The names of the CPU clusters, fastest first, by language if needed. Without it, the system's `hw.perflevelN.name`. |
| `network_classes` | Maps IOKit class names of network controllers to `wifi`, `ethernet`, `usb` or `cellular`. When an interface's service or one of its ancestors is such a class, the network card shows that kind. Other interfaces go by the type the system reports. |
| `fast_charge` | Text that, found in the charger's description (in any case), marks fast charging. An input or a charger rating of 18 W or more also counts as fast. |

## controls

An array of switches, shown among the panel's quick controls and optionally as their own menu bar items. There is one kind for now: `preference-toggle`, which turns a boolean in a preferences domain on and off.

| Key | Description |
|---|---|
| `id` | The identifier, also used for the control's placement in `default_prefs`. |
| `kind` | `preference-toggle`. |
| `label` | The name shown, by language if needed. |
| `symbol` | An SF Symbols name, by default `switch.2`. |
| `domain` | The preferences domain, such as `org.example.daemon`. |
| `key` | The boolean key in that domain. |
| `invert` | When `true`, the switch is on while the key is false. |
| `notify` | An optional Darwin notification name: posted after a change, and on receipt the app reads the key again. |

An entry without `id`, `label`, `domain` or `key` is ignored.

## boot_switch

Shows Restart to … buttons at the bottom of the panel. The app writes the target into a property of an IOKit service and asks loginwindow to restart normally; the device's firmware or boot loader then reads the request.

| Key | Description |
|---|---|
| `iokit` | The IOKit class that takes the request. |
| `request` | The property the target's `id` is written to. |
| `pending` | The property that holds the pending request, a target `id`. While a request is pending, the panel shows "Next Boot: …" and a Cancel button. |
| `cancel_value` | What Cancel writes to `request`. |
| `targets` | The targets, below. |

Each target:

| Key | Description |
|---|---|
| `id` | What is written to `request`. |
| `label` | The name shown, by language if needed. By default the `id`. |
| `present` | An optional boolean property of the same service; when it is false the target is not shown, for a system that is not installed, for example. |
| `symbol` | The button's icon, by default `arrow.clockwise.circle`. |
| `button` | When `false`, no button: the name only shows while such a request, made elsewhere, is pending. |

Without any of the first five keys, or with no targets, the whole `boot_switch` is ignored.

## default_prefs

Default settings on this device, over the app's built-in ones. What the user changed still wins; Reset Defaults returns to these values.

| Key | Type | Built-in | Description |
|---|---|---|---|
| `ShowCPU` | boolean | yes | CPU usage in the menu bar. |
| `ShowMemory` | boolean | yes | Memory usage in the menu bar. |
| `ShowBarNetwork` | boolean | yes | Network throughput in the menu bar. |
| `ShowPower` | boolean | yes | Charging power in the menu bar. |
| `ShowPowerOnBattery` | boolean | no | The system's draw in the menu bar on battery. |
| `BarNetDualStacked` | boolean | no | Upload and download in two rows. |
| `ShowPanelCompute` | boolean | yes | CPU and memory in the panel. |
| `ShowPanelNetwork` | boolean | yes | Network in the panel. |
| `ShowPanelPower` | boolean | yes | Power and thermal in the panel. |
| `ShowPanelBootSwitch` | boolean | yes | Restarting into other systems in the panel. |
| `ExpandAllDetails` | boolean | no | The panel opens with every parameter shown. |
| `ReverseMouseScroll` | boolean | no | Reversed scrolling for mice. |
| `ReverseTrackpadScroll` | boolean | no | Reversed scrolling for trackpads. |
| `RefreshIntervalSec` | number | 2 | The menu bar's refresh interval: 1, 2, 5 or 10. The open panel refreshes every second. |
| `ShowControl.<id>` | boolean | yes | The control in the panel. |
| `BarControl.<id>` | boolean | no | The control as its own menu bar item. |

`<id>` is an `id` from `controls`, or `keep-awake`, `reverse-mouse` or `reverse-trackpad` for the built-in controls.
