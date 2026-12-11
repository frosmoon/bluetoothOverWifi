# bluetoothOverWifi Wire Protocol

This is the source of truth for network framing and identity semantics across
Android, Windows, and Linux. Platform setup and verified combinations belong
in `README.md`; this document defines what implementations must exchange.

## Version status

- **Protocol v1 (implemented, transitional):** H4 stream, with an optional
  one-sided `BTMAC\x01` address preface. It has no capability negotiation or
  identity result response. See the sections below.
- **Protocol v2 (target, not implemented yet):** symmetric `BTHP` negotiation
  below. Do not claim full cross-platform interoperability or negotiated
  virtual identity until every applicable endpoint implements v2.

TCP connection direction is independent of protocol roles. Each endpoint
declares whether it is a **host** (sends HCI commands and receives events), a
**controller** (receives commands and emits events), or a **relay** (forwards
between a local HCI transport and TCP). A valid HCI session requires compatible
roles; two host-only endpoints cannot become a controller pair by reversing
which one calls `connect()`.

## Protocol v2 negotiation target

Both peers send a `HELLO` immediately after TCP connect. Each must receive the
other peer's `HELLO`, select a common major version and capabilities, and send
`HELLO_ACK` before H4 data starts. The procedure is symmetric, so either peer
may be the TCP listener. Incomplete, malformed, unsupported, or timed-out
negotiation closes the session without changing controller state.

### Message framing

All multibyte integers are unsigned little-endian.

| Field | Size | Meaning |
|---|---:|---|
| Magic | 4 | ASCII `BTHP` |
| Envelope version | 1 | Negotiation envelope version; `1` |
| Kind | 1 | `1` HELLO, `2` HELLO_ACK |
| Flags | 1 | Must be zero in version 2.0 |
| Payload length | 2 | Number of following payload bytes; maximum 1024 |
| Payload | variable | TLV sequence |

Each TLV is `type:u8`, `length:u8`, then `length` value bytes. Unknown TLVs are
ignored if optional; unknown critical TLVs (high bit set on type) fail
negotiation. Duplicate singleton TLVs fail negotiation.

### Required HELLO TLVs

| Type | Value | Meaning |
|---:|---|---|
| `0x01` | role `u8` | `1` host, `2` controller, `3` relay |
| `0x02` | minimum major `u8`, maximum major `u8`, maximum minor `u8` | Supported H4 protocol versions |
| `0x03` | H4 packet mask `u16`, max frame `u32` | Supported packet types and largest complete frame |
| `0x04` | identity mode `u8` | `0` passthrough, `1` request controller BD_ADDR |
| `0x05` | six bytes | Requested BD_ADDR in display order; required only for mode 1 |

Packet-mask bits are command `0x0001`, ACL `0x0002`, SCO `0x0004`, event
`0x0008`, and ISO `0x0010`. The selected session mask is the intersection of
both peers' masks. Packets outside it are protocol errors. `max frame` includes
the H4 type byte and must be at least 4; the selected maximum is the lower peer
limit.

### Required HELLO_ACK TLVs

| Type | Value | Meaning |
|---:|---|---|
| `0x11` | selected major `u8`, minor `u8` | Negotiated version |
| `0x12` | selected packet mask `u16`, max frame `u32` | Negotiated H4 limits |
| `0x13` | identity result `u8` | `0` passthrough, `1` programmed, `2` unsupported, `3` failed |
| `0x14` | six bytes | Actual controller BD_ADDR after programming; required for result 0 or 1 when known |

For identity mode 1, the controller endpoint may acknowledge `programmed` only
after its backend confirms that the controller's actual identity changed. It
must return `unsupported` or `failed` if it cannot do that. Rewriting only the
`HCI_Read_BD_ADDR` response is forbidden: reported identity must not diverge
from the on-air controller identity. The host may reject the session if the
identity result or returned address does not match its policy.

This identity field describes BR/EDR public BD_ADDR. LE random-address modes
are separate HCI procedures and are not implied by this request.

### Data phase, reconnect, and HCI support

After negotiation, each direction carries complete concatenated H4 frames with
no outer packet prefix. The frame type and HCI header determine packet length.
Implementations must handle TCP fragmentation/coalescing, short writes,
disconnect in either direction, and shutdown without leaking requests or
destroying a controller unless its backend requires teardown. Reconnect creates
a fresh protocol session and fresh capability/identity result.

Command, event, ACL, SCO, and ISO support is negotiated per session. A platform
must advertise only packet types its full local path can carry; for example,
the Windows driver path currently supports command, ACL, and event traffic,
not SCO/ISO. Backend and kernel limits constrain the frame maximum.

This section is the target specification. Version 2.0 framing and TLVs are not
yet implemented by the platform bridges.

## Current endpoint capability and compatibility matrix

This matrix describes the checked-in v1 implementations. Runtime evidence is
tracked in `docs/audit.md`; implementation presence alone is not hardware
verification.

| Endpoint | Bluetooth role | TCP roles | H4 types implemented in this path | Identity behavior |
|---|---|---|---|---|
| Android `bt_bridge` | Controller bridge | Listen or connect | Command, ACL, event; SCO depends on backend; ISO is not accepted by the Android stream parser | Listener accepts v1 BTMAC request; connect mode uses current controller address |
| Windows VirtualBth + Python | Host adapter | Listen or connect | Command, ACL, event; no SCO/ISO | Outbound v1 request; listener mode cannot request the controller address |
| Linux `/dev/vhci` client | Host adapter | Listen or connect | Command, ACL, SCO, ISO parsing | Outbound v1 request; listener mode uses peer/controller default |
| Linux physical `hciX` server | Physical controller relay | Listen or connect | Command, ACL, SCO, ISO | Listener consumes but cannot apply v1 BTMAC; outbound is plain H4 |
| Linux UART H4 bridge | HCI UART relay | Listen or connect | Raw H4 stream | Passthrough |

| Platform pair and endpoint roles | v1 connection directions | Status |
|---|---|---|
| Linux `/dev/vhci` host ↔ Linux physical controller | Both socket directions are implemented | This exact pairing is not separately identified as verified |
| Linux UART H4 ↔ Linux physical controller | Either side may listen | Linux server connecting to UART listener is recorded as verified; reverse socket direction is implemented but unverified |
| Linux host ↔ Android controller | Both directions are implemented | Unverified on target hardware; reverse direction has no v1 identity request |
| Windows host ↔ Linux physical controller | Both directions are implemented | Unverified; physical Linux controller retains its address |
| Windows host ↔ Android controller | Both directions are implemented | Windows outbound flow is hardware-verified; reverse flow is unverified and uses current controller identity |
| Android ↔ Android | Not available in this checkout | No Android host-adapter endpoint |
| Windows ↔ Windows | Not available in this checkout | No Windows controller endpoint |

“Both directions” means either machine may open the TCP connection. HCI
host/controller roles remain fixed by each endpoint. V2 is intended to
negotiate roles, H4 capabilities, limits, and identity outcome symmetrically;
it does not replace a missing host or controller backend.

## Protocol v1 reference

After session setup, TCP carries a byte stream of concatenated H4 packets with no outer length prefix. The H4 type and each packet's own header determine its length.

## Protocol v1: optional Bluetooth-address preface

The Windows outbound bridge and Linux `linux_bt_client --connect` can send a
12-byte preface before H4. Android connect mode does not send a preface in v1,
so that direction uses the controller's current address:

| Bytes | Meaning |
|---|---|
| `42 54 4D 41 43 01` | ASCII `BTMAC` followed by version `1` |
| 6 bytes | Requested Bluetooth address in display order; all zero means use the controller default |

The Android `bt_bridge` accepts this preface or a plain H4 stream. The Linux
physical-HCI server's listener mode also consumes the preface, but keeps the
physical adapter's address. A peer that does not send the preface uses the
controller's current address. The preface is not authentication and does not
encrypt the stream. Linux virtual-address mode requires both a peer that
understands this preface and a controller backend capable of applying the
address. `qcom-smd` contains controller-specific programming; support on other
backends depends on their firmware.

Plain-H4 TCP peers remain compatible with the preface-less path. Do not send
the preface to a listener that expects H4 immediately.

## Protocol v1: H4 Packets over TCP

| Direction | H4 Type | Following Bytes | Packet Length |
|---|---|---|---|
| Windows to phone | `0x01` command | opcode (2), parameter length (1), parameters | `4 + parameter_length` |
| Either direction | `0x02` ACL | handle/flags (2), data length (2), data | `5 + data_length` |
| Phone to Windows | `0x04` event | event code (1), parameter length (1), parameters | `3 + parameter_length` |

Multibyte HCI fields use little-endian byte order.

TCP reads may return partial packets, so each implementation reads the fixed header and then the declared body. Unsupported H4 types terminate the connection.

## Windows Driver Private IOCTL Payloads

The Python bridge and `driver/Driver.c` exchange a packed byte layout consisting of a 32-bit little-endian payload length, a one-byte HCI packet type, then the HCI packet bytes.

The payload excludes the H4 type byte. The type is `0x01` (command), `0x02` (ACL), or `0x04` (event), depending on direction.

These fields are not a network framing format; they are the driver's IOCTL input/output buffers.

The driver's BTHX read/write context uses the same `ULONG DataLen`, `UCHAR Type`, `Data[]` layout.

Keep structure sizes, IOCTL codes, and buffer bounds synchronized between the driver and Python bridge.

## Removed Legacy Serial Framing

The legacy serial/COM prototype used a two-byte big-endian length prefix around a complete H4 packet.

Its source files are not present in the current checkout. Do not assume that framing is compatible with the maintained bridge.
