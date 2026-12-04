# Troubleshooting

## Windows does not expose the virtual radio

- Confirm `driver/pkg/VirtualBth.inf` and `driver/pkg/VirtualBth.sys` came from the same generated package directory and installation completed without an error.
- Check Device Manager for the root `VirtualBth` bus device and the Bluetooth child. The Python bridge enables the child only after a phone TCP session starts.
- Inspect the output of `pc/bridge_win.py` for driver-open errors, failed IOCTLs, or a failed radio activation.
- The repository has not been built or run against Windows in this development environment; WDK build and target-machine checks are required.

## Phone cannot connect

- Ensure Windows is listening on TCP 9000 and the phone uses the current PC IPv4 address.
- If `pc/start_bridge.ps1` reports multiple address candidates, rerun it with `-PhoneAddress` set to the PC address reachable from the phone.
- Check the Windows Firewall rule created by `pc/start_bridge.ps1` and the network's client isolation/firewall settings.
- Both bridge processes must be on a trusted network. The TCP stream has no authentication or encryption.

## Phone bridge fails before connecting

- Verify the executable is 32-bit ARM for the documented Huawei library and that it can load the vendor library under the supplied `LD_LIBRARY_PATH`.
- Confirm Bluetooth was stopped before starting this standalone vendor-library client, so the vendor library can access its UART.
- Firmware configuration has a 60-second callback wait. Failure or timeout ends startup before TCP connection.

## Connection works but discovery/pairing fails

- Read the HCI command/event logs from `pc/bridge_win.py`; controller command failures and ACL credit exhaustion are logged.
- Check the controller's advertised ACL buffer sizes against the driver's 4096-byte transfer limit.
- Discovery only works after Windows HCI initialization succeeds. This bridge does not implement SCO/audio packet forwarding.

## Legacy Linux/serial tools

The Linux and virtual-COM files use different framing and platform assumptions. Use the maintained README path for the Windows/Huawei setup; consult source comments and the specific Linux environment before attempting the experimental tools.

For the Linux TCP pair, inspect `linux/systemd/` for restart-on-disconnect service examples. Bind the listener to its Tailscale IPv4 address and use Tailscale ACLs to limit peers. The TCP bridge has no built-in authentication.
