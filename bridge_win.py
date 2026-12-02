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


def win_to_phone(h_read, conn, stop_event):
    logger.info("Started Windows -> Phone thread")
    try:
        while not stop_event.is_set():
            try:
                # This IOCTL blocks in the driver until a packet is available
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

                # BTHX packet types are enum values (command=0, ACL=1),
                # while the phone UART uses H4 type bytes (command=1, ACL=2).
                h4_type = {0: 0x01, 1: 0x02}.get(pkt_type)
                if h4_type is None:
                    logger.error("Unexpected BTHX write packet type %d", pkt_type)
                    break

                if h4_type == 0x01 and len(payload) >= 3:
                    opcode = struct.unpack_from("<H", payload)[0]
                    logger.info("Windows HCI command 0x%04X -> phone", opcode)
                elif h4_type == 0x02:
                    logger.debug("Windows HCI ACL packet -> phone (%d bytes)", len(payload))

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
                    logger.info("Phone HCI event 0x%02X -> Windows", payload[0])
                elif pkt_type == 0x02:  # ACL
                    hdr = recv_exact(conn, 4)
                    payload = hdr + recv_exact(conn, struct.unpack_from("<H", hdr, 2)[0])
                    bthx_type = 1  # H4 ACL -> BTHX HciPacketAclData
                    logger.debug("Phone HCI ACL packet -> Windows (%d bytes)", len(payload))
                else:
                    logger.warning(f"Unknown H4 packet type 0x{pkt_type:02x}")
                    break

                # The driver API uses BTHX enum values, not the H4 byte.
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

            # Let the Windows-to-phone thread park a bridge READ before the
            # Bluetooth child is enumerated and Windows starts HCI traffic.
            time.sleep(0.1)
            try:
                ioctl(h_write, IOCTL_VBTH_BRIDGE_ENABLE_RADIO, struct.pack("<I", 1), out_size=0)
            except Exception as e:
                logger.error("Failed to activate the virtual Bluetooth radio: %s", e)
                stop_event.set()

            while not stop_event.wait(1):
                pass

            logger.info("Connection lost. Cleaning up...")
            # win_to_phone may be blocked in synchronous DeviceIoControl on
            # the driver's manual read queue. Cancel it before reusing h_read
            # for the next phone connection.
            if not kernel32.CancelIoEx(h_read, None):
                cancel_error = ctypes.get_last_error()
                if cancel_error not in (0, 1168):  # no pending request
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
