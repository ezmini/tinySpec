> **后续维护已迁至团队仓库。** [前往 catxuan-design/tinySpec](https://github.com/catxuan-design/tinySpec)

# tinySpec SDK

本仓库包含完整 hello App 源码、公共 SDK、主机客户端、最小示例和匹配的 Runtime 二进制；不包含 Runtime/IAP 实现。由完整工程的 `make sdk-export` 生成。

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
