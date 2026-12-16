
#!/usr/bin/env python3
"""Windows USB updater for the existing tinySpec C3 Runtime's App slot."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import sys
from types import SimpleNamespace

import device
from app_pack import HEADER, header_valid
from serial.tools.list_ports import comports

ROOT = Path(__file__).resolve().parents[1]
VID_PID = (0x303A, 0x1001)
APP_ID = 0x1001


def load_package(root=ROOT):
    sdk = json.loads((root / "sdk.json").read_text(encoding="utf-8"))
    package = json.loads((root / "winflash-package.json").read_text(encoding="utf-8"))
    name = package["file"]
    if not re.fullmatch(r"hello-v[0-9]+-zh\.xapp", name):
        raise ValueError("刷机包文件名无效。")
    data = (root / name).read_bytes()
    if len(data) < HEADER.size or hashlib.sha256(data).hexdigest() != package["sha256"]:
        raise ValueError("应用文件长度或 SHA-256 校验失败，请重新下载。")
    header = HEADER.unpack_from(data)
    if (header[18] != APP_ID or header[19] != package["app_version"] or
            header[6] != len(data) or not header_valid(header, sdk["profile"], sdk["ram_base"])):
        raise ValueError("应用版本、机型或 XAPP 包头与发布信息不一致。")
    return sdk, header, data


def ports():
    return sorted(
        (p for p in comports() if (p.vid, p.pid) == VID_PID
         and re.fullmatch(r"COM[1-9][0-9]*", p.device, re.I)),
        key=lambda p: int(p.device[3:]),
    )


def target_port(available, requested=None, prompt=input):
    if not available:
        raise ValueError("没有找到 tinySpec 的 USB Serial/JTAG 串口。请检查数据线、驱动与连接。")
    if requested:
        matches = [p for p in available if p.device.upper() == requested.upper()]
        if len(matches) != 1:
            raise ValueError("指定端口不在 USB Serial/JTAG 候选列表。先运行 --list。")
        return matches[0]
    for i, port in enumerate(available, 1):
        print(f"  {i}. {port.device}", flush=True)
    value = prompt("输入端口序号（回车取消）：").strip()
    if not value:
        return None
    if not re.fullmatch(r"[0-9]{1,4}", value) or not 1 <= int(value) <= len(available):
        raise ValueError("无效端口序号，未发起刷写。")
    return available[int(value) - 1]


class ProgressClient(device.Client):
    total = 0
    reported = -1

    def request(self, cmd, payload=b"", timeout=5):
        reply = super().request(cmd, payload, timeout)
        if cmd == 0x42 and self.total and len(payload) >= 4:
            written = int.from_bytes(payload[:4], "little") + len(payload) - 4
            percent = min(100, written * 100 // self.total)
            if percent >= self.reported + 5 or percent == 100:
                self.reported = percent
                print(f"写入 {percent}% （{written}/{self.total} 字节）", flush=True)
        return reply


def flash(client, sdk, header, data, confirm=input):
    identity = client.identity()
    if identity["mode"] != 2:
        raise ValueError("设备不在 Runtime 模式；本工具不写 IAP 或 Runtime。")
    if client.verify_product(identity) is None:
        raise ValueError("无法确认设备型号，请使用已安装且能正常运行的 tinySpec C3 Runtime。")
    info = client.app_info()
    if (identity["ram"] != sdk["ram_base"] or info["capacity"] < len(data)
            or not header_valid(header, dict(sdk["profile"], api_version=info["api"]),
                                identity["ram"], info["capabilities"])):
        raise ValueError("设备的应用空间、Runtime API 或功能与该应用包不兼容。")
    current = f"v.{info['app_version']}" if info["valid"] else "无有效应用"
    print(f"设备 {client.port}：{current} → catxuan v.{header[19]}")
    if info["valid"] and info["app_version"] > header[19]:
        raise ValueError("设备应用更新，默认不降级。")
    if confirm("只会替换 App；请勿拔线。输入 FLASH 开始，其它输入取消：").strip() != "FLASH":
        print("已取消，没有写入。")
        return False
    client.total = len(data)
    result = device.install_app(client, data, identity, info)
    print("已写入并回读版本，正在启动应用…", flush=True)
    final = device.start_app(client, result)
    if (not final["valid"] or not final["running"] or final["app_id"] != APP_ID
            or final["app_version"] != header[19]):
        raise ValueError("已执行写入，但无法确认目标版本正在运行。请先检查设备状态，不要盲目重刷。")
    print(f"成功：catxuan v.{final['app_version']} 正在运行。")
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    modes = ap.add_mutually_exclusive_group()
    modes.add_argument("--list", action="store_true", help="只枚举 USB 串口，不发送设备命令")
    modes.add_argument("--self-test", action="store_true", help="只校验本地包，不接触 USB")
    ap.add_argument("--port", help="指定 COM 端口，仍需输入 FLASH 确认")
    args = ap.parse_args()
    if args.list:
        candidates = ports()
        for p in candidates:
            print(p.device)
        if not candidates:
            print("未找到 USB Serial/JTAG 候选设备。")
        return
    sdk, header, data = load_package()
    print(f"tinySpec C3 Windows 刷机工具 / catxuan v.{header[19]}")
    if args.self_test:
        print(f"自检通过：XAPP 头、版本和 SHA-256 一致（{len(data)} 字节）；未访问串口。")
        return
    port = target_port(ports(), args.port)
    if port is None:
        print("已取消，没有写入。")
        return
    ns = SimpleNamespace(p=sdk["profile"], port=port.device, baud=115200,
                         stop_timeout=10, connect_timeout=15)
    client = ProgressClient(ns, expected_serial=port.serial_number)
    try:
        if not client.native_usb:
            raise ValueError("串口上的 USB 产品身份已变化，未刷写。")
        flash(client, sdk, header, data)
    finally:
        client.close()


if __name__ == "__main__":
    try:
        main()
    except (EOFError, KeyboardInterrupt):
        print("\n已中止。若已开始写入，请先检查实际版本再重试。", file=sys.stderr)
        sys.exit(130)
    except (OSError, ValueError, KeyError, RuntimeError) as error:
        print(f"\n未确认刷机成功：{error}", file=sys.stderr)
        print("若已开始写入，请先检查设备状态和版本，不要连续重刷。", file=sys.stderr)
        sys.exit(1)

