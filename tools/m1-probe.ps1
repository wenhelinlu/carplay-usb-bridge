param(
    [string]$Target = "192.168.8.100:5555",
    [string]$Adb = "$env:LOCALAPPDATA\Android\Sdk\platform-tools\adb.exe"
)

if (-not (Test-Path $Adb)) {
    $Adb = "adb"
}

& $Adb connect $Target | Out-Host

$script = @'
echo "=== DEVICE ==="
getprop ro.product.model; getprop ro.product.device; getprop ro.mi.os.version.name; uname -a
echo "=== USB STATE ==="
echo "sys.usb.config = $(getprop sys.usb.config)"
echo "g1/UDC         = $(cat /config/usb_gadget/g1/UDC 2>/dev/null)"
echo "ssusb role     = $(cat /sys/class/usb_role/a600000.ssusb-role-switch/role 2>/dev/null)"
echo "ssusb mode     = $(cat /sys/devices/platform/soc/a600000.ssusb/mode 2>/dev/null)"
echo "data_role      = $(cat /sys/class/typec/port0/data_role 2>/dev/null)"
echo "power_role     = $(cat /sys/class/typec/port0/power_role 2>/dev/null)"
echo "=== LOADED CARPLAY / NCM ==="
lsmod | grep -E "carplay|cdc_ncm|dwc3_msm|usbmon"
echo "=== USB NET ==="
ip -brief link show | grep -E "usb|ncm|eth" || echo "(none)"
echo "=== RECENT GADGET LOGS ==="
dmesg | grep -E "carplay_gadget|dwc3|usb 1-|cdc_ncm" | tail -n 30
'@ -replace "`r`n", "`n"

$script | & $Adb -s $Target shell "su -c sh"
