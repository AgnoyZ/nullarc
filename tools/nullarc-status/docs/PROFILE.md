<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 设备配置

[English](PROFILE.en.md)

设备配置是一个可选的 JSON5 文件，给 NullArcStatus 加上某台设备自己的信息：macOS 自带接口读不到的读数、设备自己的开关、重启到其他系统的按钮，以及这台设备上的默认设置。没有配置时，NullArcStatus 只显示每台 Mac 都有的内容。

NullArcStatus 内置了 NullArc / ThinkBook 16 G6+ AHP（AMD Ryzen 7 8845H + Radeon 780M）的默认配置：
`resources/profiles/nullarc-thinkbook-780m.json5`。在没有用户配置的 NullArc/Phx 主机上自动加载。一加平板 2 Pro 的
配置保留为完整 schema 示例：[examples/onepluspad-2pro.json5](examples/onepluspad-2pro.json5)，其中一加专属开关和
多系统切换仍只通过配置启用。

## 查找顺序

App 启动时读一次配置，按下面的顺序取第一个能读到、`schema` 为 1 的文件：

1. 启动参数 `-ProfilePath <路径>` 指定的文件。给了这个参数就只读它，不再看下面几处；给 `/dev/null` 就是不用配置。
2. `~/Library/Application Support/NullArcStatus/profile.json5`
3. `/Library/Application Support/Nullarc/status-profile.json5`
4. `/Library/Application Support/NullArcStatus/profile.json5`
5. 在 NullArc/Phx 主机（存在 PhxBringup、PhxAccel 或 `debug.phx_*` sysctl）上，使用内置的 `nullarc-thinkbook-780m.json5`。

改了配置要退出 App 再打开。

## 文件格式

文件是 JSON5：可以写注释，键可以不加引号，可以有结尾逗号。顶层是一个对象：

| 键 | 说明 |
|---|---|
| `schema` | 必须是 `1`。 |
| `device` | 设备的外观。 |
| `platform` | 设备所用系统或固件项目的信息。 |
| `hardware` | 读数的数据源。 |
| `controls` | 设备自己的快捷开关。 |
| `boot_switch` | 重启到其他系统。 |
| `default_prefs` | 这台设备上的默认设置。 |

除 `schema` 外都可以省略。不认识的键会被忽略，并写进系统日志（子系统 `com.nullarc.status`，类别 `profile`），可以用 `log stream --predicate 'subsystem == "com.nullarc.status"'` 查看。

### 按语言给值

需要显示的文字（开关和启动目标的名字、`cluster_names`、`upgrade`）可以直接写一个值，也可以写成按语言分的对象，例如 `{ en: "Auto-Rotate", "zh-Hans": "自动旋转" }`。App 取最符合用户语言偏好的那一项，没有时用 `en`。

## 数据源

`hardware` 里的每一项都是一个数据源，有三种写法：

- **常量**：一个数字或字符串，例如 `gpu_name: "Adreno 830"`。
- **sysctl**：`{ sysctl: "<名字>", scale: <倍数> }`。读出 32 位或 64 位整数，乘以 `scale`（默认 1）。
- **IORegistry 属性**：`{ iokit: "<类名>", key: "<属性>", scale: <倍数> }`。取这个 IOKit 类的第一个服务，读它的属性，乘以 `scale`。
  - `key` 可以用 `/` 取字典里的成员，例如 `IODisplayParameters/brightness`。
  - `key` 里的 `{i}` 依次展开为 0、1、2……，一直到服务上没有这个属性为止（最多 16 个），用于每个 CPU 簇一个值的数据。
  - 属性可以是数字或布尔值；也可以是含 `min`、`max`、`value` 的字典（显示参数的写法），这时读成百分比。

找不到的服务或 sysctl 不报错：它对应的行或片段不显示。App 每次刷新都会再找一次，找到后就一直用它，所以驱动比 App 晚加载也没关系。服务找到了但某次读取失败时，那一项显示 `--`。

## device

| 键 | 说明 |
|---|---|
| `symbol` | 面板左上角图标用的 SF Symbols 名字，例如 `ipad.landscape`。默认是有电池的 Mac 用 `laptopcomputer`，其他用 `desktopcomputer`。 |
| `name` | 可选的本地化显示名，显示在面板标题行，例如 `{ en: "ThinkBook 16 G6+ AHP", "zh-Hans": "ThinkBook 16 G6+ AHP" }`（NullArcStatus 新增）。 |

没有 `name` 时，设备名取自设备树的 `/product` 节点的 `product-name`，没有时用 `hw.model`。

## platform

描述设备所用的系统或固件项目。所有值都从下面几项推出来：

| 键 | 说明 |
|---|---|
| `github` | 项目的 GitHub 仓库，`所有者/名字`。名字作为项目名，所有者作为作者，显示在面板标题行和“关于”里；作者胶囊打开项目主页；更新检查和更新日志取这个仓库的 Releases。 |
| `directory` | 已安装版本的目录。`VERSION` 第一行是版本号，其后可以有 `commit=<提交号>`；`NOTICE` 作为第三方声明链接到“关于”里。有版本号时，面板标题行显示版本胶囊，并检查这个项目的新版本。 |
| `upgrade` | 升级说明在仓库里的路径（可以带锚点），可以按语言给，例如 `docs/INSTALL.md#升级`。更新日志窗口里的“升级说明”按钮打开它。 |
| `manages_app` | 为 `true` 时，ErhaiStatus 由这个项目安装、启动和更新：面板里不显示“登录时打开”，也不检查 ErhaiStatus 自己的新版本。 |

## hardware

频率的单位是 MHz，温度是 °C，限幅和亮度是百分比。“上限”类的值（各种最大频率和上限频率、限幅）为 0 或负数时当作没有设置。

| 槽 | 单位 | 显示在哪里 |
|---|---|---|
| `cluster_freq` | MHz，每簇一个（用 `{i}`） | CPU 卡底部的各簇频率，展开后每簇一行。有这一项时才按簇显示频率。 |
| `cluster_max_freq` | MHz，每簇一个 | 决定簇的顺序（最快的在前）；没有 `cluster_limit_freq` 时作为每簇的上限。 |
| `cluster_limit_freq` | MHz，每簇一个 | 每簇当前的上限，显示为“当前 / 上限 GHz”。 |
| `cpu_temp` | °C | CPU 卡底部。 |
| `cpu_speed_limit` | % | 电源卡“温控”行的“限幅”。 |
| `gpu_name` | 字符串 | 硬件卡的 GPU 行。没有时用 IOAccelerator 报告的型号。 |
| `gpu_max_freq` | MHz | GPU 行的频率。 |
| `gpu_limit_freq` | MHz | GPU 当前的频率上限。只有它低于最大频率时才显示成“上限 / 最大 MHz”，否则只显示最大频率。 |
| `gpu_irq` | 非 0 为真 | 为真时 GPU 行末尾显示 `IRQ`。 |
| `gpu_temp` | °C | GPU 行。 |
| `skin_temp` | °C | 电源卡“温控”行的“机身”。 |
| `refresh_rate` | Hz | 屏幕行的刷新率，取代显示模式报告的值。 |
| `brightness` | % | 屏幕行的亮度。 |

另外三项不是数据源：

| 键 | 说明 |
|---|---|
| `cluster_names` | CPU 簇的名字，最快的在前，可以按语言给。没有时用系统的 `hw.perflevelN.name`。 |
| `network_classes` | 把网络控制器的 IOKit 类名映射到 `wifi`、`ethernet`、`usb` 或 `cellular`。网卡的服务或它的上级是这个类时，网络卡按这一类显示。其他网卡按系统报告的类型判断。 |
| `fast_charge` | 充电器描述里出现这段文字（不分大小写）时算作快充。另外，输入功率或充电器额定功率达到 18 W 也算快充。 |

## controls

一个数组，每项是一个开关，显示在面板的快捷开关里，也可以单独放到菜单栏。目前只有一种：`preference-toggle`，开关一个偏好设置里的布尔值。

| 键 | 说明 |
|---|---|
| `id` | 标识，同时用于 `default_prefs` 里的显示位置。 |
| `kind` | `preference-toggle`。 |
| `label` | 显示的名字，可以按语言给。 |
| `symbol` | SF Symbols 名字，默认 `switch.2`。 |
| `domain` | 偏好设置的域，例如 `org.example.daemon`。 |
| `key` | 这个域里的布尔键。 |
| `invert` | 为 `true` 时，键为假表示开关打开。 |
| `notify` | 可选的 Darwin 通知名。切换后发出这个通知；收到这个通知时重新读取键值。 |

缺 `id`、`label`、`domain` 或 `key` 的项会被忽略。

## boot_switch

在面板底部显示“重启到……”按钮。App 把目标写进一个 IOKit 服务的属性，再请 loginwindow 正常重启；之后由设备的固件或引导程序读这个请求。

| 键 | 说明 |
|---|---|
| `iokit` | 接收请求的 IOKit 类。 |
| `request` | 写入目标 `id` 的属性名。 |
| `pending` | 读出已挂起请求的属性名，值是目标 `id`。有挂起的请求时，面板显示“下次启动：……”和“取消”按钮。 |
| `cancel_value` | 取消时写入 `request` 的值。 |
| `targets` | 目标数组，见下。 |

每个目标：

| 键 | 说明 |
|---|---|
| `id` | 写入 `request` 的值。 |
| `label` | 显示的名字，可以按语言给。默认用 `id`。 |
| `present` | 可选的布尔属性名，在同一个服务上。为假时不显示这个目标，例如没装的系统。 |
| `symbol` | 按钮图标，默认 `arrow.clockwise.circle`。 |
| `button` | 为 `false` 时不显示按钮，只在别处发起了这个请求、它挂起时显示名字。 |

前五项缺一项、或者 `targets` 为空时，整个 `boot_switch` 被忽略。

## default_prefs

这台设备上的默认设置，覆盖 App 的内置默认值。用户改过的项仍以用户为准；“恢复默认”回到这里的值。

| 键 | 类型 | 内置默认 | 说明 |
|---|---|---|---|
| `ShowCPU` | 布尔 | 是 | 菜单栏显示 CPU 占用。 |
| `ShowMemory` | 布尔 | 是 | 菜单栏显示内存占用。 |
| `ShowBarNetwork` | 布尔 | 是 | 菜单栏显示网速。 |
| `ShowPower` | 布尔 | 是 | 菜单栏显示充电功率。 |
| `ShowPowerOnBattery` | 布尔 | 否 | 用电池时菜单栏显示整机功耗。 |
| `ShowBarGpu` | 布尔 | 否 | 菜单栏显示 GPU 占用 / 显存（内置 NullArc 配置默认开启）。 |
| `ShowPanelGpu` | 布尔 | 是 | 面板显示 GPU 与显存卡片。 |
| `ShowPanelNullArc` | 布尔 | 是 | 存在 Phx 遥测时显示 NullArc 驱动卡片。 |
| `ShowHTCores` | 布尔 | 否 | CPU 每核网格显示全部超线程，而不是按物理核折叠。 |
| `BarNetDualStacked` | 布尔 | 否 | 网速分上下两排显示。 |
| `ShowPanelCompute` | 布尔 | 是 | 面板显示 CPU 与内存。 |
| `ShowPanelNetwork` | 布尔 | 是 | 面板显示网络。 |
| `ShowPanelPower` | 布尔 | 是 | 面板显示电源与温控。 |
| `ShowPanelBootSwitch` | 布尔 | 是 | 面板显示重启到其他系统。 |
| `ExpandAllDetails` | 布尔 | 否 | 面板默认展开全部参数。 |
| `ReverseMouseScroll` | 布尔 | 否 | 鼠标滚动反向。 |
| `ReverseTrackpadScroll` | 布尔 | 否 | 触控板滚动反向。 |
| `RefreshIntervalSec` | 数字 | 2 | 菜单栏刷新间隔，取 1、2、5、10 之一。面板打开时每秒刷新。 |
| `ShowControl.<id>` | 布尔 | 是 | 开关显示在面板里。 |
| `BarControl.<id>` | 布尔 | 否 | 开关单独显示在菜单栏。 |

`<id>` 是 `controls` 里的 `id`，或内置开关的 `keep-awake`、`reverse-mouse`、`reverse-trackpad`。
