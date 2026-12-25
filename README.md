# com.esca.service.iot

The connectivity services of the ESCA platform.

| Service | D-Bus | Design |
|---|---|---|
| `esca-iotd` | `vn.sparc.esca.Iot1` | SDD-22: things from profiles, polling, commands, local rules, cloud uplink |
| `esca-bled` | `vn.sparc.esca.Ble1` | SDD-23: BLE central and the time-limited phone set-up peripheral |

## esca-iotd

- Profiles (`/usr/share/esca/iot/profiles`, `/etc/esca/iot/profiles`) hold
  everything device-specific; `"${param}"` in a mapping takes a thing
  parameter given to `AddDevice` (port, unit, addr, line, topic...).
- Transports: `modbus`, `gpio`, `i2c` through esca-busd; `ble` through
  esca-bled; `mqtt-local` through the local broker (a small MQTT 3.1.1
  client is built in). Transport calls run on a worker thread with their own
  D-Bus connection.
- Polling: one plan per port, at most 70 % busy (periods stretch together),
  neighbouring Modbus registers in one request, offline after 3 misses and
  retried every 30 s without holding up the port.
- Commands: profile mapping → `Guard1` → write → read back → `PropertyChanged`.
  `Command(id, "write", {property, value})` writes a `rw` property directly.
- Rules: `when` is an expression over `thing.property`; `for_s` holds; at most
  one firing per 10 s; the same command path as people (`RuleFired`).
- Uplink: `Cloud1.ReportStatus("iot", ...)` at most once a minute per thing,
  `ReportEvent` at once for online/offline and rule firings.
- State: `/var/lib/esca/iot/things.json`, `rules.json`.

## esca-bled

- Scan with UUID filters, pair (passkey shown through `Notification1`),
  reconnect bonded devices with back-off 1–60 s, at most 7 connections.
- `ReadChar`, `WriteChar` (judged by the guard), `Subscribe` (notifications
  resume after every reconnection).
- `OpenSetup(seconds)` registers the set-up GATT service (rx needs an
  encrypted, authenticated link) and advertises it until the window ends;
  phone lines arrive as `SetupData`, replies go out with `SetupReply`.

## Build and test

```
cmake -S . -B build && cmake --build build
build/iot-test && build/ble-test
test/integration.sh build <bus build dir>   # esca-busd + Modbus over a pty + mosquitto
test/integration-ble.sh build               # a pretend BlueZ on the session bus
```
