import socket
import struct
import threading
import serial

SERIAL_PORT = "COM10"   # Bridge end (Windows apps connect to COM11)
BAUD_RATE = 115200
TCP_HOST = "0.0.0.0"
TCP_PORT = 9000


def recv_exact(sock: socket.socket, num_bytes: int) -> bytes | None:
    buf = bytearray()
    while len(buf) < num_bytes:
        chunk = sock.recv(num_bytes - len(buf))
        if not chunk:
            return None
        buf.extend(chunk)
    return bytes(buf)


def serial_to_tcp(ser: serial.Serial, conn: socket.socket, stop_event: threading.Event):
    try:
        while not stop_event.is_set():
            data = ser.read(ser.in_waiting or 1)
            if data:
                frame = struct.pack("!H", len(data)) + data
                conn.sendall(frame)
    except (OSError, serial.SerialException):
        stop_event.set()


def tcp_to_serial(ser: serial.Serial, conn: socket.socket, stop_event: threading.Event):
    try:
        while not stop_event.is_set():
            header = recv_exact(conn, 2)
            if not header:
                break
            length = struct.unpack("!H", header)[0]
            payload = recv_exact(conn, length)
            if not payload:
                break
            ser.write(payload)
            ser.flush()
    except (OSError, serial.SerialException):
        pass
    finally:
        stop_event.set()


def main():
    ser = serial.Serial(SERIAL_PORT, BAUD_RATE, timeout=0.1)
    print(f"[+] Opened virtual serial port {SERIAL_PORT} (connect your app to the paired port)")

    server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind((TCP_HOST, TCP_PORT))
    server.listen(1)
    print(f"[*] Listening for Android 7.1 bridge on {TCP_HOST}:{TCP_PORT}...")

    try:
        while True:
            conn, addr = server.accept()
            print(f"[+] Android phone connected from {addr[0]}:{addr[1]}")
            stop_event = threading.Event()

            t1 = threading.Thread(target=serial_to_tcp, args=(ser, conn, stop_event), daemon=True)
            t2 = threading.Thread(target=tcp_to_serial, args=(ser, conn, stop_event), daemon=True)
            t1.start()
            t2.start()

            t1.join()
            t2.join()
            conn.close()
            print("[-] Android phone disconnected. Waiting for reconnection...")
    finally:
        ser.close()
        server.close()


if __name__ == "__main__":
    main()