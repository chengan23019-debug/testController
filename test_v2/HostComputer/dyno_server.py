#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
===============================================================================
 GD32F470 测功机(Dynamometer) 中心服务端 (Center Server V2)
 对齐 code_artifact.md 第5章二进制协议:
   - 帧封装: [0xAA][0x55][LenL][LenH][CmdID][Seq][Payload][CRC16_L][CRC16_H]
   - 48 Bytes 遥测载荷 (运行态 50Hz / 待机态 2Hz)
   - 500ms 自动下行心跳保活 (CMD_HEARTBEAT 0x01)
   - 建连首帧注册识别 (CMD_REGISTER 0x03)
===============================================================================
"""

import socket
import struct
import threading
import time
import sys

# 协议常量 (小端序帧头 0x55AA -> 字节流 0xAA, 0x55)
HEADER_BYTE0 = 0xAA
HEADER_BYTE1 = 0x55

CMD_HEARTBEAT   = 0x01  # PC -> MCU: 下行心跳 (0B, 不回 ACK)
CMD_DATA_REPORT = 0x02  # MCU -> PC: 实时遥测 (48B)
CMD_REGISTER    = 0x03  # MCU -> PC: 建连首帧注册 (15B)
CMD_SET_CONTROL = 0x10  # PC -> MCU: 控制模式/目标/斜坡/失速下限
CMD_SET_IO      = 0x11  # PC -> MCU: 继电器 I/O 控制
CMD_SET_PID     = 0x12  # PC -> MCU: PID 参数下发
CMD_SET_SAFETY  = 0x13  # PC -> MCU: 安全红线配置
CMD_SYS_CTRL    = 0x14  # PC -> MCU: 系统动作 (1=急停, 2=清故障锁, 3=扭矩去皮)
CMD_ACK         = 0x80  # MCU -> PC: 通用应答

MODE_NAMES = {
    0: "IDLE (待机)",
    1: "OPEN_LOOP (开环DAC)",
    2: "CONST_TORQUE (恒扭矩)",
    3: "CONST_SPEED (恒转速)",
    4: "CONST_PIN (恒输入功率)",
    5: "CONST_POUT (恒输出功率)"
}

ELEC_TYPE_NAMES = {
    0: "离线",
    1: "AC",
    2: "DC"
}

ACK_STATUS_NAMES = {
    0: "成功",
    1: "参数非法",
    2: "故障锁存中(需先清故障)",
    3: "控制权被485占用",
    4: "未知指令"
}


def calc_crc16_modbus(data: bytes) -> int:
    """计算 CRC16-Modbus 校验和"""
    crc = 0xFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            if crc & 0x0001:
                crc = (crc >> 1) ^ 0xA001
            else:
                crc >>= 1
    return crc


def format_alarm_flags(flags: int) -> str:
    if flags == 0:
        return "OK"
    bits = [
        (0, "HB_TIMEOUT"),
        (1, "OVER_TORQUE"),
        (2, "OVER_SPEED"),
        (3, "OVER_CURR"),
        (4, "STALL"),
        (5, "ESTOP"),
        (6, "OVER_TEMP"),
        (7, "ELEC_OFFLINE"),
    ]
    active = [name for bit, name in bits if (flags & (1 << bit))]
    return "|".join(active)


class DynoCenterServer:
    def __init__(self, host: str = "0.0.0.0", port: int = 8080):
        self.host = host
        self.port = port
        self.server_sock = None
        self.client_sock = None
        self.client_addr = None
        self.tx_lock = threading.Lock()
        self.running = False
        self.seq = 0

        self.pkt_count = 0
        self.last_pkt_time = 0.0
        self.start_time = time.time()
        self.verbose = False
        self.hb_enabled = True

    def start(self):
        """启动 TCP 中心服务端"""
        self.server_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.server_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.server_sock.bind((self.host, self.port))
        self.server_sock.listen(5)
        self.running = True

        print("==================================================================")
        print(f"[*] GD32F470 测功机中心服务器 V2 已启动，监听 [{self.host}:{self.port}]...")
        print("[*] 协议格式: 0xAA 0x55 + Len(LE) + Cmd + Seq + Payload + CRC16(LE)")
        print("==================================================================")

        threading.Thread(target=self._accept_loop, daemon=True).start()
        threading.Thread(target=self._heartbeat_loop, daemon=True).start()

    def _heartbeat_loop(self):
        """每 500ms 下发一次下行心跳保活"""
        while self.running:
            time.sleep(0.5)
            if self.hb_enabled and self.client_sock:
                self.send_cmd(CMD_HEARTBEAT, b"", quiet=True)

    def _accept_loop(self):
        """循环等待客户端连接"""
        while self.running:
            try:
                sock, addr = self.server_sock.accept()
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

                print(f"\n[+] 测功机节点上线！地址: {addr[0]}:{addr[1]} (TCP_NODELAY 已开启)", flush=True)

                with self.tx_lock:
                    if self.client_sock:
                        try:
                            self.client_sock.close()
                        except Exception:
                            pass
                    self.client_sock = sock
                    self.client_addr = addr

                self.pkt_count = 0
                self.last_pkt_time = 0.0
                self.start_time = time.time()

                threading.Thread(target=self._rx_worker, args=(sock, addr), daemon=True).start()
            except Exception as e:
                if self.running:
                    print(f"[-] Accept 异常: {e}")
                break

    def _rx_worker(self, sock: socket.socket, addr):
        """流解析状态机: [0xAA][0x55][LenL][LenH][Cmd][Seq][Payload][CRC_L][CRC_H]"""
        state = 0
        cmd_id = 0
        seq_num = 0
        payload_len = 0
        rx_buf = bytearray()
        raw_frame = bytearray()

        while self.running:
            try:
                data = sock.recv(2048)
                if not data:
                    print(f"\n[-] 节点 [{addr[0]}:{addr[1]}] 已断开连接。", flush=True)
                    break

                for b in data:
                    if state == 0:  # Header Byte 0: 0xAA
                        if b == HEADER_BYTE0:
                            raw_frame = bytearray([b])
                            state = 1
                    elif state == 1:  # Header Byte 1: 0x55
                        if b == HEADER_BYTE1:
                            raw_frame.append(b)
                            state = 2
                        elif b == HEADER_BYTE0:
                            raw_frame = bytearray([b])
                            state = 1
                        else:
                            state = 0
                    elif state == 2:  # Length Low
                        payload_len = b
                        raw_frame.append(b)
                        state = 3
                    elif state == 3:  # Length High
                        payload_len |= (b << 8)
                        raw_frame.append(b)
                        if payload_len > 512:
                            state = 0
                        else:
                            state = 4
                    elif state == 4:  # CmdID
                        cmd_id = b
                        raw_frame.append(b)
                        state = 5
                    elif state == 5:  # Seq
                        seq_num = b
                        raw_frame.append(b)
                        rx_buf.clear()
                        state = 7 if payload_len == 0 else 6
                    elif state == 6:  # Payload
                        rx_buf.append(b)
                        raw_frame.append(b)
                        if len(rx_buf) >= payload_len:
                            state = 7
                    elif state == 7:  # CRC Low
                        raw_frame.append(b)
                        state = 8
                    elif state == 8:  # CRC High
                        raw_frame.append(b)
                        state = 0

                        calc_crc = calc_crc16_modbus(raw_frame[:-2])
                        rx_crc = raw_frame[-2] | (raw_frame[-1] << 8)
                        if calc_crc == rx_crc:
                            self._handle_frame(cmd_id, seq_num, bytes(rx_buf))
                        else:
                            print(f"[!] CRC 校验失败! 计算:0x{calc_crc:04X}, 收到:0x{rx_crc:04X}")
            except Exception as e:
                print(f"[-] 数据接收异常: {e}")
                break

        with self.tx_lock:
            if self.client_sock is sock:
                self.client_sock = None

    def _handle_frame(self, cmd_id: int, seq_num: int, payload: bytes):
        """业务帧处理"""
        now = time.time()
        dt_ms = (now - self.last_pkt_time) * 1000.0 if self.last_pkt_time > 0 else 0.0
        self.last_pkt_time = now

        if cmd_id == CMD_REGISTER:
            if len(payload) >= 15:
                station_id, uid0, uid1, uid2, fw_ver = struct.unpack("<BIIIH", payload[:15])
                print(f"\n[注册帧 CMD_REGISTER] 台位号: {station_id} | "
                      f"UID: {uid0:08X}-{uid1:08X}-{uid2:08X} | 固件: V{fw_ver >> 8}.{fw_ver & 0xFF:02d}\n",
                      flush=True)

        elif cmd_id == CMD_DATA_REPORT:
            self.pkt_count += 1
            if len(payload) >= 48:
                (ts, mode, alarm, elec_type, io_status,
                 torque, speed, mech_pwr, dac_v,
                 elec_v, elec_i, elec_pwr, pf, freq, eff) = struct.unpack("<IBBBBffffffffff", payload[:48])

                mode_str = MODE_NAMES.get(mode, f"未知({mode})")
                elec_str = ELEC_TYPE_NAMES.get(elec_type, str(elec_type))
                alarm_str = format_alarm_flags(alarm)
                fps = self.pkt_count / max(0.001, (now - self.start_time))

                if self.verbose or (self.pkt_count % 5 == 0 or self.pkt_count <= 3):
                    print(f"[{ts:8d}ms | #{self.pkt_count:05d} | dt:{dt_ms:5.1f}ms | {fps:4.1f}Hz | {mode_str} | "
                          f"IO:0x{io_status:02X} | 告警:{alarm_str}]\n"
                          f"   -> [机械] 扭矩:{torque:6.2f} N.m | 转速:{speed:7.1f} RPM | 机械功率:{mech_pwr:7.1f} W | DAC:{dac_v:4.2f} V\n"
                          f"   -> [电参:{elec_str}] {elec_v:6.2f} V | {elec_i:6.3f} A | {elec_pwr:7.1f} W | PF:{pf:5.3f} | {freq:5.2f} Hz | 效率:{eff:5.1f}%",
                          flush=True)
            else:
                print(f"[!] 遥测帧长度不足: {len(payload)} 字节 (期望 48)", flush=True)

        elif cmd_id == CMD_ACK:
            if len(payload) >= 3:
                reply_cmd, reply_seq, status = struct.unpack("<BBB", payload[:3])
                status_desc = ACK_STATUS_NAMES.get(status, f"未知状态({status})")
                print(f"\n[ACK] Cmd=0x{reply_cmd:02X}, Seq={reply_seq}, 结果={status_desc}\n", flush=True)
        else:
            print(f"[RX 未知帧] Cmd:0x{cmd_id:02X}, Seq:{seq_num}, Len:{len(payload)}", flush=True)

    def send_cmd(self, cmd_id: int, payload: bytes, quiet: bool = False):
        """打包并下发命令帧: [0xAA][0x55][LenL][LenH][Cmd][Seq][Payload][CRC_L][CRC_H]"""
        with self.tx_lock:
            if not self.client_sock:
                if not quiet:
                    print("[!] 当前无 GD32 节点连接，无法下发指令！")
                return

            self.seq = (self.seq + 1) & 0xFF
            header = struct.pack("<BBHBB", HEADER_BYTE0, HEADER_BYTE1, len(payload), cmd_id, self.seq)
            frame_no_crc = header + payload
            crc = calc_crc16_modbus(frame_no_crc)
            full_frame = frame_no_crc + struct.pack("<H", crc)

            try:
                self.client_sock.sendall(full_frame)
                if not quiet:
                    print(f"[TX] 指令 0x{cmd_id:02X} 已发送 ({len(full_frame)} 字节, Seq={self.seq})")
            except Exception as e:
                if not quiet:
                    print(f"[-] 指令发送失败: {e}")

    def cmd_set_control(self, mode: int, target: float, ramp_ms: int = 200, min_speed_rpm: float = 300.0):
        payload = struct.pack("<BfHf", mode, target, ramp_ms, min_speed_rpm)
        self.send_cmd(CMD_SET_CONTROL, payload)

    def cmd_set_io(self, io_mask: int):
        payload = struct.pack("<B", io_mask & 0xFF)
        self.send_cmd(CMD_SET_IO, payload)

    def cmd_set_pid(self, loop_type: int, kp: float, ki: float, kd: float, out_min: float = 0.0, out_max: float = 3.3):
        payload = struct.pack("<Bfffff", loop_type, kp, ki, kd, out_min, out_max)
        self.send_cmd(CMD_SET_PID, payload)

    def cmd_sys_ctrl(self, action: int):
        payload = struct.pack("<B", action)
        self.send_cmd(CMD_SYS_CTRL, payload)


def interactive_cli(server: DynoCenterServer):
    """交互式控制台菜单"""
    time.sleep(0.3)
    print("\n==================================================================")
    print(" 测功机中心服务器 V2 控制指令说明:")
    print("   idle            : 切回待机模式 (0)")
    print("   m <volts>       : 开环 DAC 电压 (0~3.3V)               [示例: m 0.5]")
    print("   t <torque>      : 恒扭矩闭环 (N.m)                     [示例: t 5.0]")
    print("   s <rpm>         : 恒转速闭环 (RPM)                     [示例: s 3000]")
    print("   pin <watts>     : 恒输入功率串级闭环 (W)               [示例: pin 200]")
    print("   pout <w> [nmin] : 恒输出功率闭环 (W, 最低转速RPM)      [示例: pout 150 500]")
    print("   io <mask>       : 继电器掩码 (Bit0电源, Bit1风扇)      [示例: io 3]")
    print("   pid <loop> <kp> <ki> <kd> [max]: 配PID (0扭/1速/2Pin/3Pout)")
    print("   e               : 软件急停 (SYS_CTRL=1)")
    print("   clr             : 清除故障锁存 (SYS_CTRL=2)")
    print("   tare            : 扭矩去皮归零并存Flash (SYS_CTRL=3)")
    print("   v               : 切换全包逐帧打印 (Verbose)")
    print("   q               : 退出")
    print("==================================================================\n")

    while server.running:
        try:
            line = input().strip()
            if not line:
                continue

            parts = line.split()
            cmd = parts[0].lower()

            if cmd == 'q':
                server.running = False
                sys.exit(0)
            elif cmd == 'v':
                server.verbose = not server.verbose
                print(f"[*] 逐帧打印: {'开启' if server.verbose else '关闭'}")
            elif cmd == 'idle':
                server.cmd_set_control(0, 0.0)
            elif cmd == 'm' and len(parts) >= 2:
                server.cmd_set_control(1, float(parts[1]))
            elif cmd == 't' and len(parts) >= 2:
                server.cmd_set_control(2, float(parts[1]))
            elif cmd == 's' and len(parts) >= 2:
                server.cmd_set_control(3, float(parts[1]))
            elif cmd == 'pin' and len(parts) >= 2:
                server.cmd_set_control(4, float(parts[1]))
            elif cmd == 'pout' and len(parts) >= 2:
                nmin = float(parts[2]) if len(parts) >= 3 else 300.0
                server.cmd_set_control(5, float(parts[1]), min_speed_rpm=nmin)
            elif cmd == 'io' and len(parts) >= 2:
                server.cmd_set_io(int(parts[1], 0))
            elif cmd == 'pid' and len(parts) >= 5:
                out_max = float(parts[5]) if len(parts) >= 6 else 3.3
                server.cmd_set_pid(int(parts[1]), float(parts[2]), float(parts[3]), float(parts[4]), 0.0, out_max)
            elif cmd == 'e':
                server.cmd_sys_ctrl(1)
            elif cmd == 'clr':
                server.cmd_sys_ctrl(2)
            elif cmd == 'tare':
                server.cmd_sys_ctrl(3)
            else:
                print(f"[!] 未知或参数不足的指令: '{line}'")
        except (ValueError, IndexError) as e:
            print(f"[!] 参数解析错误: {e}")
        except (EOFError, KeyboardInterrupt):
            server.running = False
            break


if __name__ == "__main__":
    port = 8080
    if len(sys.argv) > 1:
        port = int(sys.argv[1])

    server = DynoCenterServer(host="0.0.0.0", port=port)
    server.start()
    interactive_cli(server)
