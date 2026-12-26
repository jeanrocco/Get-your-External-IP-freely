# Get Your External IP for Free (Raspberry Pi Pico W / 2 W)

A lightweight C++ project for the Raspberry Pi Pico W and Pico 2 W that retrieves your home's public IP address on demand—without paying for dynamic DNS services or static IP plans.

## Overview

Most residential internet providers assign dynamic public IP addresses that change unexpectedly, making it difficult to reach your home network remotely. This lightweight Arduino sketch runs an always-on Wi-Fi and MQTT client on a Raspberry Pi Pico W / 2 W using a single shared Adafruit IO feed ("pico-status"). Whenever you press a button block on your Adafruit IO dashboard from anywhere in the world, the Pico W / 2 W  publishes its current local time, system uptime, local LAN IP, and public WAN IP straight back to your dashboard.

## How It Works

1. Connects to your local Wi-Fi network using the Raspberry Pi Pico W / 2 W.
2. Queries a free IP lookup API (api.ipify.org) when requested to detect your current public IPv4 address.
3. Sends the IP address and device status to your Adafruit IO dashboard so you can view it from anywhere.

## Why Use This Project?

- **Zero Monthly Cost:** Uses a free public endpoint (api.ipify.org) and a free cloud dashboard (Adafruit IO) to check your external IP address anytime.
- **No Port Forwarding Required:** Runs safely behind your home router without exposing local ports to the internet.
- **On-Demand & Lightweight:** Built specifically for the Pico W / 2 W wireless stack to fetch and display your current public IP whenever you trigger a check.

## Features

- **Single-Feed Architecture:** Uses one feed (`pico-status`) for both the dashboard trigger button and the multi-line status stream, avoiding duplicate feed clutter.
- **24/7 Connection Resilience:** Disables CYW43439 Wi-Fi low-power sleep (`WiFi.noLowPowerMode()`) and uses a two-layer recovery loop to automatically restore Wi-Fi and MQTT if dropped.
- **Hardware Watchdog Protection:** Arms the 8-second hardware watchdog timer (`rp2040.wdt_begin(8000)`) so the board automatically reboots if a network socket or loop ever deadlocks.
- **Automatic Timezone & DST Sync:** Syncs via NTP and applies POSIX timezone rules (`EST5EDT,M3.2.0,M11.1.0`) for accurate 24-hour local time with automatic Daylight Saving Time transitions.
- **Online & Offline Alerts:** Publishes an `ONLINE` birth message upon connecting and registers an MQTT Last Will & Testament (`PICO IS DOWN / NOT RESPONDING`) if the Pico unexpectedly loses power or Wi-Fi.

---

## Hardware & Software Requirements

- **Board:** Raspberry Pi Pico W / 2 W (2.4 GHz Wi-Fi required)
- **Box:** One optional empty pill box, look at the picture, ;-)
- **Arduino Board Core:** [Arduino-Pico Core by Earle F. Philhower, III](https://github.com/earlephilhower/arduino-pico)
- **Library:** **Adafruit MQTT Library** (install via Arduino IDE **Sketch > Include Library > Manage Libraries...**)
- **Cloud Account:** Free [Adafruit IO](https://io.adafruit.com/) account

---

## 1. Adafruit IO Account & Feed Setup

### Step 1: Create an Account & Get Your Key
1. Go to [io.adafruit.com](https://io.adafruit.com/) and click **Get Started for Free** (or **Sign In** with an existing Adafruit account).
2. Click **My Key** (the yellow key icon in the top navigation bar) and copy your **Username** and **Active Key**.

### Step 2: Create the Single Shared Feed (`pico-status`)
1. Click **Feeds** in the top navigation menu.
2. Click **New Feed**.
3. Set **Name** to `Pico Status` and verify that the generated **Key** is `pico-status` (this must match `/feeds/pico-status` in the sketch).
4. Click **Create**.

---

## 2. Dashboard Setup (Push Button & Stream Block)

1. Click **Dashboards** in the top navigation menu and click **New Dashboard**.
2. Name it `Pico W Monitor`, click **Create**, and open the dashboard.

### Add the Status Push Button Block
1. Click the **Gear Icon** in the top-right corner and select **Create New Block**.
2. Choose the **Momentary Button** block (the push-button icon).
3. In **Choose a Feed**, select `Pico Status` (`pico-status`) and click **Next step**.
4. Configure the block settings:
   - **Button Text:** `GET STATUS`
   - **Press Value:** `GET_STATUS` *(must match `message == "GET_STATUS"` in the sketch)*
   - **Release Value:** *(Leave completely blank so releasing the button does not overwrite your status report)*
5. Click **Create block**.

### Add the Stream Text Block
> **Why Stream instead of Text?** The standard Adafruit IO Text block strips `\n` newline characters, whereas the **Stream** block preserves line breaks cleanly across four lines and keeps a scrollable log of online/offline events.

1. Click the **Gear Icon** again and select **Create New Block** > **Stream** (the scrolling console/log icon).
2. In **Choose a Feed**, select the same `Pico Status` (`pico-status`) feed and click **Next step**.
3. Pick your preferred font size (optionally toggle **Show Timestamp** off if you prefer using the Pico's own `Date/Time:` line) and click **Create block**.
4. Drag the corners of both blocks to arrange them on your grid and click **Save Layout**.

---

## 3. Arduino Sketch Configuration & Upload

1. Open `pico_w_adafruit_io_status_commented.ino` in the Arduino IDE.
2. Update the configuration constants at the top of the file with your own details:
   ```cpp
   #define WLAN_SSID       "YOUR_WIFI_SSID"
   #define WLAN_PASS       "YOUR_WIFI_PASSWORD"

   #define AIO_SERVER      "io.adafruit.com"
   #define AIO_SERVERPORT  1883
   #define AIO_USERNAME    "YOUR_AIO_USERNAME"
   #define AIO_KEY         "YOUR_AIO_KEY"
   ```
3. *(Optional)* Update `POSIX_TZ` if you are outside the Eastern Time zone (default is `"EST5EDT,M3.2.0,M11.1.0"`).
4. Under **Tools > Board**, select **Raspberry Pi Pico W**, choose your USB port, and click **Upload**.

---

## Usage & LED Status Codes

- **Blinking Onboard LED:** Connecting to Wi-Fi.
- **Solid Onboard LED:** Connected to Wi-Fi and ready.
- **OFF Onboard LED:** Wi-Fi disconnected (attempting automatic recovery).
- **Dashboard Button (`GET STATUS`):** Press at any time to receive:
  ```text
  Date/Time: YYYY-MM-DD HH:MM:SS
  Uptime: 0d 00h 00m 00s
  Local IP: 192.168.x.x
  External IP: xxx.xxx.xxx.xxx
  ```
