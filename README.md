# PingNotify (ESP32-C3)

A 3-phase power availability monitor built for **ESP32-C3 SuperMini** with PlatformIO.  
The board connects to Wi-Fi (2.4 GHz), periodically checks the router gateway and 3 smart switches via ICMP (raw socket), and sends alerts and telemetry to **Telegram**.

## Features

- **Raw ICMP ping** over a single persistent `IPPROTO_ICMP` socket (no `esp_ping` background tasks, semaphores, or dangling callback risks).
- **Gateway check (`WiFi.gatewayIP()`)** before each cycle so brief Wi-Fi/router hiccups do not trigger false phase alerts.
- **Anti-spam logic**:
  - `FAIL_THRESHOLD = 3` (~30+ s of consecutive failures before sending `⚠️`);
  - `RECOVER_THRESHOLD = 2` (~20 s of consecutive replies before sending `✅`);
  - `ALERT_COOLDOWN_MS = 60000` (at most one new alert per phase per minute);
  - no repeated alerts while a phase stays down;
  - retry queue with `TG_RETRY_INTERVAL_MS = 10000`;
  - ignores brief Wi-Fi outages shorter than `WIFI_NOTIFY_MIN_OUTAGE_MS = 30000`.
- **Thermal & stability tuning**: CPU `80 MHz`, `WIFI_PS_MIN_MODEM` (`sleep=MIN`), `WIFI_POWER_8_5dBm`.
- **Telegram telemetry**: internal chip temperature, chip model/revision, Flash size, Heap (free/min/max block), `RSSI (min/max)`, Wi-Fi channel, `TX dBm`, sleep mode, AP `BSSID`, gateway RTT & skipped cycles, Wi-Fi disconnect count & last reason code, Telegram send error count, reset reason, and uptime.
- **Built-in Web UI (`http://<ESP32_IP>/`)**: lightweight local dashboard (auto-refresh every 3 s, no external assets) showing live phase status, chip & Wi-Fi telemetry, recent events log, and **Test Telegram** / **Reboot** buttons.

## Web UI Endpoints

- `GET /` — live dashboard
- `GET /api/status` — JSON snapshot (phases, gateway, Wi-Fi, chip, Telegram, config, recent events)
- `POST /api/test-telegram` — send a test message to Telegram (rate-limited to once per 10 s)
- `POST /api/reboot` — restart the ESP32-C3

![image.png](docs/image.png)

## Configuration

1. Copy the secrets template:
   ```bash
   cp include/secrets.h.example include/secrets.h
   ```
2. Fill in `include/secrets.h` (git-ignored):
   - `WIFI_SSID` / `WIFI_PASSWORD` — your **2.4 GHz** Wi-Fi network (a single-AP IoT SSID without mesh roaming is recommended);
   - `TG_BOT_TOKEN` — Telegram bot token from `@BotFather`;
   - `TG_CHAT_ID` — your numeric chat ID (send `/start` to your bot, then open `https://api.telegram.org/bot<TOKEN>/getUpdates`).
3. Adjust the target IPs in `gPhases` and timing/threshold constants at the top of [`src/main.cpp`](src/main.cpp) as needed.

## Build & Flash (PlatformIO)

```powershell
pio run -t upload
pio device monitor -b 115200
```

_(If an ESP32-C3 rev v0.4 board stays in download mode after `hard-reset`, tap the `RESET` button once.)_

## LED Status (`GPIO 8`, active LOW)

- Short flash every **3 s** — Wi-Fi connected, all phases UP.
- Double short flash every **2 s** — at least one phase is DOWN.
- Short blink every **0.5 s** — Wi-Fi disconnected / reconnecting.
