#!/usr/bin/env python3
"""BLDC M6 单次安全动作与受限运动入口。"""
from __future__ import annotations

import argparse
import json
import re
import sys
import time
from datetime import datetime, timezone

import m6_debug as debug

ACTIONS = {"enable": 1, "speed-mode": 2, "burst": 3, "disable": 4}
ARM_KEY = 0x4D36534C
SAFETY_CONFIRM = 0x43555450
POLL_INTERVAL = 0.3
ACTION_TIMEOUT = 2.0
BURST_NO_GDB_WAIT = 3.0


def crc8_maxim(data: list[int]) -> int:
    """计算 M6 响应帧的 CRC-8/MAXIM。"""
    crc = 0
    for value in data:
        crc ^= value
        for _ in range(8):
            crc = (crc >> 1) ^ 0x8C if crc & 1 else crc >> 1
    return crc


def check_preflight(gdb, port: int, timeout: int) -> dict[str, object]:
    """用已批准的只读模式和零速查询确认驱动器处于速度模式且无故障。"""
    mode_request = bytes.fromhex("01 75 00 00 00 00 00 00 00 47")
    zero_request = bytes.fromhex("01 64 00 00 00 00 00 00 00 50")
    started = time.monotonic()
    mode_seq = debug.submit_frame(gdb, port, timeout, mode_request)
    mode = debug.wait_for_frame(gdb, port, timeout, mode_seq)
    mode_raw = mode["rx"]
    if mode["status"] != 2 or mode["crc_status"] != 1 or mode["rx_len"] != 10 or len(mode_raw) != 10:
        raise RuntimeError("模式预检响应失败或不是完整且 CRC 正确的 10 字节响应")
    if crc8_maxim(mode_raw[:9]) != mode_raw[9] or mode_raw[0] != 1 or mode_raw[1] != 0x76 or mode_raw[2] != 2 or mode_raw[8] != 0:
        raise RuntimeError("模式预检未确认地址 1、速度模式 2、故障 0 和有效 CRC")
    zero_seq = debug.submit_frame(gdb, port, timeout, zero_request)
    zero = debug.wait_for_frame(gdb, port, timeout, zero_seq)
    zero_raw = zero["rx"]
    if time.monotonic() - started > 10.0:
        raise RuntimeError("模式和零速预检超出固件允许的 10 秒有效期")
    if zero["status"] != 2 or zero["crc_status"] != 1 or zero["rx_len"] != 10 or len(zero_raw) != 10:
        raise RuntimeError("零速预检响应失败或不是完整且 CRC 正确的 10 字节响应")
    if crc8_maxim(zero_raw[:9]) != zero_raw[9] or zero_raw[0] != 1 or zero_raw[1] != 0x65 or zero_raw[8] != 0:
        raise RuntimeError("零速预检未确认地址 1、零速应答和故障 0")
    return {"mode_response": mode_raw, "zero_speed_response": zero_raw, "elapsed_seconds": round(time.monotonic() - started, 3)}


def read_motion(gdb, port: int, timeout: int) -> dict[str, object]:
    """读取动作邮箱和急停重试结果。"""
    words = ", ".join([
        "g_m6_motion.seq", "g_m6_motion.done_seq", "g_m6_motion.action", "g_m6_motion.value_raw",
        "g_m6_motion.duration_ms", "g_m6_motion.period_ms", "g_m6_motion.state", "g_m6_motion.result",
        "g_m6_motion.stage", "g_m6_motion.tx_count", "g_m6_motion.stop_attempts",
        "g_m6_motion.valid_stop_responses", "g_m6_motion.last_status", "g_m6_motion.mode_before",
        "g_m6_motion.mode_after", "g_m6_motion.start_ms", "g_m6_motion.end_ms",
        "g_m6_motion.last_stop_rx_len", "g_m6_motion.last_stop_status", "g_m6_motion.last_stop_crc_status",
    ])
    format_slots = " ".join(["%u"] * 20)
    rx = ", ".join(f"g_m6_motion.last_stop_rx[{i}]" for i in range(10))
    command = (
        f'printf "M6_MOTION {format_slots}\\n", {words}\n'
        f'printf "M6_STOP_RX {" ".join(["%u"] * 10)}\\n", {rx}\n'
    )
    result = debug.gdb_call(gdb, port, command, timeout, "motion_status")
    meta = re.search(r"M6_MOTION\s+" + r"\s+".join([r"(\d+)"] * 20), result.stdout)
    stop_rx = re.search(r"M6_STOP_RX\s+" + r"\s+".join([r"(\d+)"] * 10), result.stdout)
    if not meta or not stop_rx:
        raise RuntimeError("GDB 输出缺少动作邮箱字段")
    values = [int(value) for value in meta.groups()]
    if values[3] >= 2**31:
        values[3] -= 2**32
    return dict(zip(("seq", "done_seq", "action", "value_raw", "duration_ms", "period_ms", "state", "result", "stage", "tx_count", "stop_attempts", "valid_stop_responses", "last_status", "mode_before", "mode_after", "start_ms", "end_ms", "last_stop_rx_len", "last_stop_status", "last_stop_crc_status"), values)) | {"last_stop_rx": [int(value) for value in stop_rx.groups()]}


def submit(args: argparse.Namespace) -> int:
    """写入一次已定型动作，并在需要时启用持续运动锁。"""
    if debug.MOTION_LOCK.exists():
        raise RuntimeError(f"运动锁已存在：{debug.MOTION_LOCK}；实际观察设备停止后再清锁")
    values: dict[str, tuple[int, int, int, int]] = {
        "enable": (ACTIONS["enable"], 0, 0, 0),
        "speed-mode": (ACTIONS["speed-mode"], 0, 0, 0),
        "disable": (ACTIONS["disable"], 0, 0, 0),
    }
    if args.action == "burst":
        if not args.safety_confirmed:
            raise RuntimeError("限时运动必须显式提供 --safety-confirmed")
        if args.raw not in (-30, -10, 10, 30):
            raise RuntimeError("--raw 仅允许 -30、-10、10、30")
        if not 100 <= args.duration_ms <= 500:
            raise RuntimeError("--duration-ms 范围为 100 到 500")
        if not 10 <= args.period_ms <= 20:
            raise RuntimeError("--period-ms 范围为 10 到 20")
        # 环形日志预留模式、零给定和三次停止，保证每条非零反馈都可回读。
        if args.duration_ms > 27 * args.period_ms:
            raise RuntimeError("当前周期会覆盖运动记录，请缩短时长或增大周期至 20 ms")
        values["burst"] = (ACTIONS["burst"], args.raw, args.duration_ms, args.period_ms)
    action, raw, duration, period = values[args.action]
    debug.LOG_DIR.mkdir(parents=True, exist_ok=True)
    tools = debug.discover()
    gdb = debug.require_tool(tools, "gdb")
    payload: dict[str, object] = {
        "created_utc": datetime.now(timezone.utc).isoformat(),
        "action": args.action,
        "action_id": action,
        "value_raw": raw,
        "duration_ms": duration,
        "period_ms": period,
        "safety_confirmed": bool(getattr(args, "safety_confirmed", False)),
        "submission_state": "preflight",
    }
    script = (
        "if m6_protocol_selftest != 1 || g_m6_debug_mailbox.seq != g_m6_debug_mailbox.done_seq || g_m6_motion.state == 1 || g_m6_motion.state == 4 || g_m6_motion.seq != g_m6_motion.done_seq\n"
        '  printf "M6_MOTION_BUSY\\n"\n'
        "else\n"
        f"  set var g_m6_motion.action = {action}\n"
        f"  set var g_m6_motion.value_raw = {raw}\n"
        f"  set var g_m6_motion.duration_ms = {duration}\n"
        f"  set var g_m6_motion.period_ms = {period}\n"
        f"  set var g_m6_motion.arm_key = {ARM_KEY if action == 3 else 0}\n"
        f"  set var g_m6_motion.safety_confirm = {SAFETY_CONFIRM if action == 3 else 0}\n"
        "  set var g_m6_motion.seq = g_m6_motion.seq + 1\n"
        '  printf "M6_MOTION_SUBMITTED %u\\n", g_m6_motion.seq\n'
        "end\n"
    )
    burst = args.action == "burst"
    # 限时运行需先验证模式和零速响应，结果必须在固件时限内新鲜。
    try:
        with debug.server_context(tools, args.port):
            if burst:
                payload["preflight"] = check_preflight(gdb, args.port, args.timeout)
            if burst:
                # 该持久锁在任何运动邮箱写入前落盘，之后所有主机端访问都会被拒绝。
                payload["submission_state"] = "submitting"
                debug.MOTION_LOCK.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
            result = debug.gdb_call(gdb, args.port, script, args.timeout, "motion_submit")
            if "M6_MOTION_BUSY" in result.stdout or "M6_MOTION_SUBMITTED" not in result.stdout:
                raise RuntimeError("固件未确认动作提交")
            payload["submission_state"] = "submitted"
            if burst:
                debug.MOTION_LOCK.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
                # 固件负责 burst 期间全部时序和停止重试；此等待期间不执行 GDB。
                time.sleep(BURST_NO_GDB_WAIT)
                payload["submission_state"] = "awaiting_physical_stop_observation"
                payload["waited_seconds_without_gdb"] = BURST_NO_GDB_WAIT
                debug.MOTION_LOCK.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
                print("限时动作已提交，之后已等待至少 3 秒且未访问目标。请现场确认电机与驱动器均已停止，再执行：")
                print("python scripts/m6_motion.py ack-stopped --confirmed-stopped")
                print(f"运动锁：{debug.MOTION_LOCK}")
                return 0
            # 使能、模式切换和失能均为零速动作；完成后读取一次邮箱结果。
            deadline = time.monotonic() + ACTION_TIMEOUT
            while True:
                time.sleep(POLL_INTERVAL)
                motion = read_motion(gdb, args.port, args.timeout)
                if motion["done_seq"] == motion["seq"] and motion["state"] not in (1, 4):
                    payload["motion_result"] = motion
                    payload["submission_state"] = "completed"
                    out = debug.LOG_DIR / f"motion_{datetime.now().strftime('%Y%m%d_%H%M%S_%f')}.json"
                    out.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
                    if motion["state"] == 2 and motion["result"] == 1:
                        print(f"动作已完成：{out}")
                        return 0
                    print(f"动作未获固件成功确认；原始结果已保存：{out}", file=sys.stderr)
                    return 3
                if time.monotonic() >= deadline:
                    payload["motion_result"] = motion
                    payload["submission_state"] = "completion_unconfirmed"
                    debug.MOTION_LOCK.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
                    raise RuntimeError("2 秒内未确认零速动作完成；锁已保留，请现场检查后使用 ack-stopped")
    except Exception as exc:
        if debug.MOTION_LOCK.exists():
            payload["submission_state"] = "error_requires_physical_review"
            payload["error"] = str(exc)
            debug.MOTION_LOCK.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
        raise
    return 0


def ack_stopped(args: argparse.Namespace) -> int:
    """按用户明确观察清除运动锁；此命令不连接目标。"""
    if not args.confirmed_stopped:
        raise RuntimeError("仅在现场实际观察电机与驱动器均已停止后，添加 --confirmed-stopped")
    if not debug.MOTION_LOCK.is_file():
        raise RuntimeError("当前没有运动锁")
    record = json.loads(debug.MOTION_LOCK.read_text(encoding="utf-8"))
    record['observed_stopped_utc'] = datetime.now(timezone.utc).isoformat()
    archive = debug.LOG_DIR / f"burst_{datetime.now().strftime('%Y%m%d_%H%M%S_%f')}.json"
    archive.write_text(json.dumps(record, ensure_ascii=False, indent=2), encoding='utf-8')
    debug.MOTION_LOCK.unlink()
    print(f"已按现场停止确认清除运动锁（动作：{record.get('action', 'unknown')}）。")
    print("需要检查状态时可运行：python scripts/m6_debug.py status")
    return 0


def prepare() -> int:
    """单电机上电后，逐项核验地址、状态、使能及速度模式，全程只给零值。"""
    import subprocess
    def invoke(module, *args):
        """任一步失败即退出，保留该步骤日志。"""
        cmd = [sys.executable, str(debug.ROOT / "scripts" / module), *args]
        r = subprocess.run(cmd, capture_output=True, encoding="utf8", errors="replace", timeout=35)
        if r.returncode:
            raise RuntimeError(r.stdout[-600:] + r.stderr[-400:])
        return r.stdout

    def query(name):
        """从独立查询的输出提取本次完整应答。"""
        output = invoke("m6_debug.py", "query", name)
        row = json.loads(next(line for line in output.splitlines() if line.startswith('{"seq"')))
        print(name, bytes(row["rx"]).hex(" "))
        if not row["matched"] or row["rx"][8]:
            raise RuntimeError("地址、校验或状态异常，终止准备")
        return row["rx"]

    debug.check_no_motion_lock()
    status = query("id")
    if abs(int.from_bytes(bytes(status[2:4]), "big", signed=True)) > 2:
        raise RuntimeError("速度反馈偏离零，停止准备")
    query("other")
    if query("mode")[2] not in (0, 1, 2):
        raise RuntimeError("未知模式，停止准备")
    for action, expected in (("enable", 1), ("speed-mode", 2)):
        invoke("m6_motion.py", "action", action)
        if action == "enable":
            time.sleep(0.5)
        if query("mode")[2] != expected:
            raise RuntimeError("模式回读不符，停止准备")
    query("zero-speed")
    print("已就绪，速度模式 02，给定为零")
    return 0


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
        sys.stderr.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description="BLDC M6 单次零速动作与受限运动")
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("prepare", help="静止状态下完成单电机使能与速度模式核验")
    action = sub.add_parser("action", help="使能、速度模式切换或失能")
    action.add_argument("action", choices=("enable", "speed-mode", "disable"))
    action.add_argument("--port", type=int, default=61234)
    action.add_argument("--timeout", type=int, default=15)
    burst = sub.add_parser("burst", help="有界速度动作；需确认机械固定、悬空及可现场断电")
    burst.add_argument("--raw", type=int, required=True)
    burst.add_argument("--duration-ms", type=int, required=True)
    burst.add_argument("--period-ms", type=int, required=True)
    burst.add_argument("--safety-confirmed", action="store_true", help="确认驱动器固定、电机轮悬空且现场备有断电手段")
    burst.add_argument("--port", type=int, default=61234)
    burst.add_argument("--timeout", type=int, default=15)
    sub.add_parser("result", help="现场确认静止后导出最近动作结果")
    ack = sub.add_parser("ack-stopped", help="现场观察确认停止后清除保护锁（不连接目标）")
    ack.add_argument("--confirmed-stopped", action="store_true", help="确认电机与驱动器均已实际停止")
    args = parser.parse_args()
    try:
        if args.command == "prepare":
            return prepare()
        if args.command == "result":
            debug.check_no_motion_lock()
            tools = debug.discover()
            with debug.server_context(tools, 61234):
                data = read_motion(debug.require_tool(tools, "gdb"), 61234, 15)
            out = debug.LOG_DIR / f"result_{datetime.now().strftime('%Y%m%d_%H%M%S_%f')}.json"
            out.write_text(json.dumps(data, indent=2), encoding="utf-8")
            print(data)
            return 0 if data["state"] == 2 and data["result"] == 1 else 3
        if args.command == "ack-stopped":
            return ack_stopped(args)
        args.action = "burst" if args.command == "burst" else args.action
        return submit(args)
    except (RuntimeError, OSError, ValueError) as exc:
        print(f"错误：{exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
