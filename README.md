# Bluetooth Over Wifi (Production-Ready)

This project allows you to use a rooted Android phone as a virtual Bluetooth adapter for your Windows PC over Wi-Fi or Ethernet.

## Features
- **No PC Bluetooth Hardware Required**: Uses your phone's Bluetooth controller.
- **Ethernet-to-Wifi Support**: Works as long as the PC and Phone can see each other on the network.
- **Minimal Setup**: Includes a script to install the driver without complex tools.

## Prerequisites
1.  **Windows PC**: Windows 10/11 with `Testsigning` enabled (for the unsigned driver).
    - Run in Admin PowerShell: `bcdedit /set testsigning on` and reboot.
2.  **Rooted Android Phone**: With Termux installed.
3.  **Visual Studio**: To build the `VirtualBth.sys` driver if you haven't already.

## Setup Instructions

### 1. Build and Install the Driver (PC)
1.  Open `VirtualBth.sln` in Visual Studio and build for `x64` (Release).
2.  Copy `VirtualBth.sys`, `VirtualBth.inf`, and `VirtualBth.cat` (if generated) to a folder.
3.  Open Admin PowerShell in that folder and run:
    ```powershell
    .\install_driver.ps1
    ```

### 2. Start the Windows Bridge (PC)
Run the bridge script. It will automatically add a firewall rule and show you your PC's IP.
```powershell
.\start_bridge.ps1
```

### 3. Start the Phone Server (Phone)
1.  Install dependencies in Termux:
    ```bash
    pkg install clang bluez make
    ```
2.  Compile the server:
    ```bash
    gcc phone_bridge.c -o phone_bridge -lbluetooth
    ```
3.  Stop the native Bluetooth stack (as root):
    ```bash
    sudo hciconfig hci0 down
    ```
4.  Run the bridge (use the IP shown in `start_bridge.ps1`):
    ```bash
    sudo ./phone_bridge <PC_IP> 9000
    ```

## Troubleshooting
- **Driver not loading**: Ensure `testsigning` is ON and you rebooted.
- **Connection failed**: Check if you can `ping <PC_IP>` from Termux.
- **HCI error**: Ensure `hciconfig hci0 down` was run as root on the phone before starting `phone_bridge`.
