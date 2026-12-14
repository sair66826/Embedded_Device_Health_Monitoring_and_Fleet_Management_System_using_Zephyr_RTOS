#!/usr/bin/env python3
"""Live monitor for the Raayan device. Shows every event immediately and the
10-second health report, and warns if health reports stop arriving.

  pip install paho-mqtt
  python3 monitor.py                  # broker on this laptop
  python3 monitor.py --host 192.168.1.50
"""
import argparse, json, sys, threading, time
import paho.mqtt.client as mqtt

COL = {"Healthy": "\033[92m", "Warning": "\033[93m", "Critical": "\033[38;5;208m",
       "Fault": "\033[91m"}
RST, DIM, BOLD = "\033[0m", "\033[2m", "\033[1m"
HEALTH_TIMEOUT = 25   # seconds without a health report => device considered down

last_health = {}      # device id -> monotonic time of last report
online = {}           # device id -> "online"/"offline" from the status topic
lock = threading.Lock()

def c(state): return COL.get(state, "") + state + RST

def temp_str(d):
    return f"{d['temp']:.1f} °C" if d.get("sensor_ok") and d.get("temp") is not None else "SENSOR FAULT"

def on_connect(client, userdata, flags, rc, props=None):
    if rc != 0:
        print(f"connect failed: {rc}"); return
    print(f"{DIM}connected, subscribing to raayan/+/#{RST}")
    client.subscribe("raayan/+/#", qos=0)

def on_message(client, userdata, msg):
    parts = msg.topic.split("/")
    if len(parts) != 3: return
    _, dev, kind = parts
    payload = msg.payload.decode(errors="replace")
    now = time.strftime("%H:%M:%S")

    if kind == "status":
        with lock: online[dev] = payload
        col = "\033[92m" if payload == "online" else "\033[91m"
        print(f"{DIM}{now}{RST} [{dev}] ESP32 link {col}{payload}{RST}")
        return
    try:
        d = json.loads(payload)
    except json.JSONDecodeError:
        print(f"{DIM}{now}{RST} [{dev}] bad JSON on {kind}: {payload!r}"); return

    if kind == "event":
        print(f"{BOLD}{now} [{dev}] EVENT{RST}  {c(d['prev'])} -> {c(d['state'])}   "
              f"{temp_str(d)}   (device time {d['ts']})")
    elif kind == "health":
        with lock: last_health[dev] = time.monotonic()
        print(f"{DIM}{now}{RST} [{dev}] health  {c(d['state']):<18} {temp_str(d):<14} "
              f"uptime {d['uptime_s']}s   device time {d['ts']}")

def watchdog():
    warned = set()
    while True:
        time.sleep(2)
        with lock:
            items = list(last_health.items())
        for dev, t in items:
            late = time.monotonic() - t > HEALTH_TIMEOUT
            if late and dev not in warned:
                warned.add(dev)
                print(f"\033[91m{time.strftime('%H:%M:%S')} [{dev}] NO HEALTH REPORT for "
                      f"{HEALTH_TIMEOUT}s - device or link is down{RST}")
            elif not late:
                warned.discard(dev)

ap = argparse.ArgumentParser()
ap.add_argument("--host", default="localhost"); ap.add_argument("--port", type=int, default=1883)
a = ap.parse_args()

cl = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
cl.on_connect, cl.on_message = on_connect, on_message
threading.Thread(target=watchdog, daemon=True).start()
try:
    cl.connect(a.host, a.port, keepalive=30)
except OSError as e:
    sys.exit(f"cannot reach broker at {a.host}:{a.port}: {e}")
try:
    cl.loop_forever()
except KeyboardInterrupt:
    print()
