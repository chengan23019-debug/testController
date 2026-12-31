"""
GD32F470 Dynamometer Binary Protocol Definition & Stream Parser.

Frame format (Little-Endian):
  [0xAA][0x55][LenL][LenH][CmdID][Seq][Payload...][CRC16_L][CRC16_H]
"""

from __future__ import annotations

import struct
from dataclasses import asdict, dataclass
from typing import Callable

HEADER_BYTE0 = 0xAA
HEADER_BYTE1 = 0x55
MAX_PAYLOAD_LEN = 1024

CMD_HEARTBEAT = 0x01
CMD_DATA_REPORT = 0x02
CMD_REGISTER = 0x03
CMD_SET_CONTROL = 0x10
CMD_SET_IO = 0x11
CMD_SET_PID = 0x12
CMD_SET_SAFETY = 0x13
CMD_SYS_CTRL = 0x14
CMD_CAL_TORQUE = 0x15
CMD_SET_DAC = 0x16
CMD_OTA_BEGIN = 0x20
CMD_OTA_DATA = 0x21
CMD_OTA_END = 0x22
CMD_ACK = 0x80

MODE_NAMES = {
    0: "IDLE (待机)",
    1: "OPEN_LOOP (开环DAC)",
    2: "CONST_TORQUE (恒扭矩)",
    3: "CONST_SPEED (恒转速)",
    4: "CONST_PIN (恒输入功率)",
    5: "CONST_POUT (恒输出功率)",
}

ELEC_TYPE_NAMES = {
    0: "离线",
    1: "AC",
    2: "DC",
}

ACK_STATUS_NAMES = {
    0: "成功",
    1: "参数非法",
    2: "故障锁存中(需先清故障)",
    3: "控制权被485占用",
    4: "未知指令",
}

ALARM_BITS = [
    (0, "HB_TIMEOUT"),
    (1, "OVER_TORQUE"),
    (2, "OVER_SPEED"),
    (3, "OVER_CURR"),
    (4, "STALL"),
    (5, "ESTOP"),
    (6, "OVER_TEMP"),
    (7, "ELEC_OFFLINE"),
]


def calc_crc16_modbus(data: bytes | bytearray) -> int:
    """Calculate CRC16-Modbus checksum."""
    crc = 0xFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            if crc & 0x0001:
                crc = (crc >> 1) ^ 0xA001
            else:
                crc >>= 1
    return crc


def decode_alarm_flags(flags: int) -> list[str]:
    """Return list of active alarm names from alarm bitmask."""
    if flags == 0:
        return []
    return [name for bit, name in ALARM_BITS if flags & (1 << bit)]


@dataclass(slots=True)
class RegisterInfo:
    station_id: int
    uid: str
    fw_version: str

    def to_dict(self) -> dict:
        return asdict(self)


@dataclass(slots=True)
class TelemetryPoint:
    rx_time: float
    timestamp_ms: int
    work_mode: int
    alarm_flags: int
    alarms: list[str]
    elec_type: int
    io_status: int
    ctrl_source_485: bool
    torque_nm: float
    speed_rpm: float
    mech_power_w: float
    dac_voltage: float
    elec_voltage: float
    elec_current: float
    elec_power: float
    power_factor: float
    elec_frequency: float
    efficiency: float
    pga_gain: int = 0

    def to_dict(self) -> dict:
        return asdict(self)


@dataclass(slots=True)
class AckInfo:
    reply_cmd_id: int
    reply_seq: int
    status_code: int
    status_text: str

    def to_dict(self) -> dict:
        return asdict(self)


def pack_frame(cmd_id: int, seq: int, payload: bytes = b"") -> bytes:
    """Pack a complete protocol frame with header and CRC16."""
    header = struct.pack("<BBHBB", HEADER_BYTE0, HEADER_BYTE1, len(payload), cmd_id, seq & 0xFF)
    frame_no_crc = header + payload
    crc = calc_crc16_modbus(frame_no_crc)
    return frame_no_crc + struct.pack("<H", crc)


def pack_set_control(mode: int, target: float, ramp_ms: int = 200, min_speed_rpm: float = 300.0) -> bytes:
    return struct.pack("<BfHf", mode, target, ramp_ms, min_speed_rpm)


def pack_set_io(io_mask: int) -> bytes:
    return struct.pack("<B", io_mask & 0xFF)


def pack_set_pid(loop_type: int, kp: float, ki: float, kd: float, out_min: float = 0.0, out_max: float = 3.3) -> bytes:
    return struct.pack("<Bfffff", loop_type, kp, ki, kd, out_min, out_max)


def pack_set_safety(
    max_torque_nm: float,
    max_speed_rpm: float,
    max_current_a: float,
    max_temp_c: float,
    max_dac_limit: float,
    hb_timeout_ms: int,
) -> bytes:
    return struct.pack("<fffffH", max_torque_nm, max_speed_rpm, max_current_a, max_temp_c, max_dac_limit, hb_timeout_ms)


def pack_sys_ctrl(action: int) -> bytes:
    return struct.pack("<B", action & 0xFF)


def pack_cal_torque(cal_mode: int, value: float) -> bytes:
    return struct.pack("<Bf", cal_mode & 0xFF, value)


def pack_set_dac(channel: int, raw_value: int) -> bytes:
    return struct.pack("<BH", channel & 0xFF, raw_value & 0xFFFF)


def pack_ota_begin(total_size: int, crc32_val: int) -> bytes:
    return struct.pack("<II", total_size, crc32_val & 0xFFFFFFFF)


def pack_ota_data(offset: int, chunk: bytes) -> bytes:
    return struct.pack("<I", offset) + chunk


def parse_register_payload(payload: bytes) -> RegisterInfo | None:
    if len(payload) < 15:
        return None
    station_id, uid0, uid1, uid2, fw_ver = struct.unpack("<BIIIH", payload[:15])
    return RegisterInfo(
        station_id=station_id,
        uid=f"{uid0:08X}-{uid1:08X}-{uid2:08X}",
        fw_version=f"V{fw_ver >> 8}.{fw_ver & 0xFF:02d}",
    )


def parse_telemetry_payload(payload: bytes, rx_time: float) -> TelemetryPoint | None:
    if len(payload) < 48:
        return None
    (
        ts,
        mode,
        alarm,
        elec_type,
        io_status,
        torque,
        speed,
        mech_pwr,
        dac_v,
        elec_v,
        elec_i,
        elec_pwr,
        pf,
        freq,
        eff,
    ) = struct.unpack("<IBBBBffffffffff", payload[:48])
    pga_map = {0: 1, 1: 2, 2: 64, 3: 128}
    pga_gain = pga_map.get((io_status >> 4) & 0x03, 0) if (io_status & 0x40) else 0
    return TelemetryPoint(
        rx_time=rx_time,
        timestamp_ms=ts,
        work_mode=mode,
        alarm_flags=alarm,
        alarms=decode_alarm_flags(alarm),
        elec_type=elec_type,
        io_status=io_status,
        ctrl_source_485=bool(io_status & 0x80),
        torque_nm=round(torque, 4),
        speed_rpm=round(speed, 2),
        mech_power_w=round(mech_pwr, 2),
        dac_voltage=round(dac_v, 4),
        elec_voltage=round(elec_v, 2),
        elec_current=round(elec_i, 4),
        elec_power=round(elec_pwr, 2),
        power_factor=round(pf, 4),
        elec_frequency=round(freq, 2),
        efficiency=round(eff, 2),
        pga_gain=pga_gain,
    )


def parse_ack_payload(payload: bytes) -> AckInfo | None:
    if len(payload) < 3:
        return None
    reply_cmd, reply_seq, status = struct.unpack("<BBB", payload[:3])
    return AckInfo(
        reply_cmd_id=reply_cmd,
        reply_seq=reply_seq,
        status_code=status,
        status_text=ACK_STATUS_NAMES.get(status, f"未知状态({status})"),
    )


class FrameStreamParser:
    """Byte-by-byte binary frame parser state machine."""

    def __init__(
        self,
        on_frame: Callable[[int, int, bytes], None],
        on_crc_error: Callable[[int, int], None] | None = None,
    ) -> None:
        self._on_frame = on_frame
        self._on_crc_error = on_crc_error
        self._state = 0
        self._cmd_id = 0
        self._seq = 0
        self._payload_len = 0
        self._rx_buf = bytearray()
        self._raw_frame = bytearray()

    def feed(self, data: bytes) -> None:
        for b in data:
            if self._state == 0:
                if b == HEADER_BYTE0:
                    self._raw_frame = bytearray([b])
                    self._state = 1
            elif self._state == 1:
                if b == HEADER_BYTE1:
                    self._raw_frame.append(b)
                    self._state = 2
                elif b == HEADER_BYTE0:
                    self._raw_frame = bytearray([b])
                    self._state = 1
                else:
                    self._state = 0
            elif self._state == 2:
                self._payload_len = b
                self._raw_frame.append(b)
                self._state = 3
            elif self._state == 3:
                self._payload_len |= b << 8
                self._raw_frame.append(b)
                self._state = 0 if self._payload_len > MAX_PAYLOAD_LEN else 4
            elif self._state == 4:
                self._cmd_id = b
                self._raw_frame.append(b)
                self._state = 5
            elif self._state == 5:
                self._seq = b
                self._raw_frame.append(b)
                self._rx_buf.clear()
                self._state = 7 if self._payload_len == 0 else 6
            elif self._state == 6:
                self._rx_buf.append(b)
                self._raw_frame.append(b)
                if len(self._rx_buf) >= self._payload_len:
                    self._state = 7
            elif self._state == 7:
                self._raw_frame.append(b)
                self._state = 8
            elif self._state == 8:
                self._raw_frame.append(b)
                self._state = 0
                calc_crc = calc_crc16_modbus(self._raw_frame[:-2])
                rx_crc = self._raw_frame[-2] | (self._raw_frame[-1] << 8)
                if calc_crc == rx_crc:
                    self._on_frame(self._cmd_id, self._seq, bytes(self._rx_buf))
                elif self._on_crc_error:
                    self._on_crc_error(calc_crc, rx_crc)
