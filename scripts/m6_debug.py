#!/usr/bin/env python3
"""BLDC M6 的 Windows 构建、烧录和安全 GDB 调试入口。"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import struct
import socket
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Optional

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build" / "Debug"
LOG_DIR = ROOT / "build" / "debug_logs"
MOTION_LOCK = LOG_DIR / "motion_pending.json"
BUNDLES = Path(os.environ.get("LOCALAPPDATA", "")) / "stm32cube" / "bundles"


def newest(pattern: str) -> Optional[Path]:
    """从已安装的 Cube bundle 中选取版本目录最高的工具。"""
    candidates = list(BUNDLES.glob(pattern))
    candidates = [path for path in candidates if path.is_file()]
    if not candidates:
        return None
    return sorted(candidates, key=lambda p: (p.parent.parent.name, p.parent.parent.parent.name), reverse=True)[0]


def cache_value(key: str) -> Optional[str]:
    cache = BUILD / "CMakeCache.txt"
    if not cache.is_file():
        return None
    match = re.search(rf"^{re.escape(key)}:[^=]*=(.*)$", cache.read_text(encoding="utf-8", errors="replace"), re.M)
    return match.group(1).strip() if match else None


def discover() -> dict[str, Optional[Path]]:
    """优先复用本项目 CMake 缓存，再搜索 STM32Cube 已安装 bundle。"""
    gcc = Path(cache_value("CMAKE_C_COMPILER") or cache_value("CMAKE_ASM_COMPILER") or "")
    if not gcc.is_file():
        gcc = newest("gnu-tools-for-stm32/*/bin/arm-none-eabi-gcc.exe")
    bin_dir = gcc.parent if gcc and gcc.is_file() else None
    return {
        "cmake": newest("cmake/*/bin/cmake.exe") or (Path(shutil.which("cmake")) if shutil.which("cmake") else None),
        "ninja": Path(cache_value("CMAKE_MAKE_PROGRAM") or "") if Path(cache_value("CMAKE_MAKE_PROGRAM") or "").is_file() else newest("ninja/*/bin/ninja.exe"),
        "gcc": gcc if gcc and gcc.is_file() else None,
        "gdb": newest("gnu-gdb-for-stm32/*/bin/arm-none-eabi-gdb.exe") or newest("gnu-tools-for-stm32/*/bin/arm-none-eabi-gdb.exe"),
        "objcopy": (bin_dir / "arm-none-eabi-objcopy.exe") if bin_dir and (bin_dir / "arm-none-eabi-objcopy.exe").is_file() else newest("gnu-tools-for-stm32/*/bin/arm-none-eabi-objcopy.exe"),
        "programmer": newest("programmer/*/bin/STM32_Programmer_CLI.exe"),
        "server": newest("stlink-gdbserver/*/bin/ST-LINK_gdbserver.exe"),
    }


def emit_log(command: list[str], completed: subprocess.CompletedProcess[str], prefix: str) -> Path:
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    log = LOG_DIR / f"{datetime.now().strftime('%Y%m%d_%H%M%S_%f')}_{prefix}.log"
    log.write_text("COMMAND: " + subprocess.list2cmdline(command) + "\n\nSTDOUT:\n" + completed.stdout + "\nSTDERR:\n" + completed.stderr, encoding="utf-8")
    return log


def require_tool(tools: dict[str, Optional[Path]], name: str) -> Path:
    path = tools.get(name)
    if not path or not path.is_file():
        raise RuntimeError(f"未找到 {name}；请检查 STM32Cube 安装目录 {BUNDLES}")
    return path


def check_no_motion_lock() -> None:
    """运动任务锁存期间禁止连接目标、烧录或覆盖活动 ELF。"""
    if MOTION_LOCK.is_file():
        raise RuntimeError(f"检测到未清除的运动任务锁 {MOTION_LOCK}；确认电机已实际停止后，运行 m6_motion.py ack-stopped")


def run_logged(command: list[str], cwd: Path, timeout: int, label: str, env: Optional[dict[str, str]] = None) -> subprocess.CompletedProcess[str]:
    result = subprocess.run(command, cwd=cwd, env=env, text=True, encoding="utf-8", errors="replace", capture_output=True, timeout=timeout, check=False)
    log = emit_log(command, result, label)
    print(result.stdout, end="")
    if result.stderr:
        print(result.stderr, file=sys.stderr, end="")
    print(f"日志: {log}")
    if result.returncode:
        raise RuntimeError(f"命令退出码 {result.returncode}: {subprocess.list2cmdline(command)}")
    return result


def command_discover(_: argparse.Namespace) -> int:
    tools = discover()
    print(f"项目: {ROOT}")
    for name, path in tools.items():
        print(f"{name:10} {path if path else '未找到'}")
    print(f"cmake_cache {BUILD / 'CMakeCache.txt' if (BUILD / 'CMakeCache.txt').is_file() else '尚无缓存'}")
    if tools["gdb"]:
        try:
            result = subprocess.run([str(tools["gdb"]), "--batch", "-nx", "-q", "-ex", "python print('GDB_PYTHON=1')"], capture_output=True, text=True, timeout=8)
            print("gdb_python " + ("可用" if "GDB_PYTHON=1" in result.stdout and result.returncode == 0 else "不可用"))
        except (OSError, subprocess.TimeoutExpired):
            print("gdb_python 探测失败")
    return 0


def command_build(_: argparse.Namespace) -> int:
    check_no_motion_lock()
    tools = discover()
    cmake = require_tool(tools, "cmake")
    ninja = require_tool(tools, "ninja")
    gcc = require_tool(tools, "gcc")
    objcopy = require_tool(tools, "objcopy")
    env = os.environ.copy()
    # 只对本次 CMake 子进程设置工具目录，不改系统或用户 PATH。
    env["PATH"] = str(gcc.parent) + os.pathsep + str(ninja.parent) + os.pathsep + str(cmake.parent) + os.pathsep + env.get("PATH", "")
    configure = [str(cmake), "-S", str(ROOT), "-B", str(BUILD), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Debug", f"-DCMAKE_TOOLCHAIN_FILE={ROOT / 'cmake' / 'gcc-arm-none-eabi.cmake'}", f"-DCMAKE_MAKE_PROGRAM={ninja}", f"-DCMAKE_OBJCOPY={objcopy}"]
    run_logged(configure, ROOT, 120, "configure", env)
    run_logged([str(cmake), "--build", str(BUILD), "--parallel"], ROOT, 240, "build", env)
    outputs = [BUILD / "BLDC_M6_Drive.elf", BUILD / "BLDC_M6_Drive.hex", BUILD / "BLDC_M6_Drive.bin"]
    missing = [str(path) for path in outputs if not path.is_file()]
    if missing:
        raise RuntimeError("构建输出缺失: " + ", ".join(missing))
    for path in outputs:
        print(f"输出: {path} ({path.stat().st_size} bytes)")
    return 0


def command_doctor(args: argparse.Namespace) -> int:
    """探头版本必须真实可读。默认不复位、不访问目标，--target 只读向量表。"""
    check_no_motion_lock()
    check_no_stlink_server()
    cli = str(require_tool(discover(), "programmer"))
    for index in range(args.repeat):
        cmd = [cli, "-l", "st-link"]
        result = subprocess.run(cmd, capture_output=True, encoding="utf8", errors="replace", timeout=25)
        log = emit_log(cmd, result, "probe_version")
        output = result.stdout + result.stderr
        fw = re.search(r"ST-LINK FW\s*:\s*(V[0-9]+J[0-9]+[A-Z0-9]*)", output)
        error = re.search(r"DEV_[A-Z_]+", output)
        if result.returncode or error or not fw:
            print(f"第 {index+1} 次探头版本读取失败 {error[0] if error else '无有效版本'}。先检查探头 USB 和占用。日志 {log}")
            return 3
        print(f"第 {index+1} 次探头响应 {fw[1]}")
        if args.target:
            cmd = [cli, "-c", "port=SWD", "mode=HOTPLUG", "freq=950", "-r32", "0x08000000", "8"]
            r = subprocess.run(cmd, capture_output=True, encoding="utf8", errors="replace", timeout=20)
            log = emit_log(cmd, r, "target_read")
            if r.returncode or "0x410" not in r.stdout or not re.search(r"0x08000000\s*:", r.stdout, re.I):
                print(f"探头版本有效，目标板读取异常。检查供电、共地、SWD。日志 {log}")
                return 4
            print("目标 0x410 向量表可读")
    return 0


def command_flash(args: argparse.Namespace) -> int:
    # 烧录只由显式 `flash` 子命令触发，不连接或改变任何自动流程。
    tools = discover()
    check_no_motion_lock()
    cli = require_tool(tools, "programmer")
    check_no_stlink_server()
    elf = Path(args.elf).resolve() if args.elf else BUILD / "BLDC_M6_Drive.elf"
    if not elf.is_file():
        raise RuntimeError(f"ELF 不存在: {elf}；先显式执行 build")
    command = [str(cli), "-c", "port=SWD", "-d", str(elf), "-v", "-rst"]
    returncode = run_logged(command, ROOT, args.timeout, "flash")
    return returncode.returncode


def check_port_free(port: int) -> None:
    with socket.socket() as sock:
        sock.settimeout(0.3)
        if sock.connect_ex(("127.0.0.1", port)) == 0:
            raise RuntimeError(f"GDB 端口 {port} 已被占用；为保护现有会话，本工具不会连接或终止该进程")


def check_no_stlink_server() -> None:
    """存在任意 ST-LINK GDB server 时拒绝创建重复会话。"""
    if os.name != "nt":
        return
    result = subprocess.run(["tasklist", "/FO", "CSV", "/NH"], capture_output=True, text=True, timeout=5)
    if result.returncode == 0 and re.search(r'"ST-LINK_gdbserver\.exe"', result.stdout, re.I):
        raise RuntimeError("检测到已有 ST-LINK GDB server；为保护现有调试会话，本工具拒绝启动新的 server")


def server_context(tools: dict[str, Optional[Path]], port: int):
    """启动本次调用拥有的隐藏 GDB server，退出时仅回收自己的子进程。"""
    from contextlib import contextmanager

    @contextmanager
    def context():
        check_port_free(port)
        check_no_stlink_server()
        server = require_tool(tools, "server")
        programmer = require_tool(tools, "programmer")
        bin_dir = programmer.parent
        startupinfo = None
        flags = 0
        if os.name == "nt":
            startupinfo = subprocess.STARTUPINFO()
            startupinfo.dwFlags |= subprocess.STARTF_USESHOWWINDOW
            flags = subprocess.CREATE_NO_WINDOW
        args = [str(server), "-d", "-g", "-e", "-p", str(port), "-cp", str(bin_dir), "--frequency", "1000"]
        # 保留探头连接错误，便于区分 USB、SWD 和端口冲突。
        LOG_DIR.mkdir(parents=True, exist_ok=True)
        server_log = LOG_DIR / f"{datetime.now().strftime('%Y%m%d_%H%M%S_%f')}_server.log"
        with server_log.open("wb") as stream:
            proc = subprocess.Popen(args, cwd=ROOT, stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT, startupinfo=startupinfo, creationflags=flags)
        try:
            deadline = time.monotonic() + 12
            while time.monotonic() < deadline:
                if proc.poll() is not None:
                    raise RuntimeError(f"ST-LINK GDB server 在启动时退出 (code={proc.returncode})，详见 {server_log}")
                with socket.socket() as sock:
                    sock.settimeout(0.2)
                    if sock.connect_ex(("127.0.0.1", port)) == 0:
                        break
                time.sleep(0.15)
            else:
                raise RuntimeError("ST-LINK GDB server 未能监听预期端口")
            yield proc
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    # 此 Popen 对象确认是本脚本创建的子进程。
                    proc.kill()
                    proc.wait(timeout=3)
    return context()


def gdb_call(gdb: Path, port: int, script: str, timeout: int, label: str) -> subprocess.CompletedProcess[str]:
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", suffix=".gdb", delete=False) as file:
        file.write("set pagination off\nset confirm off\n")
        elf = BUILD / "BLDC_M6_Drive.elf"
        if elf.is_file():
            file.write(f'file "{elf.as_posix()}"\n')
        file.write(f"target extended-remote 127.0.0.1:{port}\n")
        file.write(script)
        file.write("\ndetach\nquit\n")
        path = Path(file.name)
    try:
        return run_logged([str(gdb), "--batch", "-nx", "-q", "-x", str(path)], ROOT, timeout, label)
    finally:
        path.unlink(missing_ok=True)


def gdb_read_mailbox(gdb: Path, port: int, timeout: int, label: str) -> tuple[int, int, int, int, int, list[int]]:
    fields = ", ".join(f"g_m6_debug_mailbox.rx[{index}]" for index in range(32))
    format_slots = " ".join(["%u"] * 32)
    script = (
        'printf "M6_META %u %u %u %u %u\\n", g_m6_debug_mailbox.seq, g_m6_debug_mailbox.done_seq, g_m6_debug_mailbox.status, g_m6_debug_mailbox.rx_len, g_m6_debug_mailbox.crc_status\n'
        f'printf "M6_RX {format_slots}\\n", {fields}\n'
    )
    result = gdb_call(gdb, port, script, timeout, label)
    meta = re.search(r"M6_META\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)", result.stdout)
    rx = re.search(r"M6_RX\s+" + r"\s+".join([r"(\d+)"] * 32), result.stdout)
    if not meta or not rx:
        raise RuntimeError("GDB 输出中缺少邮箱状态或响应字节")
    return int(meta.group(1)), int(meta.group(2)), int(meta.group(3)), int(meta.group(4)), int(meta.group(5)), [int(value) for value in rx.groups()]


def submit_frame(gdb: Path, port: int, timeout: int, frame: bytes) -> int:
    seq, done, status, _, _, _ = gdb_read_mailbox(gdb, port, timeout, "mailbox_idle")
    if seq != done or status == 1:
        raise RuntimeError(f"邮箱当前繁忙 (seq={seq}, done_seq={done}, status={status})；没有写入新请求")
    assignments = "\n".join(f"set var g_m6_debug_mailbox.tx[{i}] = {byte}" for i, byte in enumerate(frame))
    script = (
        "if g_m6_debug_mailbox.status == 1 || g_m6_debug_mailbox.seq != g_m6_debug_mailbox.done_seq\n"
        '  printf "M6_BUSY\\n"\n'
        "else\n"
        f"  set var g_m6_debug_mailbox.tx_len = {len(frame)}\n"
        f"  {assignments}\n"
        "  set var g_m6_debug_mailbox.seq = g_m6_debug_mailbox.seq + 1\n"
        '  printf "M6_SUBMITTED %u\\n", g_m6_debug_mailbox.seq\n'
        "end\n"
    )
    result = gdb_call(gdb, port, script, timeout, "mailbox_submit")
    if "M6_BUSY" in result.stdout:
        raise RuntimeError("邮箱在提交前变为繁忙；没有提交请求")
    match = re.search(r"M6_SUBMITTED\s+(\d+)", result.stdout)
    if not match:
        raise RuntimeError("GDB 未确认邮箱请求已提交")
    return int(match.group(1))


def wait_for_frame(gdb: Path, port: int, timeout: int, seq: int) -> dict[str, object]:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        time.sleep(0.08)
        current_seq, done, status, rx_len, crc_status, rx = gdb_read_mailbox(gdb, port, min(10, timeout), "mailbox_poll")
        if current_seq != seq:
            raise RuntimeError(f"邮箱序号发生变化 (expected={seq}, actual={current_seq})")
        if done == seq and status != 1:
            return {"seq": seq, "status": status, "crc_status": crc_status, "rx_len": rx_len, "rx": rx[:rx_len]}
    return {"seq": seq, "status": "poll_timeout", "crc_status": 0, "rx_len": 0, "rx": []}


def command_probe(args: argparse.Namespace) -> int:
    check_no_motion_lock()
    tools = discover()
    gdb = require_tool(tools, "gdb")
    with server_context(tools, args.port):
        script = 'printf "TARGET_PROBE_BEGIN\\n"\ninfo registers\nprintf "TARGET_PROBE_END\\n"\n'
        gdb_call(gdb, args.port, script, args.timeout, "probe")
    return 0


def command_status(args: argparse.Namespace) -> int:
    check_no_motion_lock()
    tools = discover()
    gdb = require_tool(tools, "gdb")
    with server_context(tools, args.port):
        seq, done, status, rx_len, crc_status, rx = gdb_read_mailbox(gdb, args.port, args.timeout, "status")
    result = {"seq": seq, "done_seq": done, "status": status, "crc_status": crc_status, "rx_len": rx_len, "rx": rx[:rx_len]}
    print(json.dumps(result, ensure_ascii=False))
    return 0


def command_query(args: argparse.Namespace) -> int:
    """重复发送固件白名单中的只读查询或零速帧。"""
    check_no_motion_lock()
    frames = {
        "id": bytes.fromhex("C8 64 00 00 00 00 00 00 00 DE"),
        "mode": bytes.fromhex("01 75 00 00 00 00 00 00 00 47"),
        "zero-speed": bytes.fromhex("01 64 00 00 00 00 00 00 00 50"),
        "other": bytes.fromhex("01 74 00 00 00 00 00 00 00 04"),
        "version": bytes.fromhex("01 FD 00 00 00 00 00 00 00 FF"),
    }
    if args.kind == "raw":
        try:
            frame = bytes.fromhex(args.hex or "")
        except ValueError as exc:
            raise RuntimeError("请输入十六进制字节") from exc
        if frame not in frames.values():
            raise RuntimeError("仅支持已核实的查询及零给定，运动请使用独立限时入口")
        args.kind = next(k for k,v in frames.items() if v == frame)
    elif args.hex:
        raise RuntimeError("--hex 仅用于 query raw")
    if args.repeat < 1 or args.repeat > 100:
        raise RuntimeError("--repeat 范围为 1 到 100")
    tools = discover()
    gdb = require_tool(tools, "gdb")
    results: list[dict[str, object]] = []
    error = None
    try:
        with server_context(tools, args.port):
            for index in range(args.repeat):
                seq = submit_frame(gdb, args.port, args.timeout, frames[args.kind])
                response = wait_for_frame(gdb, args.port, args.timeout, seq)
                # CRC 由固件计算，主机再核对响应类型，保留异常原帧。
                tx = frames[args.kind]
                response["tx"] = list(tx)
                response["kind"] = args.kind
                rx = response["rx"]
                response["matched"] = (response["status"] == 2 and len(rx) == 10
                                       and response.get("crc_status") == 1 and rx[:2] == [1, tx[1]+1])
                if response["matched"]:
                    if args.kind == "other":
                        response["position_raw"] = int.from_bytes(bytes(rx[6:8]), "big")
                    elif args.kind == "mode":
                        response["mode"] = rx[2]
                    elif args.kind in ("zero-speed", "id"):
                        response["speed_raw"] = int.from_bytes(bytes(rx[2:4]), "big", signed=True)
                        response["fault_raw"] = rx[8]
                response["repeat_index"] = index + 1
                results.append(response)
                print(json.dumps(response, ensure_ascii=False))
                if not response["matched"]:
                    break
    except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
        error = str(exc)
    out = LOG_DIR / f"query_{datetime.now().strftime('%Y%m%d_%H%M%S_%f')}.json"
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps({"created_utc": datetime.now(timezone.utc).isoformat(), "kind": args.kind, "requested_repeat": args.repeat, "error": error, "results": results}, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"结果: {out}")
    if error:
        print(f"查询中断: {error}", file=sys.stderr)
        return 4
    return 0 if all(item["matched"] for item in results) and len(results) == args.repeat else 3


def command_snapshot(args: argparse.Namespace) -> int:
    """读取邮箱与 32 项环形历史，输出结构化 JSON。"""
    check_no_motion_lock()
    tools = discover()
    gdb = require_tool(tools, "gdb")
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    raw_path = LOG_DIR / f"history_{datetime.now().strftime('%Y%m%d_%H%M%S_%f')}.bin"
    raw_gdb_path = raw_path.relative_to(ROOT).as_posix()
    script = (
        f'printf "M6_SIZES %u %u %u\\n", sizeof(g_m6_debug_history), sizeof(g_m6_debug_history.entry[0]), sizeof(g_m6_debug_mailbox)\n'
        "if g_m6_debug_mailbox.status == 1 || g_m6_debug_mailbox.seq != g_m6_debug_mailbox.done_seq\n"
        '  printf "M6_BUSY\\n"\n'
        "else\n"
        f'  dump binary memory {raw_gdb_path} &g_m6_debug_history ((char *)&g_m6_debug_history + sizeof(g_m6_debug_history))\n'
        '  printf "M6_SNAPSHOT_OK\\n"\n'
        "end\n"
    )
    with server_context(tools, args.port):
        seq, done, status, _, _, _ = gdb_read_mailbox(gdb, args.port, args.timeout, "snapshot_guard")
        if status == 1 or seq != done:
            raise RuntimeError(f"邮箱繁忙，跳过快照 (seq={seq}, done_seq={done}, status={status})")
        result = gdb_call(gdb, args.port, script, args.timeout, "history_dump")
    if "M6_BUSY" in result.stdout or "M6_SNAPSHOT_OK" not in result.stdout or not raw_path.is_file():
        raw_path.unlink(missing_ok=True)
        raise RuntimeError("GDB 历史快照失败或邮箱已繁忙")
    data = raw_path.read_bytes()
    raw_path.unlink(missing_ok=True)
    sizes = re.search(r"M6_SIZES\s+(\d+)\s+(\d+)\s+(\d+)", result.stdout)
    if not sizes:
        raise RuntimeError("GDB 未返回 ABI 结构大小")
    history_size, entry_size, mailbox_size = map(int, sizes.groups())
    if len(data) != history_size or history_size < 44 or (history_size - 44) % 32:
        raise RuntimeError(f"历史快照长度不符合当前固件 ABI: {len(data)}")
    if entry_size != (history_size - 44) // 32 or entry_size < 82:
        raise RuntimeError(f"历史项大小与当前 ABI 不符: {entry_size}")
    counters = struct.unpack_from("<11I", data, 0)
    entries = []
    for index in range(32):
        offset = 44 + index * entry_size
        words = struct.unpack_from("<9I", data, offset)
        crc_calculated, crc_received = data[offset + 36:offset + 38]
        tx_len = data[offset + 38]
        tx = list(data[offset + 39:offset + 49])[:tx_len]
        rx_len = data[offset + 49]
        rx = list(data[offset + 50:offset + 82])[:rx_len]
        if words[0] or tx_len or rx_len:
            entries.append({"slot": index, "seq": words[0], "start_ms": words[1], "end_ms": words[2], "uart_sr": words[3], "first_rx_sr": words[4], "uart_error_flags": words[5], "hal_status": words[6], "status": words[7], "crc_status": words[8], "crc_calculated": crc_calculated, "crc_received": crc_received, "tx": tx, "rx": rx})
    snapshot = {"created_utc": datetime.now(timezone.utc).isoformat(), "abi_sizes": {"mailbox": mailbox_size, "history_entry": entry_size, "history": history_size}, "mailbox": {"seq": seq, "done_seq": done, "status": status}, "history_counters": dict(zip(("write_index", "count", "tx_count", "rx_count", "timeout_count", "short_frame_count", "crc_unchecked_count", "crc_valid_count", "crc_error_count", "uart_error_count", "stale_rx_discard_count"), counters)), "entries": entries}
    out = LOG_DIR / f"snapshot_{datetime.now().strftime('%Y%m%d_%H%M%S_%f')}.json"
    out.write_text(json.dumps(snapshot, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"快照: {out}，记录 {len(entries)} 项")
    return 0


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
        sys.stderr.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description="BLDC M6 构建、显式烧录及安全 GDB 自动化")
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("discover", help="只检查已安装工具、CMake 缓存与 GDB Python")
    sub.add_parser("build", help="使用已安装工具构建 Debug ELF/HEX/BIN")
    doctor = sub.add_parser("doctor", help="独立检查探头和可选的 SWD 读操作")
    doctor.add_argument("--target", action="store_true")
    doctor.add_argument("--repeat", type=int, choices=range(1, 21), default=1)
    flash = sub.add_parser("flash", help="显式执行 SWD 烧录并复位")
    flash.add_argument("--elf")
    flash.add_argument("--timeout", type=int, default=90)
    probe = sub.add_parser("probe", help="连接调试服务器并读取寄存器后恢复运行")
    probe.add_argument("--port", type=int, default=61234)
    probe.add_argument("--timeout", type=int, default=15)
    status = sub.add_parser("status", help="读取邮箱状态并生成 JSON 输出")
    status.add_argument("--port", type=int, default=61234)
    status.add_argument("--timeout", type=int, default=15)
    query = sub.add_parser("query", help="发送经过固件白名单验证的诊断查询帧")
    query.add_argument("kind", choices=("id", "mode", "zero-speed", "other", "version", "raw"))
    query.add_argument("--hex", help="已核实的 10 字节帧")
    query.add_argument("--repeat", type=int, default=1)
    query.add_argument("--port", type=int, default=61234)
    query.add_argument("--timeout", type=int, default=15)
    snapshot = sub.add_parser("snapshot", help="读取邮箱及通信历史并生成 JSON")
    snapshot.add_argument("--port", type=int, default=61234)
    snapshot.add_argument("--timeout", type=int, default=15)
    args = parser.parse_args()
    handlers = {"doctor": command_doctor, "discover": command_discover, "build": command_build, "flash": command_flash, "probe": command_probe, "status": command_status, "query": command_query, "snapshot": command_snapshot}
    try:
        return handlers[args.command](args)
    except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
        print(f"错误: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
