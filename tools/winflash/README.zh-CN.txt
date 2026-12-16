tinySpec C3 中文版 · Windows 便携刷机工具

1. 把 ZIP 完整解压。支持 Windows 10/11 x64；无需安装 Python。
2. 设备须已装兼容的 tinySpec C3 Runtime（当前发布目标为 Runtime r6），并正常开机。用 USB 数据线连接，关闭占用串口的串口助手。
3. 双击 Flash-TinySpec.cmd，选 COM 端口。工具先检查设备型号、Runtime API、应用空间和软件包，再显示当前版本与目标版本。
4. 核对无误后输入 FLASH。写入时不要拔线、关闭窗口或让电脑休眠。成功时会回读目标版本，并确认应用正在运行。

检查（命令行）：Flash-TinySpec.cmd --self-test 只核验本地软件包；--list 只枚举串口。刷写时可加 --port COM5，但仍需手动确认。
只更新 App，不写 Runtime、IAP、校准区或其他分区；不用于空板和救砖。默认不降级。
若未确认启动或写入中断，请先检查设备当前版本与状态，不要反复重刷。

