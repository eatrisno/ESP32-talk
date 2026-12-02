#!/usr/bin/env python3
"""
benchmark.py - Parse streamed PKT_CSV / PKT_JSON / TELEM logs from ESP32-S3 nodes
and report reproducible RF & system metrics:
  - Packet Delivery Ratio (PDR %) from sequence tracking & TX status
  - Latency mean / p50 / p95 / p99 (us)
  - Estimated RF airtime (ms) and channel duty cycle (%)
  - Bulk packet reduction (%) vs single-frame ESP-NOW v1.0 (<=250 B)
  - MCU temperature mean / peak / delta (C)

Usage:
    python3 monitoring/benchmark.py run_v3.log
    python3 monitoring/benchmark.py --baseline run_v1_250b.log --candidate run_v3_auto.log
    python3 monitoring/benchmark.py --self-test
"""

from __future__ import annotations

import argparse
import json
import math
import sys
from dataclasses import dataclass, field
from pathlib import Path

RATE_KBPS = {
    0: 250,   # RATE_LR_250K
    1: 500,   # RATE_LR_500K
    2: 1000,  # RATE_1M_L
}

MSG_VOICEMAIL = 10
V1_MAX_FRAME = 250
VM_SINGLE_FRAME_DATA = 160  # 1 x 40ms IMA ADPCM frame


@dataclass
class PacketRecord:
    ts_us: int
    direction: str  # "tx", "rx", "relay"
    msg_type: int
    src: str
    dst: str
    seq: int
    hops: int
    rssi: int
    status: int
    rate_mode: int
    frame_len: int
    lat_us: int


@dataclass
class RunMetrics:
    label: str
    total_packets: int = 0
    tx_packets: int = 0
    tx_ok: int = 0
    rx_packets: int = 0
    relay_packets: int = 0
    v2_bulk_packets: int = 0
    equiv_v1_packets: int = 0
    pdr_seq_pct: float = 100.0
    tx_delivery_pct: float = 100.0
    rx_lat_mean_us: float = 0.0
    rx_lat_p50_us: float = 0.0
    rx_lat_p95_us: float = 0.0
    rx_lat_p99_us: float = 0.0
    tx_pace_p95_us: float = 0.0
    airtime_ms: float = 0.0
    duration_s: float = 0.0
    airtime_duty_pct: float = 0.0
    bulk_pkt_saved_pct: float = 0.0
    rssi_mean_dbm: float = 0.0
    temp_min_c: float = 0.0
    temp_max_c: float = 0.0
    temp_delta_c: float = 0.0


def airtime_us_for_frame(ota_frame_bytes: int, rate_mode: int) -> float:
    """Matches lib/wt_core/src/airtime.hpp: 192 us preamble + (frame + 43 B 802.11 overhead) * 8000 / kbps."""
    kbps = RATE_KBPS.get(rate_mode, 250)
    air_bytes = max(20, ota_frame_bytes) + 43
    return 192.0 + (air_bytes * 8000.0) / float(kbps)


def percentile(sorted_vals: list[float], pct: float) -> float:
    if not sorted_vals:
        return 0.0
    if len(sorted_vals) == 1:
        return float(sorted_vals[0])
    idx = (pct / 100.0) * (len(sorted_vals) - 1)
    lo = int(math.floor(idx))
    hi = int(math.ceil(idx))
    if lo == hi:
        return float(sorted_vals[lo])
    frac = idx - lo
    return float(sorted_vals[lo] * (1.0 - frac) + sorted_vals[hi] * frac)


def parse_lines(lines: list[str]) -> tuple[list[PacketRecord], list[dict]]:
    pkts: list[PacketRecord] = []
    telems: list[dict] = []

    for raw in lines:
        line = raw.strip()
        if not line:
            continue
        if line.startswith("TELEM "):
            try:
                telems.append(json.loads(line[6:]))
            except json.JSONDecodeError:
                pass
            continue
        if line.startswith("PKT_JSON "):
            try:
                d = json.loads(line[9:])
                pkts.append(
                    PacketRecord(
                        ts_us=int(d.get("ts_us", 0)),
                        direction=str(d.get("dir", "rx")),
                        msg_type=int(d.get("type", 0)),
                        src=str(d.get("src", "0")),
                        dst=str(d.get("dst", "ffffffff")),
                        seq=int(d.get("seq", 0)),
                        hops=int(d.get("hops", 0)),
                        rssi=int(d.get("rssi", 0)),
                        status=int(d.get("status", 0)),
                        rate_mode=int(d.get("rate", 0)),
                        frame_len=int(d.get("len", 0)),
                        lat_us=int(d.get("lat_us", 0)),
                    )
                )
            except (json.JSONDecodeError, ValueError):
                pass
            continue
        if line.startswith("PKT_CSV,") and not line.startswith("PKT_CSV,timestamp_us"):
            parts = line.split(",")
            if len(parts) >= 13:
                try:
                    pkts.append(
                        PacketRecord(
                            ts_us=int(parts[1]),
                            direction=parts[2].strip(),
                            msg_type=int(parts[3]),
                            src=parts[4].strip(),
                            dst=parts[5].strip(),
                            seq=int(parts[6]),
                            hops=int(parts[7]),
                            rssi=int(parts[8]),
                            status=int(parts[9]),
                            rate_mode=int(parts[10]),
                            frame_len=int(parts[11]),
                            lat_us=int(parts[12]),
                        )
                    )
                except ValueError:
                    pass
    return pkts, telems


def compute_metrics(label: str, pkts: list[PacketRecord], telems: list[dict]) -> RunMetrics:
    m = RunMetrics(label=label, total_packets=len(pkts))
    if pkts:
        ts_sorted = sorted(p.ts_us for p in pkts if p.ts_us > 0)
        if len(ts_sorted) >= 2:
            m.duration_s = max(0.001, (ts_sorted[-1] - ts_sorted[0]) / 1_000_000.0)

    rx_lats: list[float] = []
    tx_lats: list[float] = []
    rssis: list[int] = []
    seqs_by_src: dict[str, set[int]] = {}
    total_airtime_us = 0.0

    bulk_actual = 0
    bulk_v1_equiv = 0

    for p in pkts:
        total_airtime_us += airtime_us_for_frame(p.frame_len, p.rate_mode)
        if p.frame_len > V1_MAX_FRAME:
            m.v2_bulk_packets += 1

        if p.msg_type == MSG_VOICEMAIL:
            bulk_actual += 1
            if p.frame_len > V1_MAX_FRAME:
                # Plaintext = frame_len - 20 (16B hdr + 4B tag); 22B VoicemailBatchHeader + N * 164B items
                plain_len = max(0, p.frame_len - 20)
                est_frames = max(1, (plain_len - 22) // 164)
                bulk_v1_equiv += est_frames
            else:
                bulk_v1_equiv += 1

        if p.direction == "tx":
            m.tx_packets += 1
            if p.status == 0:
                m.tx_ok += 1
            tx_lats.append(float(p.lat_us))
        elif p.direction == "rx":
            m.rx_packets += 1
            rx_lats.append(float(p.lat_us))
            if p.rssi != 0:
                rssis.append(p.rssi)
            seqs_by_src.setdefault(p.src, set()).add(p.seq)
        elif p.direction == "relay":
            m.relay_packets += 1
            tx_lats.append(float(p.lat_us))

    if m.tx_packets > 0:
        m.tx_delivery_pct = 100.0 * m.tx_ok / m.tx_packets

    # Sequence-gap PDR across RX flows
    expected_total = 0
    received_total = 0
    for seq_set in seqs_by_src.values():
        if len(seq_set) >= 2:
            span = max(seq_set) - min(seq_set) + 1
            expected_total += span
            received_total += len(seq_set)
        elif len(seq_set) == 1:
            expected_total += 1
            received_total += 1
    if expected_total > 0:
        m.pdr_seq_pct = 100.0 * received_total / expected_total
    elif m.tx_packets > 0:
        m.pdr_seq_pct = m.tx_delivery_pct

    rx_lats.sort()
    tx_lats.sort()
    if rx_lats:
        m.rx_lat_mean_us = sum(rx_lats) / len(rx_lats)
        m.rx_lat_p50_us = percentile(rx_lats, 50.0)
        m.rx_lat_p95_us = percentile(rx_lats, 95.0)
        m.rx_lat_p99_us = percentile(rx_lats, 99.0)
    if tx_lats:
        m.tx_pace_p95_us = percentile(tx_lats, 95.0)
    if rssis:
        m.rssi_mean_dbm = sum(rssis) / len(rssis)

    m.airtime_ms = total_airtime_us / 1000.0
    if m.duration_s > 0:
        m.airtime_duty_pct = 100.0 * (total_airtime_us / 1_000_000.0) / m.duration_s

    m.equiv_v1_packets = (m.total_packets - bulk_actual) + bulk_v1_equiv
    if bulk_v1_equiv > 0:
        m.bulk_pkt_saved_pct = 100.0 * (bulk_v1_equiv - bulk_actual) / bulk_v1_equiv

    temps = [float(t["temp_c"]) for t in telems if "temp_c" in t and float(t["temp_c"]) > 0.0]
    if temps:
        m.temp_min_c = min(temps)
        m.temp_max_c = max(temps)
        m.temp_delta_c = m.temp_max_c - m.temp_min_c

    return m


def format_report(metrics_list: list[RunMetrics]) -> str:
    out = []
    out.append("=== ESP-NOW v2.0 & Adaptive Mesh Benchmark Summary ===")
    hdr = (
        f"{'Run':<18} {'Pkts':>6} {'v2Bulk':>6} {'PDR%':>6} "
        f"{'RX p95(us)':>10} {'RX p99(us)':>10} {'Airtime(ms)':>11} "
        f"{'Duty%':>6} {'BulkSaved%':>10} {'dTemp(C)':>8}"
    )
    out.append(hdr)
    out.append("-" * len(hdr))
    for m in metrics_list:
        out.append(
            f"{m.label:<18} {m.total_packets:>6d} {m.v2_bulk_packets:>6d} {m.pdr_seq_pct:>5.1f}% "
            f"{m.rx_lat_p95_us:>10.0f} {m.rx_lat_p99_us:>10.0f} {m.airtime_ms:>11.1f} "
            f"{m.airtime_duty_pct:>5.1f}% {m.bulk_pkt_saved_pct:>9.1f}% {m.temp_delta_c:>+7.1f}C"
        )
    if len(metrics_list) == 2:
        b, c = metrics_list[0], metrics_list[1]
        pkt_red = 100.0 * (b.total_packets - c.total_packets) / max(1, b.total_packets)
        air_red = 100.0 * (b.airtime_ms - c.airtime_ms) / max(0.001, b.airtime_ms)
        out.append("-" * len(hdr))
        out.append(
            f"Comparison ({c.label} vs {b.label}): "
            f"total packets {pkt_red:+.1f}% saved, RF airtime {air_red:+.1f}% saved, "
            f"PDR {c.pdr_seq_pct - b.pdr_seq_pct:+.1f} pp"
        )
    return "\n".join(out)


def run_self_test() -> int:
    # Synthesize 80-frame (3.2s) voicemail + 50 live PTT frames:
    # Baseline: LR_250K fixed 250B -> 80 single-frame VM packets (204 B) + 50 voice packets (186 B)
    base_lines = ["PKT_CSV,timestamp_us,dir,msg_type,src_id,dst_id,seq_id,hop_count,rssi,send_status,rate_mode,payload_len,lat_us"]
    ts = 1_000_000
    seq = 1
    for _ in range(50):
        base_lines.append(f"PKT_CSV,{ts},rx,4,a1b2c3d4,11223344,{seq},0,-58,0,0,186,210")
        ts += 40_000
        seq += 1
    for _ in range(80):
        base_lines.append(f"PKT_CSV,{ts},rx,10,a1b2c3d4,11223344,{seq},0,-58,0,0,204,220")
        ts += 15_000
        seq += 1
    base_lines.append('TELEM {"node":"rx","temp_c":41.2}')
    base_lines.append('TELEM {"node":"rx","temp_c":42.0}')

    # Candidate (Plan V3): adaptive 1M_L + v2 8-frame VM batching -> 10 VM packets (1354 B) + 50 voice packets (186 B)
    cand_lines = []
    ts = 1_000_000
    seq = 1
    for _ in range(50):
        cand_lines.append(f"PKT_CSV,{ts},rx,4,a1b2c3d4,11223344,{seq},0,-52,0,2,186,185")
        ts += 40_000
        seq += 1
    for _ in range(10):
        cand_lines.append(
            'PKT_JSON '
            + json.dumps(
                {
                    "ts_us": ts,
                    "dir": "rx",
                    "type": 10,
                    "src": "a1b2c3d4",
                    "dst": "11223344",
                    "seq": seq,
                    "hops": 0,
                    "rssi": -52,
                    "status": 0,
                    "rate": 2,
                    "len": 1354,
                    "lat_us": 310,
                }
            )
        )
        ts += 25_000
        seq += 1
    cand_lines.append('TELEM {"node":"rx","temp_c":41.0}')
    cand_lines.append('TELEM {"node":"rx","temp_c":41.3}')

    b = compute_metrics("v1-fixed-250B", *parse_lines(base_lines))
    c = compute_metrics("v3-adaptive-v2", *parse_lines(cand_lines))
    print(format_report([b, c]))

    assert b.total_packets == 130
    assert c.total_packets == 60
    assert c.v2_bulk_packets == 10
    assert abs(c.bulk_pkt_saved_pct - 87.5) < 0.1, f"expected 87.5% bulk pkt reduction, got {c.bulk_pkt_saved_pct}"
    assert c.airtime_ms < b.airtime_ms * 0.35
    assert abs(c.pdr_seq_pct - 100.0) < 0.01
    print("[self-test] PASS")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Analyze ESP-NOW v2.0 PKT_CSV / PKT_JSON / TELEM logs")
    ap.add_argument("logs", nargs="*", help="One or more captured console log files")
    ap.add_argument("--baseline", help="Baseline log file (e.g. fixed lr250 / plock 250)")
    ap.add_argument("--candidate", help="Candidate log file (e.g. rate auto + plock auto)")
    ap.add_argument("--json", action="store_true", help="Emit machine-readable JSON summary")
    ap.add_argument("--self-test", action="store_true", help="Run built-in verification self-test")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    targets: list[tuple[str, Path]] = []
    if args.baseline:
        targets.append(("baseline", Path(args.baseline)))
    if args.candidate:
        targets.append(("candidate", Path(args.candidate)))
    for p in args.logs:
        path = Path(p)
        targets.append((path.stem, path))

    if not targets:
        ap.print_help()
        return 1

    results: list[RunMetrics] = []
    for label, path in targets:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        pkts, telems = parse_lines(lines)
        results.append(compute_metrics(label, pkts, telems))

    if args.json:
        print(json.dumps([r.__dict__ for r in results], indent=2))
    else:
        print(format_report(results))
    return 0


if __name__ == "__main__":
    sys.exit(main())
