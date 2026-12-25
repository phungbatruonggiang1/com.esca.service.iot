#!/bin/bash
# Runs esca-iotd with the real esca-busd on a private session bus: a pseudo
# terminal carries a Modbus relay (unit 3) and sensor (unit 4), a private
# mosquitto broker carries an MQTT switch. Checks devices, polling,
# commands, rules, offline detection and persistence.
#   test/integration.sh <iot build dir> <bus build dir>
set -u
BUILD=$(cd "${1:?iot build dir}" && pwd)
BUSBUILD=$(cd "${2:?bus build dir}" && pwd)
SRC=$(cd "$(dirname "$0")/.." && pwd)
if [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ] || [ -z "${ESCA_IN_SESSION:-}" ]; then
    ESCA_IN_SESSION=1 exec dbus-run-session -- "$0" "$@"
fi
T=$(mktemp -d)
trap 'kill $(jobs -p) 2>/dev/null; wait 2>/dev/null; rm -rf "$T"' EXIT
mkdir -p "$T/etc/esca/bus/ports.d" "$T/state"
export ESCA_CONFIG_ROOT=$T ESCA_LOG_STDERR=1
ME=$(id -un)
PORT=$((20000 + RANDOM % 20000))
pass=0 fail=0
check() { if eval "$2"; then echo "PASS $1"; pass=$((pass + 1)); else echo "FAIL $1"; fail=$((fail + 1)); fi; }
wait_for() { for _ in $(seq 60); do eval "$1" && return 0; sleep 0.1; done; return 1; }

python3 -u "$SRC/test/modbus_slave.py" "$T/tty" "$T/sensor" > "$T/slave.out" 2>&1 &
mosquitto -p $PORT > "$T/mqtt.out" 2>&1 &
wait_for '[ -e "$T/tty" ]'

cat > "$T/etc/esca/bus/ports.d/rs485.json" <<J
{"name": "rs485-0", "kind": "serial", "node": "$T/tty", "params": {"baud": 115200}}
J
echo "{\"$ME\": {\"rs485-0\": \"rw\"}}" > "$T/etc/esca/bus/grants.json"
cat > "$T/etc/esca/bus.conf" <<J
[bus]
ports_dir = $T/etc/esca/bus/ports.d
grants = $T/etc/esca/bus/grants.json
guard = false
writes_per_second = 50
J
cat > "$T/etc/esca/iot.conf" <<J
[iot]
profiles_dir = $SRC/data/defaults/iot/profiles
state_dir = $T/state
guard = false
[poll]
retry_s = 2
[rules]
min_interval_s = 1
[mqtt]
port = $PORT
J
# The sensor polls every 300 ms in this test.
mkdir -p "$T/profiles"
cp "$SRC/data/defaults/iot/profiles/"*.json "$T/profiles/"
sed -i 's/"poll_ms": 5000/"poll_ms": 300/; s/"poll_ms": 1000/"poll_ms": 300/' "$T/profiles/"modbus-*.json
sed -i "s|profiles_dir = .*|profiles_dir = $T/profiles|" "$T/etc/esca/iot.conf"

"$BUSBUILD/esca-busd" --session > "$T/bus.out" 2>&1 &
"$BUILD/esca-iotd" --session --log-level debug > "$T/iot.out" 2>&1 &
sleep 1
I="busctl --user call vn.sparc.esca.Iot1 /vn/sparc/esca/Iot1 vn.sparc.esca.Iot1"
G="busctl --user get-property"

check "profiles are listed" '[[ "$($I ListProfiles)" == *modbus-relay-4ch*mqtt-switch* ]]'
check "AddDevice relay" '[ "$($I AddDevice a{sv} 4 id s relay1 profile s modbus-relay-4ch port s rs485-0 unit y 3)" = "s \"relay1\"" ]'
check "AddDevice sensor" '[ "$($I AddDevice a{sv} 4 id s cabin profile s modbus-th-sensor port s rs485-0 unit y 4)" = "s \"cabin\"" ]'
check "AddDevice mqtt switch" '[ "$($I AddDevice a{sv} 3 id s fan profile s mqtt-switch topic s field/fan)" = "s \"fan\"" ]'
check "AddDevice with a missing parameter is refused" '[[ "$($I AddDevice a{sv} 2 profile s dio-output name s x 2>&1)" == *"parameter line"* ]]'
check "AddDevice with an unknown profile is refused" '[[ "$($I AddDevice a{sv} 1 profile s nope 2>&1)" == *"no profile"* ]]'
state() { $I GetDevice s "$1" | grep -o '"state" s "[a-z]*"' | cut -d'"' -f4; }
check "sensor comes online with values" 'wait_for "[ \"\$(state cabin)\" = online ]"'
check "Read temperature 21.5" '[[ "$($I Read ss cabin temperature)" == "vt d 21.5 "* ]]'
check "Read humidity 45.6" '[[ "$($I Read ss cabin humidity)" == "vt d 45.6 "* ]]'
check "relay channels read false" 'wait_for "[[ \"\$($I Read ss relay1 ch2)\" == \"vt b false \"* ]]"'
check "Command set channel 2 on" '[ -z "$($I Command ssa{sv} relay1 set 2 channel x 2 on b true)" ]'
check "the relay follows" 'grep -q "coils \[0, 1, 0, 0\]" "$T/slave.out" && [[ "$($I Read ss relay1 ch2)" == "vt b true "* ]]'
check "built-in write of a property" '[ -z "$($I Command ssa{sv} relay1 write 2 property s ch4 value b true)" ] && grep -q "coils \[0, 1, 0, 1\]" "$T/slave.out"'
check "command without its arguments is refused" '[[ "$($I Command ssa{sv} relay1 set 1 channel x 1 2>&1)" == *"missing argument on"* ]]'
check "write to a read-only property is refused" '[[ "$($I Command ssa{sv} cabin write 2 property s temperature value d 1 2>&1)" == *read-only* ]]'
check "GetDevice has properties and commands" '[[ "$($I GetDevice s relay1)" == *'"'"'\"ch2\":{\"access\":\"rw\"'"'"'* && "$($I GetDevice s relay1)" == *all_off* ]]'

# MQTT: the switch reports, then is commanded.
mosquitto_pub -p $PORT -t field/fan/state -m '{"state": true}'
mosquitto_pub -p $PORT -t field/fan/power -m '12.5'
check "MQTT values arrive" 'wait_for "[[ \"\$($I Read ss fan power_w 2>&1)\" == \"vt d 12.5 \"* ]]" && [[ "$($I Read ss fan on)" == "vt b true "* ]]'
mosquitto_sub -p $PORT -t field/fan/set -C 1 -W 5 > "$T/fanset" &
sleep 0.3
check "MQTT command publishes" '[ -z "$($I Command ssa{sv} fan set 1 on b false)" ] && wait_for "grep -q state \"$T/fanset\"" && grep -q "\"state\":0" "$T/fanset"'

# A rule: when the cabin is warm, switch relay channel 1 on.
check "SetRule" '[[ "$($I SetRule a{sv} 5 id s warm when s "cabin.temperature > 21" device s relay1 command s set args s "{\"channel\": 1, \"on\": true}")" == "s \"warm\"" ]]'
check "rule fires and the relay follows" 'wait_for "grep -q \"coils \[1, 1, 0, 1\]\" \"$T/slave.out\""'
check "ListRules shows it fired" 'wait_for "[[ \"\$($I ListRules)\" == *warm*true*fired* ]]"'
check "SetRule with a bad condition is refused" '[[ "$($I SetRule a{sv} 3 when s "1 +" device s relay1 command s set 2>&1)" == *expression* ]]'
check "SetRule for an unknown command is refused" '[[ "$($I SetRule a{sv} 3 when s "cabin.temperature > 1" device s relay1 command s explode 2>&1)" == *"no command"* ]]'

# The sensor stops answering: offline after 3 misses, the relay on the same port keeps working.
echo silent > "$T/sensor"
check "silent sensor goes offline" 'wait_for "[ \"\$(state cabin)\" = offline ]"'
check "relay still answers on the same port" '[ -z "$($I Command ssa{sv} relay1 all_off 0)" ] && grep -q "coils \[0, 0, 0, 0\]" "$T/slave.out"'
rm -f "$T/sensor"
check "sensor comes back" 'sleep 2.5; wait_for "[ \"\$(state cabin)\" = online ]"'

# Persistence.
kill %4; wait %4 2>/dev/null
"$BUILD/esca-iotd" --session > "$T/iot2.out" 2>&1 &
sleep 1
check "things and rules survive a restart" '[[ "$($I ListDevices)" == *relay1*cabin*fan* || "$($I ListDevices)" == *cabin*fan*relay1* ]] && [[ "$($I ListRules)" == *warm* ]]'
check "RemoveDevice" '[ -z "$($I RemoveDevice s fan)" ] && [[ "$($I ListDevices)" != *fan* ]]'
check "RemoveRule" '[ -z "$($I RemoveRule s warm)" ] && [ "$($I ListRules)" = "a(ssbs) 0" ]'

echo "$pass passed, $fail failed"
[ $fail -eq 0 ] || { for f in iot iot2 bus slave mqtt; do echo "--- $f"; tail -30 "$T/$f.out" 2>/dev/null; done; }
[ $fail -eq 0 ]
