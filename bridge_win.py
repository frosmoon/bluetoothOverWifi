import ctypes
from ctypes import wintypes
import socket
import struct
import threading

LISTEN_HOST = "0.0.0.0"
LISTEN_PORT = 9000

GENERIC_READ = 0x80000000
GENERIC_WRITE = 0x40000000
OPEN_EXISTING = 3

# CTL_CODE(0x8000, 0x801 / 0x802, METHOD_BUFFERED=0, FILE_ANY_ACCESS=0)
IOCTL_VBTH_BRIDGE_READ  = (0x8000 << 16) | (0x801 << 2)
IOCTL_VBTH_BRIDGE_WRITE = (0x8000 << 16) | (0x802 << 2)

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

def open_bridge():
    handle = kernel32.CreateFileW(
        r"\\.\VirtualBthBridge",
        GENERIC_READ | GENERIC_WRITE,
        0,
        None,
        OPEN_EXISTING,
        0,
        None,
    )
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    return handle

def ioctl(handle, code, in_bytes=b"", out_size=4096):
    in_buf = ctypes.create_string_buffer(in_bytes, len(in_bytes)) if in_bytes else None
    out_buf = ctypes.create_string_buffer(out_size) if out_size else None
    bytes_ret = wintypes.DWORD(0)
    ok = kernel32.DeviceIoControl(
        handle,
        code,
        in_buf,
        len(in_bytes),
        out_buf,
        out_size,
        ctypes.byref(bytes_ret),
        None,
    )
    if not ok:
        raise ctypes.WinError(ctypes.get_last_error())
    return out_buf.raw[:bytes_ret.value] if out_buf else b""

def read_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("Phone disconnected")
        buf.extend(chunk)
    return bytes(buf)

# Windows BthPort -> TCP -> Huawei UART
def win_to_phone(h_read, conn):
    while True:
        raw = ioctl(h_read, IOCTL_VBTH_BRIDGE_READ, out_size=4096)
        if len(raw) >= 5:
            data_len, pkt_type = struct.unpack("<IB", raw[:5])
            payload = raw[5:5 + data_len]
            conn.sendall(bytes([pkt_type]) + payload)

# Huawei UART -> TCP -> Windows BthPort
def phone_to_win(h_write, conn):
    while True:
        pkt_type = read_exact(conn, 1)[0]
        if pkt_type == 0x04:    # HCI Event: [evt_code, param_len] + params
            hdr = read_exact(conn, 2)
            payload = hdr + read_exact(conn, hdr[1])
        elif pkt_type == 0x02:  # HCI ACL: [handle(2), data_len(2)] + data
            hdr = read_exact(conn, 4)
            acl_len = struct.unpack("<H", hdr[2:4])[0]
            payload = hdr + read_exact(conn, acl_len)
        else:
            continue

        ctx = struct.pack("<IB", len(payload), pkt_type) + payload
        ioctl(h_write, IOCTL_VBTH_BRIDGE_WRITE, in_bytes=ctx, out_size=0)

if __name__ == "__main__":
    h_read = open_bridge()
    h_write = open_bridge()
    print("[+] Opened read/write handles to \\\\.\\VirtualBthBridge")

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((LISTEN_HOST, LISTEN_PORT))
    srv.listen(1)
    print(f"[+] Listening on {LISTEN_HOST}:{LISTEN_PORT} for Huawei phone...")

    while True:
        conn, addr = srv.accept()
        print(f"[+] Huawei phone connected from {addr[0]}:{addr[1]}")
        t1 = threading.Thread(target=win_to_phone, args=(h_read, conn), daemon=True)
        t2 = threading.Thread(target=phone_to_win, args=(h_write, conn), daemon=True)
        t1.start()
        t2.start()
        try:
            t2.join()
        except Exception as e:
            print(f"[!] Bridge error: {e}")
        finally:
            conn.close()
            print("[-] Phone disconnected, waiting for reconnect...")