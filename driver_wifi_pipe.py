import ctypes
from ctypes import wintypes
import socket
import struct
import threading

GENERIC_READ = 0x80000000
GENERIC_WRITE = 0x40000000
OPEN_EXISTING = 3
FILE_FLAG_OVERLAPPED = 0x40000000

IOCTL_VBTH_BRIDGE_READ  = (0x8000 << 16) | (0 << 14) | (0x801 << 2) | 0
IOCTL_VBTH_BRIDGE_WRITE = (0x8000 << 16) | (0 << 14) | (0x802 << 2) | 0

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.CreateFileW.restype = wintypes.HANDLE
kernel32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                                 wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD,
                                 wintypes.HANDLE]
kernel32.DeviceIoControl.restype = wintypes.BOOL
kernel32.DeviceIoControl.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPVOID,
                                     wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD,
                                     ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]


def recv_exact(conn, size):
    data = bytearray()
    while len(data) < size:
        chunk = conn.recv(size - len(data))
        if not chunk:
            return None
        data.extend(chunk)
    return bytes(data)

def open_driver():
    handle = kernel32.CreateFileW(
        r"\\.\VirtualBthBridge",
        GENERIC_READ | GENERIC_WRITE,
        0, None, OPEN_EXISTING, 0, None
    )
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    return handle

def driver_to_wifi(handle, conn):
    # Driver transfer cap is 4096 bytes plus the 5-byte BTHX context header.
    out_buf = ctypes.create_string_buffer(4101)
    bytes_ret = wintypes.DWORD(0)
    while True:
        ok = kernel32.DeviceIoControl(
            handle, IOCTL_VBTH_BRIDGE_READ,
            None, 0,
            out_buf, len(out_buf),
            ctypes.byref(bytes_ret), None
        )
        if not ok:
            break
        # BTHX_HCI_READ_WRITE_CONTEXT: ULONG DataLen (4 bytes) + UCHAR Type (1 byte) + Data
        data_len, pkt_type = struct.unpack("<IB", out_buf.raw[:5])
        h4_frame = bytes([pkt_type]) + out_buf.raw[5:5 + data_len]
        conn.sendall(struct.pack("!H", len(h4_frame)) + h4_frame)

def wifi_to_driver(handle, conn):
    bytes_ret = wintypes.DWORD(0)
    while True:
        hdr = recv_exact(conn, 2)
        if hdr is None:
            break
        length = struct.unpack("!H", hdr)[0]
        if length < 1:
            break
        h4_frame = recv_exact(conn, length)
        if h4_frame is None:
            break

        pkt_type = h4_frame[0]
        payload = h4_frame[1:]
        in_buf = struct.pack("<IB", len(payload), pkt_type) + payload
        if not kernel32.DeviceIoControl(
            handle, IOCTL_VBTH_BRIDGE_WRITE,
            in_buf, len(in_buf),
            None, 0,
            ctypes.byref(bytes_ret), None
        ):
            raise ctypes.WinError(ctypes.get_last_error())

if __name__ == "__main__":
    drv = open_driver()
    print("[+] Connected to VirtualBth.sys kernel driver.")
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.bind(("0.0.0.0", 9000))
    srv.listen(1)
    print("[*] Waiting for Android 7.1 bridge on TCP 9000...")
    conn, addr = srv.accept()
    print(f"[+] Android connected: {addr}")
    threading.Thread(target=driver_to_wifi, args=(drv, conn), daemon=True).start()
    wifi_to_driver(drv, conn)
