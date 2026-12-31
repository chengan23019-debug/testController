"""
Multi-station TCP Server & Data Manager for GD32F470 Dynamometer.

Handles:
- TCP socket accept & per-station RX threads (TCP_NODELAY enabled)
- 500ms downlink heartbeat loop
- Ring-buffer telemetry history (60s @ 50Hz) & throttled UI batch extraction
- CSV data recording per station
- Thread-safe command dispatch
"""

from __future__ import annotations

import csv
import io
import socket
import threading
import time
import zlib
from collections import deque
from dataclasses import dataclass, field
from typing import Any, Callable

from protocol import (
    AckInfo,
    CMD_ACK,
    CMD_DATA_REPORT,
    CMD_HEARTBEAT,
    CMD_OTA_BEGIN,
    CMD_OTA_DATA,
    CMD_OTA_END,
    CMD_REGISTER,
    CMD_SET_CONTROL,
    CMD_SET_IO,
    CMD_SET_PID,
    CMD_SET_SAFETY,
    CMD_SYS_CTRL,
    CMD_CAL_TORQUE,
    CMD_SET_DAC,
    FrameStreamParser,
    TelemetryPoint,
    pack_cal_torque,
    pack_set_dac,
    pack_frame,
    pack_ota_begin,
    pack_ota_data,
    pack_set_control,
    pack_set_io,
    pack_set_pid,
    pack_set_safety,
    pack_sys_ctrl,
    parse_ack_payload,
    parse_register_payload,
    parse_telemetry_payload,
)

CSV_COLUMNS = [
    "rx_time",
    "timestamp_ms",
    "work_mode",
    "alarm_flags",
    "elec_type",
    "io_status",
    "torque_nm",
    "speed_rpm",
    "mech_power_w",
    "dac_voltage",
    "elec_voltage",
    "elec_current",
    "elec_power",
    "power_factor",
    "elec_frequency",
    "efficiency",
]


@dataclass
class StationSession:
    key: str
    sock: socket.socket
    addr: tuple[str, int]
    connected: bool = True
    station_id: int | None = None
    uid: str = ""
    fw_version: str = ""
    connected_at: float = field(default_factory=time.time)
    last_rx_time: float = 0.0
    pkt_count: int = 0
    crc_errors: int = 0
    seq: int = 0
    tx_lock: threading.Lock = field(default_factory=threading.Lock)
    data_lock: threading.RLock = field(default_factory=threading.RLock)
    history: deque[TelemetryPoint] = field(default_factory=lambda: deque(maxlen=3000))
    pending_ws: list[TelemetryPoint] = field(default_factory=list)
    rx_timestamps: deque[float] = field(default_factory=lambda: deque(maxlen=256))
    latest: TelemetryPoint | None = None
    recording: bool = False
    recorded_rows: list[list[Any]] = field(default_factory=list)
    ack_cond: threading.Condition = field(default_factory=threading.Condition)
    last_ack: AckInfo | None = None
    ota_running: bool = False

    def next_seq(self) -> int:
        self.seq = (self.seq + 1) & 0xFF
        return self.seq

    def summary(self) -> dict[str, Any]:
        now = time.time()
        if self.connected:
            cutoff = now - 1.0
            with self.data_lock:
                while self.rx_timestamps and self.rx_timestamps[0] < cutoff:
                    self.rx_timestamps.popleft()
                fps = round(float(len(self.rx_timestamps)), 1)
        else:
            fps = 0.0
        return {
            "key": self.key,
            "addr": f"{self.addr[0]}:{self.addr[1]}",
            "connected": self.connected,
            "station_id": self.station_id,
            "uid": self.uid,
            "fw_version": self.fw_version,
            "pkt_count": self.pkt_count,
            "crc_errors": self.crc_errors,
            "fps": fps,
            "recording": self.recording,
            "recorded_count": len(self.recorded_rows),
            "latest": self.latest.to_dict() if self.latest else None,
        }


class DynoTcpManager:
    """Manages TCP connections from one or more GD32F470 dynamometer nodes."""

    def __init__(
        self,
        host: str = "0.0.0.0",
        port: int = 8080,
        on_event: Callable[[dict[str, Any]], None] | None = None,
    ) -> None:
        self.host = host
        self.port = port
        self._on_event = on_event
        self._server_sock: socket.socket | None = None
        self._running = False
        self._hb_enabled = True
        self._sessions_lock = threading.Lock()
        self._sessions: dict[str, StationSession] = {}

    @property
    def hb_enabled(self) -> bool:
        return self._hb_enabled

    @hb_enabled.setter
    def hb_enabled(self, value: bool) -> None:
        self._hb_enabled = value
        self._emit({"type": "heartbeat_state", "enabled": value})

    def start(self) -> None:
        if self._running:
            return
        self._server_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._server_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._server_sock.bind((self.host, self.port))
        self._server_sock.listen(64)
        self._running = True

        threading.Thread(target=self._accept_loop, daemon=True, name="dyno-accept").start()
        threading.Thread(target=self._heartbeat_loop, daemon=True, name="dyno-hb").start()

    def stop(self) -> None:
        self._running = False
        if self._server_sock:
            try:
                self._server_sock.close()
            except OSError:
                pass
            self._server_sock = None
        with self._sessions_lock:
            for session in self._sessions.values():
                session.connected = False
                try:
                    session.sock.close()
                except OSError:
                    pass

    def list_stations(self) -> list[dict[str, Any]]:
        with self._sessions_lock:
            return [s.summary() for s in self._sessions.values()]

    def get_session(self, key: str) -> StationSession | None:
        with self._sessions_lock:
            return self._sessions.get(key)

    def get_history(self, key: str, limit: int = 1000) -> list[dict[str, Any]]:
        session = self.get_session(key)
        if not session:
            return []
        with session.data_lock:
            pts = list(session.history)[-limit:]
            return [p.to_dict() for p in pts]

    def drain_pending_telemetry(self) -> dict[str, dict[str, Any]]:
        """Extract batched telemetry points per station for throttled WebSocket push."""
        batch: dict[str, dict[str, Any]] = {}
        with self._sessions_lock:
            sessions = list(self._sessions.values())
        for session in sessions:
            with session.data_lock:
                if not session.pending_ws:
                    continue
                points = [p.to_dict() for p in session.pending_ws]
                session.pending_ws.clear()
                batch[session.key] = {
                    "summary": session.summary(),
                    "points": points,
                }
        return batch

    def start_recording(self, key: str) -> bool:
        session = self.get_session(key)
        if not session:
            return False
        with session.data_lock:
            session.recorded_rows.clear()
            session.recording = True
        self._emit({"type": "record_state", "station_key": key, "recording": True})
        return True

    def stop_recording(self, key: str) -> int:
        session = self.get_session(key)
        if not session:
            return 0
        with session.data_lock:
            session.recording = False
            count = len(session.recorded_rows)
        self._emit({"type": "record_state", "station_key": key, "recording": False, "count": count})
        return count

    def export_csv(self, key: str) -> str | None:
        session = self.get_session(key)
        if not session:
            return None
        with session.data_lock:
            rows = list(session.recorded_rows)
        buf = io.StringIO()
        writer = csv.writer(buf)
        writer.writerow(CSV_COLUMNS)
        writer.writerows(rows)
        return buf.getvalue()

    def send_command(self, key: str, cmd_id: int, payload: bytes) -> tuple[bool, str, int]:
        session = self.get_session(key)
        if not session or not session.connected:
            return False, "节点未连接", 0
        with session.tx_lock:
            seq = session.next_seq()
            frame = pack_frame(cmd_id, seq, payload)
            try:
                session.sock.sendall(frame)
                return True, f"已发送 Cmd=0x{cmd_id:02X}, Seq={seq}", seq
            except OSError as exc:
                return False, f"发送失败: {exc}", seq

    def send_control(self, key: str, mode: int, target: float, ramp_ms: int = 200, min_speed_rpm: float = 300.0):
        return self.send_command(key, CMD_SET_CONTROL, pack_set_control(mode, target, ramp_ms, min_speed_rpm))

    def send_io(self, key: str, io_mask: int):
        return self.send_command(key, CMD_SET_IO, pack_set_io(io_mask))

    def send_pid(self, key: str, loop_type: int, kp: float, ki: float, kd: float, out_min: float, out_max: float):
        return self.send_command(key, CMD_SET_PID, pack_set_pid(loop_type, kp, ki, kd, out_min, out_max))

    def send_safety(
        self,
        key: str,
        max_torque_nm: float,
        max_speed_rpm: float,
        max_current_a: float,
        max_temp_c: float,
        max_dac_limit: float,
        hb_timeout_ms: int,
    ):
        return self.send_command(
            key,
            CMD_SET_SAFETY,
            pack_set_safety(max_torque_nm, max_speed_rpm, max_current_a, max_temp_c, max_dac_limit, hb_timeout_ms),
        )

    def send_sys_ctrl(self, key: str, action: int):
        return self.send_command(key, CMD_SYS_CTRL, pack_sys_ctrl(action))

    def send_cal_torque(self, key: str, cal_mode: int, value: float):
        return self.send_command(key, CMD_CAL_TORQUE, pack_cal_torque(cal_mode, value))

    def send_dac(self, key: str, channel: int, raw_value: int):
        return self.send_command(key, CMD_SET_DAC, pack_set_dac(channel, raw_value))

    def send_command_and_wait_ack(
        self, key: str, cmd_id: int, payload: bytes, timeout: float = 3.0
    ) -> tuple[bool, str]:
        session = self.get_session(key)
        if not session or not session.connected:
            return False, "节点未连接"
        with session.ack_cond:
            session.last_ack = None
            ok, msg, seq = self.send_command(key, cmd_id, payload)
            if not ok:
                return False, msg
            deadline = time.monotonic() + timeout
            while session.connected:
                ack = session.last_ack
                if ack and ack.reply_cmd_id == cmd_id and ack.reply_seq == seq:
                    if ack.status_code == 0:
                        return True, ack.status_text
                    return False, f"下位机拒绝 (status={ack.status_code}: {ack.status_text})"
                remain = deadline - time.monotonic()
                if remain <= 0:
                    return False, f"等待 ACK 超时 (Cmd=0x{cmd_id:02X}, Seq={seq})"
                session.ack_cond.wait(timeout=remain)
        return False, "节点已断开"

    def start_ota(self, key: str, fw_bytes: bytes) -> tuple[bool, str]:
        if not fw_bytes:
            return False, "固件文件为空"
        if len(fw_bytes) > 256 * 1024:
            return False, f"固件过大 ({len(fw_bytes)} B > 256 KB 暂存上限)"
        session = self.get_session(key)
        if not session or not session.connected:
            return False, "节点未连接"
        if session.ota_running:
            return False, "该节点正在进行 OTA 升级"
        session.ota_running = True
        t = threading.Thread(target=self._ota_worker, args=(key, fw_bytes), daemon=True)
        t.start()
        return True, f"已启动 OTA 上传 ({len(fw_bytes)} 字节)"

    def _ota_worker(self, key: str, fw_bytes: bytes) -> None:
        session = self.get_session(key)
        total = len(fw_bytes)
        crc32_val = zlib.crc32(fw_bytes) & 0xFFFFFFFF
        chunk_size = 512
        try:
            self._emit({
                "type": "ota_progress",
                "station_key": key,
                "percent": 0,
                "stage": "erasing",
                "message": f"正在擦除暂存区 ({total} B, CRC32=0x{crc32_val:08X})...",
            })
            ok, msg = self.send_command_and_wait_ack(
                key, CMD_OTA_BEGIN, pack_ota_begin(total, crc32_val), timeout=6.0
            )
            if not ok:
                raise RuntimeError(f"OTA_BEGIN 失败: {msg}")

            offset = 0
            last_pct = -1
            while offset < total:
                chunk = fw_bytes[offset : offset + chunk_size]
                ok, msg = self.send_command_and_wait_ack(
                    key, CMD_OTA_DATA, pack_ota_data(offset, chunk), timeout=3.0
                )
                if not ok:
                    raise RuntimeError(f"OTA_DATA @0x{offset:X} 失败: {msg}")
                offset += len(chunk)
                pct = int((offset * 100) / total)
                if pct != last_pct and (pct % 2 == 0 or offset >= total):
                    last_pct = pct
                    self._emit({
                        "type": "ota_progress",
                        "station_key": key,
                        "percent": pct,
                        "stage": "uploading",
                        "message": f"正在传输固件 {offset}/{total} 字节 ({pct}%)...",
                    })

            ok, msg = self.send_command_and_wait_ack(key, CMD_OTA_END, b"", timeout=6.0)
            if not ok:
                raise RuntimeError(f"OTA_END 校验失败: {msg}")

            self._emit({
                "type": "ota_progress",
                "station_key": key,
                "percent": 100,
                "stage": "done",
                "message": "校验成功！下位机正在重启并由 Bootloader 更新固件...",
            })
        except Exception as exc:
            self._emit({
                "type": "ota_progress",
                "station_key": key,
                "percent": 0,
                "stage": "error",
                "message": str(exc),
            })
        finally:
            if session:
                session.ota_running = False

    def _emit(self, event: dict[str, Any]) -> None:
        if self._on_event:
            self._on_event(event)

    def _heartbeat_loop(self) -> None:
        while self._running:
            time.sleep(0.5)
            if not self._hb_enabled:
                continue
            with self._sessions_lock:
                sessions = [s for s in self._sessions.values() if s.connected]
            for session in sessions:
                with session.tx_lock:
                    if not session.connected:
                        continue
                    frame = pack_frame(CMD_HEARTBEAT, session.next_seq(), b"")
                    try:
                        session.sock.sendall(frame)
                    except OSError:
                        pass

    def _accept_loop(self) -> None:
        while self._running and self._server_sock:
            try:
                sock, addr = self._server_sock.accept()
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                key = f"{addr[0]}:{addr[1]}"
                session = StationSession(key=key, sock=sock, addr=addr)

                with self._sessions_lock:
                    # Drop stale disconnected session with identical key if any
                    old = self._sessions.get(key)
                    if old and old.sock is not sock:
                        try:
                            old.sock.close()
                        except OSError:
                            pass
                    self._sessions[key] = session

                self._emit({"type": "station_connected", "station": session.summary()})
                threading.Thread(
                    target=self._rx_worker,
                    args=(session,),
                    daemon=True,
                    name=f"dyno-rx-{key}",
                ).start()
            except OSError:
                break

    def _rx_worker(self, session: StationSession) -> None:
        def on_frame(cmd_id: int, seq: int, payload: bytes) -> None:
            self._handle_frame(session, cmd_id, seq, payload)

        def on_crc_error(calc_crc: int, rx_crc: int) -> None:
            session.crc_errors += 1
            self._emit(
                {
                    "type": "log",
                    "level": "warn",
                    "station_key": session.key,
                    "message": f"CRC 校验失败 (calc=0x{calc_crc:04X}, rx=0x{rx_crc:04X})",
                }
            )

        parser = FrameStreamParser(on_frame=on_frame, on_crc_error=on_crc_error)

        while self._running and session.connected:
            try:
                data = session.sock.recv(2048)
                if not data:
                    break
                parser.feed(data)
            except OSError:
                break

        session.connected = False
        try:
            session.sock.close()
        except OSError:
            pass
        self._emit({"type": "station_disconnected", "station_key": session.key})

    def _handle_frame(self, session: StationSession, cmd_id: int, seq: int, payload: bytes) -> None:
        now = time.time()
        session.last_rx_time = now

        if cmd_id == CMD_REGISTER:
            reg = parse_register_payload(payload)
            if reg:
                session.station_id = reg.station_id
                session.uid = reg.uid
                session.fw_version = reg.fw_version

                removed_keys: list[str] = []
                with self._sessions_lock:
                    for other_key, other in list(self._sessions.items()):
                        if other_key == session.key:
                            continue
                        same_device = (
                            (reg.uid and other.uid == reg.uid)
                            or (not reg.uid and other.station_id == reg.station_id)
                        )
                        if same_device and (not other.connected or other.addr[0] == session.addr[0]):
                            if other.connected:
                                other.connected = False
                                try:
                                    other.sock.close()
                                except OSError:
                                    pass
                            del self._sessions[other_key]
                            removed_keys.append(other_key)

                self._emit(
                    {
                        "type": "station_registered",
                        "station_key": session.key,
                        "removed_keys": removed_keys,
                        "register": reg.to_dict(),
                        "station": session.summary(),
                    }
                )
        elif cmd_id == CMD_DATA_REPORT:
            pt = parse_telemetry_payload(payload, now)
            if pt:
                session.pkt_count += 1
                with session.data_lock:
                    session.latest = pt
                    session.history.append(pt)
                    session.pending_ws.append(pt)
                    session.rx_timestamps.append(now)
                    if session.recording:
                        session.recorded_rows.append(
                            [
                                round(pt.rx_time, 4),
                                pt.timestamp_ms,
                                pt.work_mode,
                                pt.alarm_flags,
                                pt.elec_type,
                                pt.io_status,
                                pt.torque_nm,
                                pt.speed_rpm,
                                pt.mech_power_w,
                                pt.dac_voltage,
                                pt.elec_voltage,
                                pt.elec_current,
                                pt.elec_power,
                                pt.power_factor,
                                pt.elec_frequency,
                                pt.efficiency,
                            ]
                        )
        elif cmd_id == CMD_ACK:
            ack = parse_ack_payload(payload)
            if ack:
                with session.ack_cond:
                    session.last_ack = ack
                    session.ack_cond.notify_all()
                self._emit(
                    {
                        "type": "ack",
                        "station_key": session.key,
                        "ack": ack.to_dict(),
                    }
                )
        else:
            self._emit(
                {
                    "type": "log",
                    "level": "info",
                    "station_key": session.key,
                    "message": f"未知帧 Cmd=0x{cmd_id:02X}, Seq={seq}, Len={len(payload)}",
                }
            )
