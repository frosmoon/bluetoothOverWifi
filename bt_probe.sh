cat << 'EOF' > bt_probe.sh
#!/system/bin/sh
# Run on a rooted Android device (Termux or adb shell) to dump BT HAL details for porting.

if [ "$(id -u)" -ne 0 ]; then
    exec su -c "sh \"$0\""
fi

echo "=== DEVICE & SOC ==="
for p in ro.product.model ro.product.device ro.bootloader ro.board.platform ro.hardware ro.build.version.release ro.build.version.sdk ro.product.cpu.abi ro.product.cpu.abilist; do
    echo "$p=$(getprop "$p")"
done

echo "=== BT SERVICES & PROPS ==="
getprop | grep -iE "bluetooth|bt\.|wcnss"

echo "=== VENDOR & HIDL LIBS ==="
find /vendor /system /odm -maxdepth 4 \( -name "*bt-vendor*" -o -name "*bluetooth*" \) 2>/dev/null | grep -E "\.so$" | sort

echo "=== CHAR DEVICES ==="
ls -l /dev/ttyHS* /dev/ttySAC* /dev/ttyS* /dev/smd* /dev/stpbt /dev/bt* 2>/dev/null

echo "=== RFKILL ==="
for r in /sys/class/rfkill/rfkill*; do
    [ -e "$r" ] && echo "$r: type=$(cat "$r/type" 2>/dev/null) state=$(cat "$r/state" 2>/dev/null)"
done

echo "=== VENDOR CONFIGS ==="
for f in /vendor/etc/bluetooth/bt_vendor.conf /etc/bluetooth/bt_vendor.conf /vendor/etc/bluetooth/bt_stack.conf; do
    if [ -f "$f" ]; then
        echo "--- $f ---"
        cat "$f"
    fi
done

echo "=== VENDOR LIB STRINGS (/dev, .hcd, smd, wcnss) ==="
for lib in $(find /vendor/lib /vendor/lib64 /system/lib /system/lib64 -maxdepth 2 -name "*bt-vendor*.so" 2>/dev/null); do
    echo "--- $lib ---"
    strings "$lib" | grep -E "/dev/|\.hcd|smd|wcnss|hcismd|BT_VND" | sort -u | head -n 40
done
EOF
chmod +x bt_probe.sh
