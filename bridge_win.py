"""Bridge BTHX sideband IOCTLs to H4 over TCP."""
import ctypes
from ctypes import wintypes
import socket
import struct
import threading

LISTEN_HOST = "0.0.0.0"
LISTEN_PORT = 9000
DEVICE = r"\\.\VirtualBthBridge"
GENERIC_READ, GENERIC_WRITE = 0x80000000, 0x40000000
FILE_SHARE_READ, FILE_SHARE_WRITE = 1, 2
OPEN_EXISTING = 3
IOCTL_VBTH_BRIDGE_READ = (0x8000 << 16) | (0x801 << 2)
IOCTL_VBTH_BRIDGE_WRITE = (0x8000 << 16) | (0x802 << 2)
INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                                  wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
kernel32.CreateFileW.restype = wintypes.HANDLE
kernel32.DeviceIoControl.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPVOID,
                                     wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD,
                                     ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]
kernel32.DeviceIoControl.restype = wintypes.BOOL
kernel32.CloseHandle.argtypes = [wintypes.HANDLE]


def open_bridge(access):
    handle = kernel32.CreateFileW(DEVICE, access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  None, OPEN_EXISTING, 0, None)
    if handle == INVALID_HANDLE_VALUE:
        raise ctypes.WinError(ctypes.get_last_error())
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


def recv_exact(sock, count):
    data = bytearray()
    while len(data) < count:
        part = sock.recv(count - len(data))
        if not part:
            raise ConnectionError("Phone disconnected")
        data.extend(part)
    return bytes(data)


def win_to_phone(h_read, conn):
    while True:
        raw = ioctl(h_read, IOCTL_VBTH_BRIDGE_READ)
        if len(raw) < 5:
            raise IOError(f"short BTHX context ({len(raw)} bytes)")
        data_len, pkt_type = struct.unpack_from("<IB", raw)
        if data_len > len(raw) - 5:
            raise IOError("BTHX DataLen exceeds returned buffer")
        if pkt_type not in (0x01, 0x02, 0x04):
            raise IOError(f"unsupported H4 packet type 0x{pkt_type:02x}")
        conn.sendall(bytes((pkt_type,)) + raw[5:5 + data_len])


def phone_to_win(h_write, conn):
    while True:
        pkt_type = recv_exact(conn, 1)[0]
        if pkt_type == 0x04:
            hdr = recv_exact(conn, 2)
            payload = hdr + recv_exact(conn, hdr[1])
        elif pkt_type == 0x02:
            hdr = recv_exact(conn, 4)
            payload = hdr + recv_exact(conn, struct.unpack_from("<H", hdr, 2)[0])
        elif pkt_type == 0x01:
            hdr = recv_exact(conn, 3)
            payload = hdr + recv_exact(conn, hdr[2])
        else:
            raise IOError(f"unsupported H4 packet type 0x{pkt_type:02x}")
        ioctl(h_write, IOCTL_VBTH_BRIDGE_WRITE,
              struct.pack("<IB", len(payload), pkt_type) + payload, out_size=0)


def main():
    # Independent handles prevent a pending blocking READ from occupying WRITE.
    h_read = open_bridge(GENERIC_READ)
    h_write = open_bridge(GENERIC_WRITE)
    print(f"[+] Opened separate bridge handles; listening on {LISTEN_HOST}:{LISTEN_PORT}", flush=True)
    server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind((LISTEN_HOST, LISTEN_PORT))
    server.listen(1)
    try:
        while True:
            conn, addr = server.accept()
            print(f"[+] Phone connected: {addr[0]}:{addr[1]}", flush=True)
            stop = threading.Event()

            def worker(fn, handle):
                try:
                    fn(handle, conn)
                except (OSError, ConnectionError) as exc:
                    if not stop.is_set():
                        print(f"[!] Connection ended: {exc}", flush=True)
                finally:
                    stop.set()
                    try:
                        conn.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass

            threads = [threading.Thread(target=worker, args=(win_to_phone, h_read), daemon=True),
                       threading.Thread(target=worker, args=(phone_to_win, h_write), daemon=True)]
            for thread in threads:
                thread.start()
            while not stop.wait(0.2):
                pass
            conn.close()
            for thread in threads:
                thread.join(timeout=1)
            print("[-] Waiting for phone reconnect", flush=True)
    finally:
        server.close()
        kernel32.CloseHandle(h_read)
        kernel32.CloseHandle(h_write)


if __name__ == "__main__":
    main()
