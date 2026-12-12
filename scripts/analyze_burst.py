"""离线核对最近一次限时运动记录，不连接调试器。"""
import json
import sys
from pathlib import Path
from m6_motion import crc8_maxim


def analyze(snapshot):
    """以最后一次模式预检为起点，核对连续序号、速度、CRC 和停止应答。"""
    data = json.loads(Path(snapshot).read_text(encoding="utf8"))
    latest = data["mailbox"]["done_seq"]
    rows = sorted(data["entries"], key=lambda row: row["seq"])
    # 仅从同一段连续历史中定位运动，避免把两次动作合并。
    def raw(row):
        """解析大端有符号原始给定。"""
        return int.from_bytes(bytes(row["tx"][2:4]), "big", signed=True)

    indices = [i for i, row in enumerate(rows) if row["tx"][:2] == [1, 100] and raw(row)]
    if not indices:
        raise ValueError("快照中没有非零速度帧")
    first = last = indices[-1]
    while first and first - 1 in indices:
        first -= 1
    active = rows[first:last+1]
    stops = rows[last+1:last+4]
    segment = active + stops
    for row in segment:
        tx, rx = row["tx"], row["rx"]
        row["valid"] = (row["status"] == 2 and not row["uart_error_flags"]
                        and len(tx) == len(rx) == 10 and rx[:2] == [1, 101]
                        and rx[8] == 0 and tx[9] == crc8_maxim(tx[:9])
                        and rx[9] == crc8_maxim(rx[:9]))
    complete = (first >= 2 and rows[first-2]["tx"][:2] == [1, 117]
                and rows[first-1]["tx"] == list(bytes.fromhex("01640000000000000050"))
                and len(stops) == 3 and all(r["tx"] == rows[first-1]["tx"] for r in stops)
                and all(r["seq"] == segment[0]["seq"]+i for i,r in enumerate(segment))
                and latest >= segment[-1]["seq"])
    return {"snapshot": str(snapshot), "complete": complete, "active_frames": len(active),
            "valid_stop_replies": sum(r["valid"] for r in stops),
            "raw": sorted(set(map(raw, active))),
            "ms_to_first_zero": stops[0]["start_ms"]-active[0]["start_ms"] if stops else None,
            "feedback_2_3": [int.from_bytes(bytes(r["rx"][2:4]), "big", signed=True)
                             if r["valid"] else None for r in segment],
            "invalid_seq": [r["seq"] for r in segment if not r["valid"]]}


if __name__ == "__main__":
    print(json.dumps(analyze(sys.argv[1]), ensure_ascii=False, indent=2))
