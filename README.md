# Bluetooth over Wi-Fi

This is an experimental Bluetooth HCI bridge. A rooted Android phone supplies the Bluetooth controller; Windows loads a KMDF bus driver and talks to the phone over TCP. The Windows radio child is created after the phone connects to the bridge.

## Windows

1. Install the Windows Driver Kit and Visual Studio C++ build tools.
2. In an Administrator PowerShell opened in this project, build and sign the driver package:

   ```powershell
   .\build_driver.ps1
   ```

3. Install or replace the driver from the generated package:

   ```powershell
   cd .\pkg
   .\install_driver.ps1
   cd ..
   ```

   Windows may request a restart after installing the test-signed driver. Restart before continuing if it does.
4. Start the PC bridge:

   ```powershell
   .\start_bridge.ps1
   ```

   It prints the PC address to use from the phone and listens on TCP port 9000.

## Rooted Android phone

The Huawei vendor library on this setup is 32-bit, so the bridge must also be built as 32-bit ARM. Termux's default `clang` targets the phone's 64-bit ABI. Install the Termux multilib sysroot, then explicitly target 32-bit ARM:

```sh
pkg install clang ndk-multilib file
clang --target=armv7a-linux-androideabi24 -O2 -fPIE -pie -Wall huawei_bt_bridge.c -ldl -o huawei_bt_bridge
file ./huawei_bt_bridge
```

With the Windows bridge running, restart Android Bluetooth and start the daemon as root, using the PC IP shown by `start_bridge.ps1`:

```sh
su -c "service call bluetooth_manager 8; killall -9 com.android.bluetooth 2>/dev/null; sleep 1; LD_LIBRARY_PATH=/vendor/lib:/vendor/lib/hw:/system/lib:/system/lib/hw ./huawei_bt_bridge PC_IP 9000"
```

The phone bridge opens the Huawei vendor Bluetooth library/UART, loads controller firmware, then connects to Windows. Once connected, Windows should enumerate the virtual radio and begin HCI initialization. Pairing and discovery only work after that initialization succeeds.

## Known limits

- This is experimental and currently targeted at a rooted Huawei phone with the expected HiSilicon vendor library and UART.
- The driver has not been built or run on Windows in this development environment. The actual Windows WDK build and Device Manager status are required to validate it.
- `pc.py` and `driver_wifi_pipe.py` are an older serial-port bridge using a different length-prefixed protocol; they are not used by this setup.
