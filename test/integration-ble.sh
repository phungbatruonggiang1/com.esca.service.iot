#!/bin/bash
# Runs esca-bled against a pretend BlueZ (test/fake_bluez.py) on a private
# session bus, and esca-iotd with a BLE thermometer thing on top of it.
#   test/integration-ble.sh <build dir>
set -u
BUILD=$(cd "${1:?build dir}" && pwd)
SRC=$(cd "$(dirname "$0")/.." && pwd)
if [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ] || [ -z "${ESCA_IN_SESSION:-}" ]; then
    ESCA_IN_SESSION=1 exec dbus-run-session -- "$0" "$@"
fi
T=$(mktemp -d)
trap 'kill $(jobs -p) 2>/dev/null; wait 2>/dev/null; rm -rf "$T"' EXIT
mkdir -p "$T/etc/esca" "$T/state"
export ESCA_CONFIG_ROOT=$T ESCA_LOG_STDERR=1
pass=0 fail=0
check() { if eval "$2"; then echo "PASS $1"; pass=$((pass + 1)); else echo "FAIL $1"; fail=$((fail + 1)); fi; }
wait_for() { for _ in $(seq 50); do eval "$1" && return 0; sleep 0.1; done; return 1; }

cat > "$T/etc/esca/ble.conf" <<J
[ble]
guard = false
[setup]
local_name = ESCA-TEST
J
cat > "$T/etc/esca/iot.conf" <<J
[iot]
profiles_dir = $SRC/data/defaults/iot/profiles
state_dir = $T/state
guard = false
[mqtt]
enabled = false
J

python3 -u "$SRC/test/fake_bluez.py" > "$T/bluez.out" 2>&1 &
wait_for 'grep -q ready "$T/bluez.out"'
"$BUILD/esca-bled" --session > "$T/ble.out" 2>&1 &
L="busctl --user call vn.sparc.esca.Ble1 /vn/sparc/esca/Ble1 vn.sparc.esca.Ble1"
wait_for '$L ListDevices >/dev/null 2>&1'
dbus-monitor --session "type='signal',interface='vn.sparc.esca.Ble1'" > "$T/signals" 2>&1 &
sleep 0.3

check "the agent is registered as default" 'wait_for "grep -q default-agent \"$T/bluez.out\""'
check "Scan with a filter" '[ -z "$($L Scan bas true 1 181a)" ] && grep -q "filter 0000181a-0000-1000-8000-00805f9b34fb le" "$T/bluez.out"'
check "DeviceFound only for matching devices" 'wait_for "grep -q AA:BB:CC:DD:EE:01 \"$T/signals\"" && ! grep -q AA:BB:CC:DD:EE:02 "$T/signals"'
check "ListDevices has both, unbonded" '[[ "$($L ListDevices)" == *'"'"'"AA:BB:CC:DD:EE:01" "Thermo" -60 false'"'"'* ]]'
check "Scan off" '[ -z "$($L Scan bas false 0)" ] && grep -q "discovery off" "$T/bluez.out"'
check "ReadChar before connecting is Unavailable" '[[ "$($L ReadChar ss AA:BB:CC:DD:EE:01 2a6e 2>&1)" == *"not connected"* ]]'
check "Pair shows a passkey and connects" '[ -z "$($L Pair s AA:BB:CC:DD:EE:01)" ] && grep -q "passkey" "$T/ble.out" && grep -q "connected /org/bluez/hci0/dev_AA_BB_CC_DD_EE_01" "$T/bluez.out"'
check "the device is trusted" 'grep -q "set /org/bluez/hci0/dev_AA_BB_CC_DD_EE_01 Trusted True" "$T/bluez.out"'
check "ConnectionChanged true" 'wait_for "grep -A2 ConnectionChanged \"$T/signals\" | grep -q \"boolean true\""'
check "ListDevices shows it bonded" '[[ "$($L ListDevices)" == *'"'"'"Thermo" -60 true'"'"'* ]]'
check "ReadChar returns the value" '[ "$($L ReadChar ss AA:BB:CC:DD:EE:01 2a6e)" = "ay 2 42 9" ]'
check "WriteChar writes" '[ -z "$($L WriteChar ssay AA:BB:CC:DD:EE:01 2a39 1 7)" ] && grep -q "write 00002a39-0000-1000-8000-00805f9b34fb 07" "$T/bluez.out"'
check "unknown characteristic is NotFound" '[[ "$($L ReadChar ss AA:BB:CC:DD:EE:01 2a00 2>&1)" == *"no characteristic"* ]]'
check "bad address is refused" '[[ "$($L ReadChar ss nope 2a6e 2>&1)" == *"not a Bluetooth address"* ]]'

# esca-iotd on top: a BLE thermometer thing gets its temperature by notification.
"$BUILD/esca-iotd" --session > "$T/iot.out" 2>&1 &
I="busctl --user call vn.sparc.esca.Iot1 /vn/sparc/esca/Iot1 vn.sparc.esca.Iot1"
wait_for '$I ListProfiles >/dev/null 2>&1'
check "AddDevice ble thermometer" '[ "$($I AddDevice a{sv} 3 id s thermo profile s ble-thermometer addr s AA:BB:CC:DD:EE:01)" = "s \"thermo\"" ]'
check "bled starts notifications" 'wait_for "grep -q \"notify 00002a6e\" \"$T/bluez.out\""'
check "the temperature reaches esca-iotd" 'wait_for "[[ \"\$($I Read ss thermo temperature 2>&1)\" == \"vt d 24 \"* ]]"'
check "Notification signals carry the value" 'grep -q "array of bytes" "$T/signals" || grep -q "0x4b" "$T/signals"'

# Set-up window: advertise, the phone writes a line, a reply goes back.
check "OpenSetup advertises" '[ -z "$($L OpenSetup u 60)" ] && wait_for "grep -q \"advertising ESCA-TEST 5e7c0001\" \"$T/bluez.out\""'
check "the GATT application has the service and both characteristics" 'wait_for "grep -q \"chars rx tx\" \"$T/bluez.out\"" && grep -q "service 5e7c0001" "$T/bluez.out"'
check "the adapter becomes pairable" 'grep -q "Pairable True" "$T/bluez.out"'
check "SetupData carries the whole line" 'wait_for "grep -q \"phone wrote\" \"$T/bluez.out\"" && wait_for "grep -A1 SetupData \"$T/signals\" | grep -q ssid"'
check "SetupReply reaches the phone" '[ -z "$($L SetupReply ay 8 123 34 111 107 34 58 49 125)" ] && wait_for "grep -q \"tx {\\\"ok\\\":1}\" \"$T/bluez.out\""'
check "CloseSetup stops advertising" '[ -z "$($L CloseSetup)" ] && wait_for "grep -q \"advertising off\" \"$T/bluez.out\"" && grep -q "app gone" "$T/bluez.out"'
check "SetupReply when closed is refused" '[[ "$($L SetupReply ay 1 1 2>&1)" == *closed* ]]'
check "Forget removes the device" '[ -z "$($L Forget s AA:BB:CC:DD:EE:01)" ] && grep -q "removed /org/bluez/hci0/dev_AA_BB_CC_DD_EE_01" "$T/bluez.out"'

echo "$pass passed, $fail failed"
[ $fail -eq 0 ] || { for f in ble iot bluez; do echo "--- $f"; tail -30 "$T/$f.out"; done; echo "--- signals"; tail -40 "$T/signals"; }
[ $fail -eq 0 ]
