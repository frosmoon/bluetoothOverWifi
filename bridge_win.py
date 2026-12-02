import ctypes
from ctypes import wintypes
import socket
import struct
import threading
import logging
import sys
import time

# Configure logging
logging.basicConfig(level=logging.INFO, format='%(asctime)s [%(levelname)s] %(message)s')
logger = logging.getLogger("Bridge")

LISTEN_HOST = "0.0.0.0"
LISTEN_PORT = 9000
DEVICE = r"\\.\VirtualBthBridge"

GENERIC_READ, GENERIC_WRITE = 0x80000000, 0x40000000
FILE_SHARE_READ, FILE_SHARE_WRITE = 1, 2
OPEN_EXISTING = 3

# IOCTLs from Driver.c
IOCTL_VBTH_BRIDGE_READ = (0x8000 << 16) | (0x801 << 2)
IOCTL_VBTH_BRIDGE_WRITE = (0x8000 << 16) | (0x802 << 2)
IOCTL_VBTH_BRIDGE_ENABLE_RADIO = (0x8000 << 16) | (0x803 << 2)

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

# Proper 64-bit signatures (without these, handles/errors get truncated/misread)
kernel32.CreateFileW.restype = wintypes.HANDLE
kernel32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                                 wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD,
                                 wintypes.HANDLE]
kernel32.DeviceIoControl.restype = wintypes.BOOL
kernel32.DeviceIoControl.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPVOID,
                                     wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD,
                                     ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]
kernel32.CloseHandle.restype = wintypes.BOOL
kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
kernel32.CancelIoEx.restype = wintypes.BOOL
kernel32.CancelIoEx.argtypes = [wintypes.HANDLE, wintypes.LPVOID]

INVALID_HANDLE_VALUE = wintypes.HANDLE(-1).value


def is_admin():
    try:
        return bool(ctypes.windll.shell32.IsUserAnAdmin())
    except Exception:
        return False


def open_bridge(access):
    handle = kernel32.CreateFileW(DEVICE, access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  None, OPEN_EXISTING, 0, None)
    if handle is None or handle == INVALID_HANDLE_VALUE:
        err = ctypes.get_last_error()
        if err == 2:
            logger.error("Driver device not found. Did you install VirtualBth.inf?")
        elif err == 5:
            logger.error("Access denied. Run this bridge from an Administrator PowerShell.")
        raise ctypes.WinError(err)
    return handle


def ioctl(handle, code, in_bytes=b"", out_size=4096):
    in_buf = ctypes.create_string_buffer(in_bytes, len(in_bytes)) if in_bytes else None
    out_buf = ctypes.create_string_buffer(out_size) if out_size else None
    returned = wintypes.DWORD(0)
    ok = kernel32.DeviceIoControl(handle, code, in_buf, len(in_bytes), out_buf,
                                  out_size, ctypes.byref(returned), None)
    if not ok:
        raise ctypes.WinError(ctypes.get_last_error())
    return out_buf.raw[:returned.value] if out_buf else b""


def write_with_retry(h_write, ctx, timeout=2.0):
    """BthPort may not have a READ pending yet (ERROR_NOT_READY): retry briefly instead of dropping the link."""
    deadline = time.monotonic() + timeout
    while True:
        try:
            ioctl(h_write, IOCTL_VBTH_BRIDGE_WRITE, ctx, out_size=0)
            return
        except OSError as e:
            if getattr(e, "winerror", None) == 21 and time.monotonic() < deadline:
                time.sleep(0.002)
                continue
            raise


def recv_exact(sock, count):
    data = bytearray()
    while len(data) < count:
        part = sock.recv(count - len(data))
        if not part:
            raise ConnectionError("Phone disconnected")
        data.extend(part)
    return bytes(data)


def format_bd_addr(raw):
    return ":".join(f"{byte:02X}" for byte in reversed(raw))


def ad_name(data):
    """Return a local name from Bluetooth advertising data, if present."""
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
    """Log discovery and pairing event contents."""
    if not payload:
        logger.info("Phone HCI event with empty payload")
        return

    event_code = payload[0]
    if event_code == 0x3E and len(payload) >= 3:
        subevent = payload[2]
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
                if name:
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
                if name:
                    logger.info(
                        "LE extended device %s addr_type=%d event_type=0x%04X RSSI=%d dBm name=%r",
                        address, address_type, event_type, rssi, name,
                    )
        elif subevent in (0x01, 0x0A) and len(payload) >= 12:
            status = payload[3]
            handle = struct.unpack_from("<H", payload, 4)[0]
            role = payload[6]
            addr_type = payload[7]
            address = format_bd_addr(payload[8:14])
            logger.info(
                "LE Connection Complete status=0x%02X handle=0x%04X role=%d peer=%s (type=%d)",
                status, handle, role, address, addr_type,
            )
        else:
            logger.info("Phone LE Meta Event subevent 0x%02X (%d bytes)", subevent, len(payload) - 2)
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
            device_class = payload[offset + 8:offset + 11]
            rssi = None if event_code == 0x02 else struct.unpack_from("b", payload, offset + 13)[0]
            logger.info("Classic inquiry device %s class=%s RSSI=%s",
                        address, device_class[::-1].hex(":"), rssi)
            offset += entry_size
        return

    if event_code == 0x07 and len(payload) >= 9:
        status = payload[2]
        address = format_bd_addr(payload[3:9])
        name = payload[9:].split(b"\0", 1)[0].decode("utf-8", errors="replace")
        logger.info("Remote name complete status=0x%02X %s name=%r", status, address, name)
        return

    if event_code == 0x04 and len(payload) >= 12:
        address = format_bd_addr(payload[2:8])
        link_type = payload[11]
        logger.info("Incoming Classic Connection Request from %s link_type=%d", address, link_type)
        return

    if event_code == 0x03 and len(payload) >= 13:
        status = payload[2]
        handle = struct.unpack_from("<H", payload, 3)[0]
        address = format_bd_addr(payload[5:11])
        logger.info("Classic Connection Complete status=0x%02X handle=0x%04X peer=%s", status, handle, address)
        return

    if event_code == 0x33 and len(payload) >= 12:
        address = format_bd_addr(payload[2:8])
        passkey = struct.unpack_from("<I", payload, 8)[0]
        logger.info("SSP User Confirmation Request for %s -> PIN %06d", address, passkey)
        return

    logger.info("Phone HCI event 0x%02X (%d parameter bytes)", event_code, len(payload) - 2)


def win_to_phone(h_read, conn, stop_event):
    logger.info("Started Windows -> Phone thread")
    try:
        while not stop_event.is_set():
            try:
                try:
                    raw = ioctl(h_read, IOCTL_VBTH_BRIDGE_READ)
                except Exception as e:
                    if not stop_event.is_set():
                        logger.error("Driver read failed: %s", e)
                    break
                if len(raw) < 5:
                    continue

                data_len, pkt_type = struct.unpack_from("<IB", raw)
                payload = raw[5:5 + data_len]

                # BTHX_HCI_PACKET_TYPE enum: Command=0, AclData=1
                # H4 UART framing bytes: Command=0x01, AclData=0x02
                h4_type = {0: 0x01, 1: 0x02}.get(pkt_type)
                if h4_type is None:
                    logger.error("Unexpected BTHX write packet type %d", pkt_type)
                    break

                if h4_type == 0x01 and len(payload) >= 3:
                    opcode = struct.unpack_from("<H", payload)[0]
                    logger.info("Windows HCI command 0x%04X -> phone", opcode)
                elif h4_type == 0x02:
                    logger.info("Windows HCI ACL packet -> phone (%d bytes)", len(payload))

                try:
                    conn.sendall(bytes((h4_type,)) + payload)
                except Exception as e:
                    if not stop_event.is_set():
                        logger.error("Phone socket send failed: %s", e)
                    break
            except Exception as e:
                if not stop_event.is_set():
                    logger.error(f"Error in win_to_phone: {e}")
                break
    finally:
        stop_event.set()


def phone_to_win(h_write, conn, stop_event):
    logger.info("Started Phone -> Windows thread")
    try:
        while not stop_event.is_set():
            try:
                pkt_type = recv_exact(conn, 1)[0]
                payload = b""

                if pkt_type == 0x04:  # H4 Event -> BTHX HciPacketEvent (2)
                    hdr = recv_exact(conn, 2)
                    payload = hdr + recv_exact(conn, hdr[1])
                    bthx_type = 2
                    log_hci_event(payload)
                elif pkt_type == 0x02:  # H4 ACL -> BTHX HciPacketAclData (1)
                    hdr = recv_exact(conn, 4)
                    payload = hdr + recv_exact(conn, struct.unpack_from("<H", hdr, 2)[0])
                    bthx_type = 1
                    logger.info("Phone HCI ACL packet -> Windows (%d bytes)", len(payload))
                else:
                    logger.warning(f"Unknown H4 packet type 0x{pkt_type:02x}")
                    break

                # BTHX_HCI_PACKET_TYPE enum: AclData=1, Event=2
                ctx = struct.pack("<IB", len(payload), bthx_type) + payload
                write_with_retry(h_write, ctx)
            except Exception as e:
                if not stop_event.is_set():
                    logger.error(f"Error in phone_to_win: {e}")
                break
    finally:
        stop_event.set()


def main():
    if not is_admin():
        logger.warning("Not running as Administrator: opening the driver will probably fail.")

    try:
        h_read = open_bridge(GENERIC_READ)
        h_write = open_bridge(GENERIC_WRITE)
    except Exception as e:
        logger.error(f"Failed to open driver: {e}")
        sys.exit(1)

    logger.info(f"Bridge active. Listening on {LISTEN_HOST}:{LISTEN_PORT}")
    server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind((LISTEN_HOST, LISTEN_PORT))
    server.listen(1)

    try:
        while True:
            conn, addr = server.accept()
            logger.info(f"Phone connected from {addr[0]}:{addr[1]}")
            stop_event = threading.Event()

            t1 = threading.Thread(target=win_to_phone, args=(h_read, conn, stop_event), daemon=True)
            t2 = threading.Thread(target=phone_to_win, args=(h_write, conn, stop_event), daemon=True)

            t1.start()
            t2.start()

            time.sleep(0.1)
            try:
                ioctl(h_write, IOCTL_VBTH_BRIDGE_ENABLE_RADIO, struct.pack("<I", 1), out_size=0)
            except Exception as e:
                logger.error("Failed to activate the virtual Bluetooth radio: %s", e)
                stop_event.set()

            while not stop_event.wait(1):
                pass

            logger.info("Connection lost. Cleaning up...")
            if not kernel32.CancelIoEx(h_read, None):
                cancel_error = ctypes.get_last_error()
                if cancel_error not in (0, 1168):
                    logger.debug("CancelIoEx returned WinError %d", cancel_error)
            try:
                conn.shutdown(socket.SHUT_RDWR)
            except Exception:
                pass
            conn.close()
            t1.join()
            t2.join()
            logger.info("Ready for next connection.")

    except KeyboardInterrupt:
        logger.info("Shutting down...")
    finally:
        kernel32.CloseHandle(h_read)
        kernel32.CloseHandle(h_write)
        server.close()


if __name__ == "__main__":
    main()