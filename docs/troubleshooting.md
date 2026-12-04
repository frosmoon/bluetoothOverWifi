# Troubleshooting

## Windows does not expose the virtual radio

- Confirm `driver/pkg/VirtualBth.inf` and `driver/pkg/VirtualBth.sys` came from the same generated package directory and installation completed without an error.
- Verify Windows test-signing mode is enabled (`bcdedit /set testsigning on` + reboot) if Windows blocks the test-signed driver.
- Check Device Manager for the root `VirtualBth` bus device and the Bluetooth child. The Python bridge enables the child only after a phone TCP session starts.
- Inspect the output of `pc/bridge_win.py` for driver-open errors, failed IOCTLs, or a failed radio activation.

## Phone cannot connect

- Ensure Windows is listening on TCP 9000 and the phone uses the current PC IPv4 address.
- If `pc/start_bridge.ps1` reports multiple address candidates, rerun it with `-PhoneAddress` set to the PC address reachable from the phone.
- Check the Windows Firewall rule created by `pc/start_bridge.ps1` and the network's client isolation/firewall settings.
- Both bridge processes must be on a trusted network. The TCP stream has no authentication or encryption.

## Phone bridge fails before connecting

- Verify the executable matches the target ABI (32-bit ARM for the documented Huawei and J5 vendor libraries) and can load the vendor `.so` under `LD_LIBRARY_PATH`.
- Confirm Android Bluetooth was stopped before starting the bridge (`service call bluetooth_manager 8; killall -9 com.android.bluetooth`), so the vendor library has exclusive access to the UART or SMD channels.
- Firmware configuration has a callback wait (60s on Huawei, 5s on J5). Failure or timeout prevents clean controller startup.

## Connection works but discovery/pairing fails

- Read the HCI command/event logs from `pc/bridge_win.py`; controller command failures and ACL credit exhaustion are logged.
- Check the controller's advertised ACL buffer sizes against the driver's 4096-byte transfer limit.
- Discovery only works after host HCI initialization succeeds. This bridge does not implement SCO/audio packet forwarding.

## Linux tools

- `linux/linux_bt_client.c` uses `/dev/vhci` (`sudo modprobe hci_vhci`) and speaks the exact same raw H4-over-TCP framing as the Android bridges.
- For the Linux-to-Linux TCP pair (`linux_bt_server` + `linux_bt_uart`), inspect `linux/systemd/` for restart-on-disconnect service examples. Bind the listener to a Tailscale/VPN IPv4 address because the TCP stream has no built-in authentication.
