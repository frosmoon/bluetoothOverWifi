# Maintained HCI Bridge Protocol

This describes `android/bt_bridge.c` (+ `android/backend_*.c` plugins) ↔ `pc/bridge_win.py` ↔ `driver/Driver.c`.

TCP carries a byte stream of concatenated H4 packets with no outer length prefix. The H4 type and each packet's own header determine its length.

## H4 Packets over TCP

| Direction | H4 Type | Following Bytes | Packet Length |
|---|---|---|---|
| Windows to phone | `0x01` command | opcode (2), parameter length (1), parameters | `4 + parameter_length` |
| Either direction | `0x02` ACL | handle/flags (2), data length (2), data | `5 + data_length` |
| Phone to Windows | `0x04` event | event code (1), parameter length (1), parameters | `3 + parameter_length` |

Multibyte HCI fields use little-endian byte order.

TCP reads may return partial packets, so each implementation reads the fixed header and then the declared body. Unsupported H4 types terminate the connection.

## Driver Private IOCTL Payloads

The Python bridge and `driver/Driver.c` exchange a packed byte layout consisting of a 32-bit little-endian payload length, a one-byte HCI packet type, then the HCI packet bytes.

The payload excludes the H4 type byte. The type is `0x01` (command), `0x02` (ACL), or `0x04` (event), depending on direction.

These fields are not a network framing format; they are the driver's IOCTL input/output buffers.

The driver's BTHX read/write context uses the same `ULONG DataLen`, `UCHAR Type`, `Data[]` layout.

Keep structure sizes, IOCTL codes, and buffer bounds synchronized between the driver and Python bridge.

## Legacy Framing Is Different

The legacy serial/COM prototype used a two-byte big-endian length prefix around a complete H4 packet.

Its source files are not present in the current checkout. Do not assume that framing is compatible with the maintained bridge.
