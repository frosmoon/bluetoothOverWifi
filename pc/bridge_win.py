import argparse
import ctypes
from ctypes import wintypes
import os
import re
import secrets
import socket
import struct
import threading
import logging
import sys
import time
import signal
import select

logging.basicConfig(level=logging.INFO, format='%(asctime)s [%(levelname)s] %(message)s')
logger = logging.getLogger("Bridge")

LISTEN_HOST = "0.0.0.0"
LISTEN_PORT = 9000
DEVICE = r"\\.\VirtualBthBridge"
MAC_CONF_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "bt_mac.conf")
HANDSHAKE_MAGIC = b"BTMAC\x01"
ZERO_MAC = b"\x00" * 6

GENERIC_READ, GENERIC_WRITE = 0x80000000, 0x40000000
FILE_SHARE_READ, FILE_SHARE_WRITE = 1, 2
OPEN_EXISTING = 3
FILE_FLAG_OVERLAPPED = 0x40000000
ERROR_IO_PENDING = 997
ERROR_OPERATION_ABORTED = 995
WAIT_OBJECT_0 = 0
WAIT_FAILED = 0xFFFFFFFF
INFINITE = 0xFFFFFFFF

# IOCTLs from driver/Driver.c
IOCTL_VBTH_BRIDGE_READ = (0x8000 << 16) | (0x801 << 2)
IOCTL_VBTH_BRIDGE_WRITE = (0x8000 << 16) | (0x802 << 2)
IOCTL_VBTH_BRIDGE_ENABLE_RADIO = (0x8000 << 16) | (0x803 << 2)
MAX_ACL_PACKET = 4096  # BTHX MaxAclTransferInSize limit (header + data)
BRIDGE_READ_SIZE = 5 + MAX_ACL_PACKET   # 4B len + 1B type + max payload

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

kernel32.CreateFileW.restype = wintypes.HANDLE
kernel32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                                 wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD,
                                 wintypes.HANDLE]
kernel32.DeviceIoControl.restype = wintypes.BOOL


class _OVERLAPPED_UNION(ctypes.Union):
    _fields_ = [("Offset", wintypes.DWORD), ("Pointer", ctypes.c_void_p)]


class OVERLAPPED(ctypes.Structure):
    _anonymous_ = ("u",)
    _fields_ = [("Internal", ctypes.c_size_t),
                ("InternalHigh", ctypes.c_size_t),
                ("u", _OVERLAPPED_UNION),
                ("hEvent", wintypes.HANDLE)]


kernel32.DeviceIoControl.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPVOID,
                                     wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD,
                                     ctypes.POINTER(wintypes.DWORD), ctypes.POINTER(OVERLAPPED)]
kernel32.CloseHandle.restype = wintypes.BOOL
kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
kernel32.CancelIoEx.restype = wintypes.BOOL
kernel32.CancelIoEx.argtypes = [wintypes.HANDLE, wintypes.LPVOID]
kernel32.CreateEventW.restype = wintypes.HANDLE
kernel32.CreateEventW.argtypes = [wintypes.LPVOID, wintypes.BOOL, wintypes.BOOL, wintypes.LPCWSTR]
kernel32.SetEvent.restype = wintypes.BOOL
kernel32.SetEvent.argtypes = [wintypes.HANDLE]
kernel32.WaitForMultipleObjects.restype = wintypes.DWORD
kernel32.WaitForMultipleObjects.argtypes = [wintypes.DWORD, ctypes.POINTER(wintypes.HANDLE),
                                           wintypes.BOOL, wintypes.DWORD]
kernel32.WaitForSingleObject.restype = wintypes.DWORD
kernel32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
kernel32.GetOverlappedResult.restype = wintypes.BOOL
kernel32.GetOverlappedResult.argtypes = [wintypes.HANDLE, ctypes.POINTER(OVERLAPPED),
                                         ctypes.POINTER(wintypes.DWORD), wintypes.BOOL]

PHANDLER_ROUTINE = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.DWORD)
kernel32.SetConsoleCtrlHandler.restype = wintypes.BOOL
kernel32.SetConsoleCtrlHandler.argtypes = [PHANDLER_ROUTINE, wintypes.BOOL]

INVALID_HANDLE_VALUE = wintypes.HANDLE(-1).value
_process_stop = threading.Event()
_process_stop_handle = None
_active_session_handle = None
_active_session_event = None
_active_conn = None
_driver_handles = []
_session_handle_lock = threading.Lock()
_ctrl_handler_ref = None
_expected_mac = ZERO_MAC  # BD_ADDR richiesto nella sessione corrente (BE)


def parse_mac(mac_str):
    cleaned = mac_str.strip().replace("-", ":")
    if not re.fullmatch(r"([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}", cleaned):
        raise ValueError(f"Invalid MAC format: {mac_str!r} (expected XX:XX:XX:XX:XX:XX)")
    raw = bytes.fromhex(cleaned.replace(":", ""))
    if raw in (b"\x00" * 6, b"\xff" * 6):
        raise ValueError("MAC cannot be all-zeros or broadcast FF:FF:FF:FF:FF:FF")
    if raw[0] & 0x01:
        raise ValueError(
            f"Invalid unicast MAC {cleaned}: first byte (0x{raw[0]:02X}) must be even (bit 0 = 0)"
        )
    return raw


def format_mac_be(raw):
    return ":".join(f"{b:02X}" for b in raw)


def generate_local_mac():
    # Bit 0 = 0 (unicast), Bit 1 = 1 (locally administered -> 0x02 prefix)
    return bytes([0x02]) + secrets.token_bytes(5)


def resolve_custom_mac(cli_mac):
    if cli_mac is not None:
        val = cli_mac.strip().lower()
        if val == "none":
            with open(MAC_CONF_PATH, "w", encoding="utf-8") as f:
                f.write("none\n")
            return ZERO_MAC
        raw = generate_local_mac() if val == "generate" else parse_mac(cli_mac)
        with open(MAC_CONF_PATH, "w", encoding="utf-8") as f:
            f.write(format_mac_be(raw) + "\n")
        return raw

    if os.path.exists(MAC_CONF_PATH):
        with open(MAC_CONF_PATH, "r", encoding="utf-8") as f:
            saved = f.read().strip()
        if saved.lower() == "none":
            return ZERO_MAC
        if saved:
            return parse_mac(saved)

    raw = generate_local_mac()
    with open(MAC_CONF_PATH, "w", encoding="utf-8") as f:
        f.write(format_mac_be(raw) + "\n")
    return raw


class AclOversize(Exception):
    """ACL frame exceeds the controller-reported buffer; drop it, keep the session."""


class AclPacer:
    """Mirror the controller's advertised ACL credits at the TCP egress."""
    def __init__(self):
        self.cv = threading.Condition()
        self.limits = {"br": None, "le": None}
        self.packet_limits = {"br": None, "le": None}
        self.outstanding = {"br": 0, "le": 0}
        self.handles = {}
        self.outstanding_by_handle = {}

    def set_buffers(self, kind, packet_len, slots):
        with self.cv:
            self.limits[kind] = slots
            self.packet_limits[kind] = packet_len
            if kind == "br" and self.limits["le"] is None:
                self.limits["le"] = slots
                self.packet_limits["le"] = packet_len
            if kind == "le" and slots == 0:
                self.limits["le"] = self.limits["br"]
                self.packet_limits["le"] = self.packet_limits["br"]
            if kind == "br" and slots == 0:
                logger.error("Controller reports zero BR/EDR ACL slots; ACL TX will remain paused")
            logger.info("ACL pacing %s: packet_data=%d slots=%d", kind, packet_len, slots)
            self.cv.notify_all()

    def connected(self, handle, kind):
        with self.cv:
            self.handles[handle] = kind
            self.outstanding_by_handle.setdefault(handle, 0)
            self.cv.notify_all()

    def disconnected(self, handle):
        with self.cv:
            kind = self.handles.pop(handle, "br")
            self.outstanding[kind] = max(
                0, self.outstanding[kind] - self.outstanding_by_handle.pop(handle, 0))
            self.cv.notify_all()

    def completed(self, handle, count):
        with self.cv:
            kind = self.handles.get(handle, "br")
            completed = min(count, self.outstanding_by_handle.get(handle, 0))
            self.outstanding_by_handle[handle] = self.outstanding_by_handle.get(handle, 0) - completed
            self.outstanding[kind] = max(0, self.outstanding[kind] - completed)
            self.cv.notify_all()

    def reset(self):
        with self.cv:
            self.limits = {"br": None, "le": None}
            self.packet_limits = {"br": None, "le": None}
            self.outstanding = {"br": 0, "le": 0}
            self.handles.clear()
            self.outstanding_by_handle.clear()
            self.cv.notify_all()

    def acquire(self, acl_packet, stop_event):
        handle = struct.unpack_from("<H", acl_packet)[0] & 0x0FFF
        blocked_logged = False
        with self.cv:
            kind = self.handles.get(handle, "br")
            data_len = struct.unpack_from("<H", acl_packet, 2)[0]
            packet_limit = self.packet_limits[kind]
            if packet_limit is not None and data_len > packet_limit:
                logger.error("Dropping ACL handle=0x%04X: %d-byte data exceeds controller limit %d",
                             handle, data_len, packet_limit)
                raise AclOversize()
            while True:
                if stop_event.is_set() or _process_stop.is_set():
                    return False
                limit = self.limits[kind]
                if limit is None or self.outstanding[kind] < limit:
                    if blocked_logged:
                        logger.info("ACL TX resumed after controller credit returned")
                    self.outstanding[kind] += 1
                    self.outstanding_by_handle[handle] = self.outstanding_by_handle.get(handle, 0) + 1
                    return True
                if not blocked_logged:
                    logger.info("ACL TX paused: %s controller credits exhausted (%d/%d), handle=0x%04X",
                                kind, self.outstanding[kind], limit, handle)
                    blocked_logged = True
                self.cv.wait(0.05)


_acl_pacer = AclPacer()


class IoCancelled(Exception):
    pass


def trigger_process_shutdown():
    _process_stop.set()
    if _process_stop_handle:
        kernel32.SetEvent(_process_stop_handle)
    with _session_handle_lock:
        ev = _active_session_event
        sh = _active_session_handle
        conn = _active_conn
        handles = list(_driver_handles)
    if ev is not None:
        ev.set()
    if sh is not None:
        kernel32.SetEvent(sh)
    if conn is not None:
        try:
            conn.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
    for h in handles:
        kernel32.CancelIoEx(h, None)


def is_admin():
    try:
        return bool(ctypes.windll.shell32.IsUserAnAdmin())
    except Exception:
        return False


def open_bridge(access):
    handle = kernel32.CreateFileW(DEVICE, access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  None, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, None)
    if handle is None or handle == INVALID_HANDLE_VALUE:
        err = ctypes.get_last_error()
        if err == 2:
            logger.error("Driver device not found. Did you install the package from driver/pkg?")
        elif err == 5:
            logger.error("Access denied. Run this bridge from an Administrator PowerShell.")
        raise ctypes.WinError(err)
    return handle


def ioctl(handle, code, in_bytes=b"", out_size=4096, session_handle=None):
    in_buf = ctypes.create_string_buffer(in_bytes, len(in_bytes)) if in_bytes else None
    out_buf = ctypes.create_string_buffer(out_size) if out_size else None
    returned = wintypes.DWORD(0)
    event = kernel32.CreateEventW(None, True, False, None)
    if not event:
        raise ctypes.WinError(ctypes.get_last_error())
    overlapped = OVERLAPPED()
    overlapped.hEvent = event
    ok = kernel32.DeviceIoControl(handle, code, in_buf, len(in_bytes), out_buf,
                                  out_size, ctypes.byref(returned), ctypes.byref(overlapped))
    try:
        if not ok:
            err = ctypes.get_last_error()
            if err != ERROR_IO_PENDING:
                raise ctypes.WinError(err)

            wait_handles = [wintypes.HANDLE(_process_stop_handle)]
            if session_handle is not None:
                wait_handles.append(wintypes.HANDLE(session_handle))
            wait_handles.append(wintypes.HANDLE(event))
            handle_array = (wintypes.HANDLE * len(wait_handles))(*wait_handles)
            result = kernel32.WaitForMultipleObjects(len(wait_handles), handle_array, False, INFINITE)
            event_index = len(wait_handles) - 1
            if result == WAIT_FAILED:
                raise ctypes.WinError(ctypes.get_last_error())
            if result != WAIT_OBJECT_0 + event_index:
                kernel32.CancelIoEx(handle, ctypes.byref(overlapped))
                kernel32.WaitForSingleObject(event, INFINITE)
                if not kernel32.GetOverlappedResult(handle, ctypes.byref(overlapped),
                                                    ctypes.byref(returned), False):
                    err = ctypes.get_last_error()
                    if err in (ERROR_OPERATION_ABORTED, 1168):
                        raise IoCancelled()
                    raise ctypes.WinError(err)
        if not kernel32.GetOverlappedResult(handle, ctypes.byref(overlapped),
                                           ctypes.byref(returned), False):
            err = ctypes.get_last_error()
            if err == ERROR_OPERATION_ABORTED:
                raise IoCancelled()
            raise ctypes.WinError(err)
        return out_buf.raw[:returned.value] if out_buf else b""
    finally:
        kernel32.CloseHandle(event)


def write_with_retry(h_write, ctx, session_handle, stop_event, timeout=2.0):
    deadline = time.monotonic() + timeout
    while True:
        try:
            ioctl(h_write, IOCTL_VBTH_BRIDGE_WRITE, ctx, out_size=0,
                  session_handle=session_handle)
            return
        except IoCancelled:
            raise
        except OSError as e:
            if getattr(e, "winerror", None) == 21 and time.monotonic() < deadline:
                if stop_event.wait(0.002) or _process_stop.is_set():
                    raise IoCancelled()
                continue
            raise


def recv_exact(sock, count, stop_event):
    data = bytearray()
    while len(data) < count:
        if stop_event.is_set() or _process_stop.is_set():
            raise IoCancelled()
        readable, _, _ = select.select([sock], [], [], 0.05)
        if not readable:
            continue
        try:
            part = sock.recv(count - len(data))
        except (BlockingIOError, InterruptedError):
            continue
        if not part:
            raise ConnectionError("Phone disconnected")
        data.extend(part)
    return bytes(data)


def send_all(sock, data, stop_event):
    offset = 0
    while offset < len(data):
        if stop_event.is_set() or _process_stop.is_set():
            raise IoCancelled()
        _, writable, _ = select.select([], [sock], [], 0.05)
        if not writable:
            continue
        try:
            sent = sock.send(data[offset:])
        except (BlockingIOError, InterruptedError):
            continue
        if sent <= 0:
            raise ConnectionError("Phone socket closed during send")
        offset += sent


def request_session_stop(stop_event, session_handle, conn=None):
    stop_event.set()
    if session_handle:
        kernel32.SetEvent(session_handle)
    if conn is not None:
        try:
            conn.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass


def format_bd_addr(raw):
    return ":".join(f"{byte:02X}" for byte in reversed(raw))


def ad_name(data):
    offset = 0
    while offset < len(data):
        field_len = data[offset]
        if field_len == 0:
            break
        end = offset + 1 + field_len
        if end > len(data) or field_len < 1:
            break
        field_type = data[offset + 1]
        if field_type in (0x08, 0x09):
            return data[offset + 2:end].decode("utf-8", errors="replace")
        offset = end
    return None


def log_hci_event(payload):
    if not payload:
        logger.info("Phone HCI event with empty payload")
        return
    event_code = payload[0]
    if event_code == 0x0E and len(payload) >= 5:
        opcode = struct.unpack_from("<H", payload, 3)[0]
        status = payload[5] if len(payload) >= 6 else None
        level = logging.ERROR if status not in (None, 0) else logging.INFO
        logger.log(level, "Phone Command Complete opcode=0x%04X status=%s",
                   opcode, "n/a" if status is None else f"0x{status:02X}")
        if status == 0 and opcode == 0x1009 and len(payload) >= 12:
            active_mac = format_bd_addr(payload[6:12])
            logger.info("Controller active BD_ADDR: %s", active_mac)
            if _expected_mac != ZERO_MAC:
                want_mac = format_mac_be(_expected_mac)
                if active_mac != want_mac:
                    logger.error("BD_ADDR mismatch! Requested %s but controller reported %s",
                                 want_mac, active_mac)
        elif status == 0 and opcode == 0x1005 and len(payload) >= 11:
            # Read Buffer Size return: status(1) acl_len(2) sco_len(1) total_acl(2)
            acl_len = struct.unpack_from("<H", payload, 6)[0]
            acl_slots = struct.unpack_from("<H", payload, 9)[0]
            logger.info("Controller BR/EDR ACL buffers: packet_data=%d bytes slots=%d",
                        acl_len, acl_slots)
            _acl_pacer.set_buffers("br", acl_len, acl_slots)
            if acl_len + 4 > MAX_ACL_PACKET:
                logger.error("Controller ACL frame (%d bytes incl header) exceeds BTHX MaxAclTransferInSize=%d",
                             acl_len + 4, MAX_ACL_PACKET)
        elif status == 0 and opcode == 0x2002 and len(payload) >= 9:
            acl_len = struct.unpack_from("<H", payload, 6)[0]
            acl_slots = payload[8]
            logger.info("Controller LE ACL buffers: packet_data=%d bytes slots=%d",
                        acl_len, acl_slots)
            _acl_pacer.set_buffers("le", acl_len, acl_slots)
            if acl_len + 4 > MAX_ACL_PACKET:
                logger.error("Controller LE ACL frame (%d bytes incl header) exceeds BTHX MaxAclTransferInSize=%d",
                             acl_len + 4, MAX_ACL_PACKET)
        return
    if event_code == 0x0F and len(payload) >= 6:
        status = payload[2]
        opcode = struct.unpack_from("<H", payload, 4)[0]
        logger.log(logging.ERROR if status else logging.INFO,
                   "Phone Command Status opcode=0x%04X status=0x%02X", opcode, status)
        return
    if event_code == 0x03 and len(payload) >= 11:
        status = payload[2]
        handle = struct.unpack_from("<H", payload, 3)[0] & 0x0FFF
        address = format_bd_addr(payload[5:11])
        if status == 0:
            _acl_pacer.connected(handle, "br")
        logger.log(logging.ERROR if status else logging.INFO,
                   "Classic Connection Complete status=0x%02X address=%s", status, address)
        return
    if event_code == 0x05 and len(payload) >= 5:
        handle = struct.unpack_from("<H", payload, 3)[0] & 0x0FFF
        _acl_pacer.disconnected(handle)
        logger.log(logging.ERROR if payload[2] else logging.INFO,
                   "Disconnection Complete handle=0x%04X status=0x%02X", handle, payload[2])
        return
    if event_code == 0x13 and len(payload) >= 3:
        count = payload[2]
        offset = 3
        for _ in range(count):
            if offset + 4 > len(payload):
                logger.error("Malformed Number Of Completed Packets event")
                break
            handle, completed = struct.unpack_from("<HH", payload, offset)
            _acl_pacer.completed(handle & 0x0FFF, completed)
            offset += 4
        return
    if event_code == 0x04 and len(payload) >= 12:
        address = format_bd_addr(payload[2:8])
        link_type = payload[11]
        logger.info("Classic Connection Request address=%s link_type=0x%02X", address, link_type)
        return
    if event_code == 0x16 and len(payload) >= 8:
        logger.info("PIN Code Request address=%s", format_bd_addr(payload[2:8]))
        return
    if event_code == 0x33 and len(payload) >= 12:
        address = format_bd_addr(payload[2:8])
        numeric_value = struct.unpack_from("<I", payload, 8)[0]
        logger.info("User Confirmation Request address=%s numeric_value=%06d",
                    address, numeric_value)
        return
    if event_code == 0x3E and len(payload) >= 3:
        subevent = payload[2]
        logger.info("Phone LE Meta Event subevent 0x%02X", subevent)
        if subevent in (0x01, 0x0A) and len(payload) >= 6:
            status = payload[3]
            handle = struct.unpack_from("<H", payload, 4)[0] & 0x0FFF
            logger.log(logging.ERROR if status else logging.INFO,
                       "LE Connection Complete status=0x%02X handle=0x%04X",
                       status, handle)
            if status == 0:
                _acl_pacer.connected(handle, "le")

        if subevent == 0x02 and len(payload) >= 4:
            count = payload[3]
            offset = 4
            for _ in range(count):
                if offset + 9 > len(payload):
                    logger.warning("Truncated LE advertising report (%d bytes)", len(payload))
                    break
                event_type = payload[offset]
                address_type = payload[offset + 1]
                address = format_bd_addr(payload[offset + 2:offset + 8])
                data_len = payload[offset + 8]
                offset += 9
                if offset + data_len + 1 > len(payload):
                    logger.warning("Truncated LE advertising data for %s", address)
                    break
                data = payload[offset:offset + data_len]
                rssi = struct.unpack_from("b", payload, offset + data_len)[0]
                offset += data_len + 1
                name = ad_name(data)
                logger.info(
                    "LE device %s addr_type=%d event_type=%d RSSI=%d dBm name=%r",
                    address, address_type, event_type, rssi, name,
                )

        elif subevent == 0x0D and len(payload) >= 4:
            count = payload[3]
            offset = 4
            for _ in range(count):
                if offset + 24 > len(payload):
                    logger.warning("Truncated LE extended advertising report (%d bytes)", len(payload))
                    break
                event_type = struct.unpack_from("<H", payload, offset)[0]
                address_type = payload[offset + 2]
                address = format_bd_addr(payload[offset + 3:offset + 9])
                rssi = struct.unpack_from("b", payload, offset + 13)[0]
                data_len = payload[offset + 23]
                offset += 24
                if offset + data_len > len(payload):
                    logger.warning("Truncated extended advertising data for %s", address)
                    break
                name = ad_name(payload[offset:offset + data_len])
                offset += data_len
                logger.info(
                    "LE extended device %s addr_type=%d event_type=0x%04X RSSI=%d dBm name=%r",
                    address, address_type, event_type, rssi, name,
                )
        return

    if event_code in (0x02, 0x22) and len(payload) >= 3:
        count = payload[2]
        entry_size = 13 if event_code == 0x02 else 14
        offset = 3
        for _ in range(count):
            if offset + entry_size > len(payload):
                logger.warning("Truncated classic inquiry result (%d bytes)", len(payload))
                break
            address = format_bd_addr(payload[offset:offset + 6])
            if event_code == 0x02:
                device_class = payload[offset + 8:offset + 11]
                rssi = None
            else:
                device_class = payload[offset + 8:offset + 11]
                rssi = struct.unpack_from("b", payload, offset + 13)[0]
            logger.info("Classic inquiry device %s class=%s RSSI=%s",
                        address, device_class[::-1].hex(":"), rssi)
            offset += entry_size
        return

    if event_code == 0x07 and len(payload) >= 9:
        status = payload[2]
        address = format_bd_addr(payload[3:9])
        name = payload[9:].split(b"\0", 1)[0].decode("utf-8", errors="replace")
        logger.log(logging.ERROR if status else logging.INFO,
                   "Remote name complete status=0x%02X %s name=%r", status, address, name)
        return

    logger.info("Phone HCI event 0x%02X (%d parameter bytes)", event_code, len(payload) - 2)


def win_to_phone(h_read, conn, stop_event, session_handle):
    logger.info("Started Driver -> TCP thread")
    try:
        while not stop_event.is_set() and not _process_stop.is_set():
            try:
                raw = ioctl(h_read, IOCTL_VBTH_BRIDGE_READ, out_size=BRIDGE_READ_SIZE,
                            session_handle=session_handle)
                if len(raw) < 5:
                    raise ValueError("Driver returned a truncated bridge frame")

                data_len, pkt_type = struct.unpack_from("<IB", raw)
                if len(raw) != 5 + data_len:
                    raise ValueError("Driver frame length does not match its header")
                payload = raw[5:5 + data_len]

                if pkt_type not in (0x01, 0x02):
                    logger.error("Unexpected HCI write packet type %d", pkt_type)
                    break
                if pkt_type == 0x01 and (len(payload) < 3 or len(payload) != 3 + payload[2]):
                    raise ValueError("Malformed HCI command from driver")
                if pkt_type == 0x02 and (len(payload) < 4 or
                        len(payload) != 4 + struct.unpack_from("<H", payload, 2)[0]):
                    raise ValueError("Malformed HCI ACL packet from driver")
                if pkt_type == 0x02 and len(payload) > MAX_ACL_PACKET:
                    logger.error("Dropping invalid outbound ACL frame: %d bytes (BTHX limit %d)",
                                 len(payload), MAX_ACL_PACKET)
                    continue
                h4_type = pkt_type

                if h4_type == 0x01 and len(payload) >= 3:
                    opcode = struct.unpack_from("<H", payload)[0]
                    logger.info("Windows HCI command 0x%04X -> phone", opcode)
                    if opcode == 0x0C03:
                        _acl_pacer.reset()
                elif h4_type == 0x02:
                    acl_handle = struct.unpack_from("<H", payload)[0] & 0x0FFF
                    logger.info("Windows HCI ACL packet -> phone handle=0x%04X (%d bytes)",
                                acl_handle, len(payload) - 4)
                    try:
                        if not _acl_pacer.acquire(payload, stop_event):
                            raise IoCancelled()
                    except AclOversize:
                        continue

                send_all(conn, bytes((h4_type,)) + payload, stop_event)
                if h4_type == 0x02:
                    stop_event.wait(0.003)
            except IoCancelled:
                break
            except Exception as e:
                if not stop_event.is_set() and not _process_stop.is_set():
                    logger.error("Driver -> TCP stopped: %s", e)
                break
    finally:
        request_session_stop(stop_event, session_handle, conn)


def phone_to_win(h_write, conn, stop_event, session_handle):
    logger.info("Started TCP -> Driver thread")
    try:
        while not stop_event.is_set() and not _process_stop.is_set():
            try:
                pkt_type = recv_exact(conn, 1, stop_event)[0]
                payload = b""

                if pkt_type == 0x04:
                    hdr = recv_exact(conn, 2, stop_event)
                    payload = hdr + recv_exact(conn, hdr[1], stop_event)
                    bthx_type = pkt_type
                    try:
                        log_hci_event(payload)
                    except Exception:
                        logger.exception("Failed to parse phone HCI event (session kept)")
                elif pkt_type == 0x02:
                    hdr = recv_exact(conn, 4, stop_event)
                    payload = hdr + recv_exact(conn, struct.unpack_from("<H", hdr, 2)[0], stop_event)
                    bthx_type = pkt_type
                    acl_handle = struct.unpack_from("<H", payload)[0] & 0x0FFF
                    logger.info("Phone HCI ACL packet -> Windows handle=0x%04X (%d bytes)",
                                acl_handle, len(payload) - 4)
                else:
                    logger.warning(f"Unknown H4 packet type 0x{pkt_type:02x}")
                    break

                expected = 2 + payload[1] if pkt_type == 0x04 else \
                    4 + struct.unpack_from("<H", payload, 2)[0]
                if len(payload) != expected:
                    raise ValueError("Malformed HCI event/ACL frame from phone")
                if pkt_type == 0x02 and len(payload) > MAX_ACL_PACKET:
                    logger.error("Dropping oversized inbound ACL frame: %d bytes (BTHX limit %d)",
                                 len(payload), MAX_ACL_PACKET)
                    continue

                ctx = struct.pack("<IB", len(payload), bthx_type) + payload
                write_with_retry(h_write, ctx, session_handle, stop_event)
            except IoCancelled:
                break
            except Exception as e:
                if not stop_event.is_set() and not _process_stop.is_set():
                    logger.error("TCP -> Driver stopped: %s", e)
                break
    finally:
        request_session_stop(stop_event, session_handle, conn)


def run_session(h_read, h_write, conn, peer_label, custom_mac, send_handshake):
    global _active_session_handle, _active_session_event, _active_conn, _expected_mac
    logger.info("Phone connected (%s)", peer_label)
    stop_event = threading.Event()
    session_handle = kernel32.CreateEventW(None, True, False, None)
    if not session_handle:
        conn.close()
        raise ctypes.WinError(ctypes.get_last_error())

    with _session_handle_lock:
        _active_session_handle = session_handle
        _active_session_event = stop_event
        _active_conn = conn

    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    conn.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
    conn.settimeout(5.0)

    # TODO(security): run X25519+PSK handshake here before enabling the radio.
    _expected_mac = custom_mac if send_handshake else ZERO_MAC
    if send_handshake:
        try:
            conn.sendall(HANDSHAKE_MAGIC + custom_mac)
            if custom_mac == ZERO_MAC:
                logger.info("Sent MAC handshake: controller default")
            else:
                logger.info("Sent MAC handshake: %s", format_mac_be(custom_mac))
        except OSError as e:
            logger.error("Failed to send MAC handshake: %s", e)
            conn.close()
            with _session_handle_lock:
                _active_session_handle = None
                _active_session_event = None
                _active_conn = None
            kernel32.CloseHandle(session_handle)
            return

    conn.setblocking(False)
    try:
        ioctl(h_write, IOCTL_VBTH_BRIDGE_ENABLE_RADIO, struct.pack("<I", 1),
              out_size=0, session_handle=session_handle)
    except Exception as e:
        if not isinstance(e, IoCancelled):
            logger.error("Failed to activate the virtual Bluetooth radio: %s", e)
        conn.close()
        with _session_handle_lock:
            _active_session_handle = None
            _active_session_event = None
            _active_conn = None
        kernel32.CloseHandle(session_handle)
        return

    t1 = threading.Thread(target=win_to_phone,
                          args=(h_read, conn, stop_event, session_handle), daemon=True)
    t2 = threading.Thread(target=phone_to_win,
                          args=(h_write, conn, stop_event, session_handle), daemon=True)
    t1.start()
    t2.start()

    while not stop_event.wait(0.05) and not _process_stop.is_set():
        pass

    logger.info("Phone disconnected. Cleaning up session...")
    request_session_stop(stop_event, session_handle, conn)
    for handle in (h_read, h_write):
        if not kernel32.CancelIoEx(handle, None):
            cancel_error = ctypes.get_last_error()
            if cancel_error not in (0, 1168):
                logger.warning("CancelIoEx failed (WinError %d)", cancel_error)

    try:
        conn.close()
    except OSError:
        pass

    join_deadline = time.monotonic() + 2.0
    for worker in (t1, t2):
        worker.join(max(0.0, join_deadline - time.monotonic()))
    workers_stopped = not t1.is_alive() and not t2.is_alive()

    _acl_pacer.reset()
    if not workers_stopped:
        logger.critical("Bridge workers did not stop within 2.0 s; exiting to release driver handles")
        trigger_process_shutdown()
    elif not _process_stop.is_set():
        try:
            ioctl(h_write, IOCTL_VBTH_BRIDGE_ENABLE_RADIO,
                  struct.pack("<I", 0), out_size=0)
        except Exception as e:
            logger.warning("Failed to disable virtual radio during disconnect: %s", e)

    with _session_handle_lock:
        _active_session_handle = None
        _active_session_event = None
        _active_conn = None
    _expected_mac = ZERO_MAC
    if workers_stopped:
        kernel32.CloseHandle(session_handle)


def main():
    global _process_stop_handle, _ctrl_handler_ref

    parser = argparse.ArgumentParser(description="VirtualBth Windows TCP Bridge")
    parser.add_argument("--connect", "-c", metavar="PHONE_IP",
                        help="Connect out to phone bt_bridge IP instead of listening on :9000")
    parser.add_argument("--port", "-p", type=int, default=LISTEN_PORT,
                        help="TCP port (default: 9000)")
    parser.add_argument("--mac", "-m", metavar="BD_ADDR",
                        help="Custom BD_ADDR (XX:XX:XX:XX:XX:XX), 'generate', or 'none'")
    args = parser.parse_args()

    try:
        custom_mac = resolve_custom_mac(args.mac)
    except ValueError as e:
        logger.error("Invalid --mac configuration: %s", e)
        sys.exit(2)

    if custom_mac == ZERO_MAC:
        logger.info("Virtual adapter BD_ADDR: controller default")
    else:
        logger.info("Virtual adapter BD_ADDR: %s", format_mac_be(custom_mac))

    if not args.connect and custom_mac != ZERO_MAC:
        logger.warning("Listen mode: BD_ADDR handshake NOT sent. bt_bridge.c on the phone "
                       "requires -c (outbound mode) to apply a custom BD_ADDR.")

    if not is_admin():
        logger.warning("Not running as Administrator: opening the driver will probably fail.")

    _process_stop_handle = kernel32.CreateEventW(None, True, False, None)
    if not _process_stop_handle:
        raise ctypes.WinError(ctypes.get_last_error())

    def on_signal(signum, frame):
        del signum, frame
        trigger_process_shutdown()

    def on_console_ctrl(ctrl_type):
        if ctrl_type in (0, 1, 2):  # CTRL_C_EVENT, CTRL_BREAK_EVENT, CTRL_CLOSE_EVENT
            trigger_process_shutdown()
            return ctrl_type != 2
        return False

    signal.signal(signal.SIGINT, on_signal)
    if hasattr(signal, "SIGBREAK"):
        signal.signal(signal.SIGBREAK, on_signal)
    _ctrl_handler_ref = PHANDLER_ROUTINE(on_console_ctrl)
    kernel32.SetConsoleCtrlHandler(_ctrl_handler_ref, True)

    try:
        h_read = open_bridge(GENERIC_READ)
        h_write = open_bridge(GENERIC_WRITE)
    except Exception as e:
        logger.error(f"Failed to open driver: {e}")
        sys.exit(1)

    with _session_handle_lock:
        _driver_handles[:] = [h_read, h_write]

    server = None
    try:
        if args.connect:
            logger.info("Bridge active (outbound mode -> %s:%d)", args.connect, args.port)
            while not _process_stop.is_set():
                sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                sock.settimeout(1.0)
                try:
                    sock.connect((args.connect, args.port))
                except OSError:
                    sock.close()
                    _process_stop.wait(1.0)
                    continue
                run_session(h_read, h_write, sock, f"{args.connect}:{args.port}",
                            custom_mac, send_handshake=True)
                if not _process_stop.is_set():
                    logger.info("Reconnecting to %s:%d in 1s...", args.connect, args.port)
                    _process_stop.wait(1.0)
        else:
            logger.info("Bridge active. Listening on %s:%d", LISTEN_HOST, args.port)
            server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            server.bind((LISTEN_HOST, args.port))
            server.listen(1)
            server.settimeout(0.05)

            while not _process_stop.is_set():
                try:
                    conn, addr = server.accept()
                except socket.timeout:
                    continue
                run_session(h_read, h_write, conn, f"{addr[0]}:{addr[1]}",
                            custom_mac, send_handshake=False)
                if not _process_stop.is_set():
                    logger.info("Ready for next phone connection.")
    except KeyboardInterrupt:
        pass
    finally:
        logger.info("Shutting down...")
        trigger_process_shutdown()
        for handle in (h_read, h_write):
            kernel32.CancelIoEx(handle, None)
        with _session_handle_lock:
            _driver_handles.clear()
        kernel32.CloseHandle(h_read)
        kernel32.CloseHandle(h_write)
        if server is not None:
            server.close()
        kernel32.CloseHandle(_process_stop_handle)


if __name__ == "__main__":
    main()