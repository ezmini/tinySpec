# tinySpec SDK

## catxuan v.118

| 光谱分析 | 玻璃及滤镜 |
| --- | --- |
| ![catxuan v.118 光谱分析](Docs/images/catxuan-v118-spectrum.png) | ![catxuan v.118 玻璃及滤镜](Docs/images/catxuan-v118-glass.png) |
| **UV 截止（已锁定）** | **测光表** |
| ![catxuan v.118 UV 截止锁定状态](Docs/images/catxuan-v118-uv.png) | ![catxuan v.118 测光表](Docs/images/catxuan-v118-meter.png) |

*以上画面由 catxuan v.118 固件界面代码渲染，使用模拟读数，并非实机测量截图。*

本仓库包含完整 hello App 源码、公共 SDK、主机客户端、最小示例和匹配的 Runtime 二进制；不包含 Runtime/IAP 实现。由完整工程的 `make sdk-export` 生成。

适配 **tinySpec C3 / Runtime r6**。长按依次切换以下模式，冷启动恢复上次保存的页面。

| 模式 | catxuan v.118 功能 |
| --- | --- |
| 光谱分析 | 对最近 1 秒的采样先做平均，再归一化显示光谱曲线；照度、EV100、色温和显色读数每 120 ms 平滑刷新。 |
| 玻璃及滤镜 | 捕获参考光源后对照查看透射曲线；锁定时曲线和数值一起冻结。 |
| UV 截止 | LTR390 测宽带 UV，395 和 410 nm 由光谱估算。锁定时冻结读数与条形指示，并在顶部显示黄色「已锁定」；再次单击恢复实时。 |
| 测光表 | EV、快门标尺和推荐组合随读数及 ISO 变化刷新，支持显示 0.1 EV 的更新；推荐光圈和快门的绿色刻线加宽至 7 像素。 |

## 版本升级记录

| 版本 | 变化 |
| --- | --- |
| catxuan v.118（2026-12-16） | 合并 v.117–v.118：优化光谱读数刷新与测光标尺，完善玻璃滤镜和 UV 锁定反馈。 |
| catxuan v.116（2026-12-16） | 中文测光表采用线性曝光推荐，保留读数与标尺的局部刷新。 |
| catxuan v.112（2026-12-16） | 引入光谱滑动平均、双传感器 UV 采集和页面记忆；适配 Runtime r6。 |
| v94（上游基线） | 原始 SDK 随附 hello v94 和 Runtime r6。 |

同一功能的试验版和迭代细节见 [开发历史版本.md](开发历史版本.md)。

## Windows USB 刷机

[下载 catxuan v.118 便携刷机工具（Windows x64 ZIP）](https://github.com/ezmini/tinySpec/releases/tag/catxuan-v118-winflash)

完整解压后双击 **Flash-TinySpec.cmd**，选择 USB 串口，核对版本后输入 **FLASH**。包内带中文版 v.118 应用和运行环境，无需另装 Python。工具仅替换已能正常启动 Runtime 的 tinySpec C3 的 App，不写 Runtime、IAP 或校准区，也不支持空板。发布包通过离线自检和模拟刷写流程测试，尚未实机试刷。

从已有的 XAPP 重新打包见 [Windows 打包脚本](tools/winflash/build.ps1)，需 PowerShell 7.2 及同次构建输出的 package.json。

## 安装与开发

```sh
git clone git@github.com:OrvynAI/tinySpec.git
cd tinySpec
```

在仓库目录执行下面的命令。

安装 Python 依赖及与 `sdk.json` 匹配的 `riscv32-esp-elf` 工具链；编译 App 不需要 ESP-IDF、Runtime 源码或 Runtime ELF。

```sh
python3 -m pip install -r requirements.txt
make verify
make app-build APP=minimal GCC=/path/to/riscv32-esp-elf-gcc
make app-build APP=hello GCC=/path/to/riscv32-esp-elf-gcc
make app-install APP=hello PORT=/dev/cu.usbmodemXXXX
make app-start PORT=/dev/cu.usbmodemXXXX
```

只有一个 App 槽。安装示例会替换官方 App，重新安装 hello 可恢复官方界面。安装后不会额外启动；下次重启按 App 的自动启动设置处理。

通过设备现有 IAP 升级本发行包的 Runtime：

```sh
make runtime-install PORT=/dev/cu.usbmodemXXXX
```

无需编译、无需 ROM 下载、不刷 Bootloader/IAP。命令核对发行包哈希和设备启动契约，经 IAP 只更新 Runtime 前缀，保留 App 尾槽。保留字节不保证旧 App 与新 Runtime 兼容；详见 [Runtime 升级](Docs/RUNTIME_UPDATE.md)。

- [开发与发布](Docs/SDK.md)
- [API 与生命周期](Docs/SDK_API.md)
- [电脑端蓝牙、Wi-Fi 与 USB 控制工具](Docs/HOST_SDK.md)
- [第三方资源](Docs/SDK_THIRD_PARTY.md)
- [许可证范围](sdk/LICENSING.md)

当前原生 App 与 Runtime 共用地址空间，适用于可信开发者。`SHA256SUMS.json` 用于检查文件完整性，不是发行者签名。

电脑端可执行 `python3 tools/control.py --help`；安装 `python3 -m pip install -e '.[ble]'` 后使用统一的 `tinyspec` 命令。可单独打包/安装轻量主机客户端，无需字体源和固件，更新时另用 `--release` 指定SDK发行目录。
