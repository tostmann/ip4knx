# ip4knx - KNXnet/IP firmware for the busware TUL sticks

Open-source firmware for the busware **TUL** (ESP32-C3) and **TUL32** (ESP32-C6) USB sticks and the bus-powered **TULX32** (ESP32-C6). Installed on a stick, it provides KNXnet/IP tunneling and routing between the KNX TP1 bus and the IP network.

> [!IMPORTANT]
> **Not an end product for end users!** busware sells the TUL sticks as a hardware platform for your own projects. ip4knx is not part of that product: you install it yourself, and busware provides no support for it. The firmware is meant as inspiration for the community — testers are wanted, and pull requests are always welcome.

Built upon the excellent [OpenKNX](https://github.com/OpenKNX/knx) stack, highly optimized and patched for the specific hardware requirements of the NCN5130 transceiver and modern ESP32 Arduino Core 3.x frameworks.

## 🌟 Features

*   **Prio 1: Home Assistant Support:** The Home Assistant KNX integration finds the stick with its gateway scan and connects through a KNXnet/IP tunnel — no knxd, no add-on. See [HowToHomeAssistant.md](HowToHomeAssistant.md).
*   **High Performance Concurrency:** Supports up to **10 concurrent KNXnet/IP Tunneling connections** (e.g., simultaneous use of ETS, Home Assistant, Node-RED, etc.).
*   **Tunnel Source-Address Validation:** Each tunnel gets an assigned individual address, and telegrams a client sends through its tunnel carry it. Source `0.0.0` is filled in as the KNXnet/IP Tunnelling specification requires; any other source is rewritten as well. That second part is a deliberate deviation — the specification would pass such a frame unchanged — so that a client cannot send under another client's or a bus device's address.
*   **Optional Wired Ethernet (TUL32):** A W5500 module on the TUL32's FPC header is detected at boot, so one build serves a populated and an unpopulated board. The interface takes the busware MAC programmed into eFuse during production (a board without one keeps the address derived from the chip MAC), and once the cable has a link and a DHCP lease the Wi-Fi radio is parked — the gateway then holds exactly one address on the network. The address comes from DHCP (IPv4); there is no static-address setting. Stored Wi-Fi credentials survive, and the radio returns when the cable is pulled. Because the wired interface has its own MAC, it gets its own DHCP lease: the gateway is reachable under a different IP on cable than on Wi-Fi, so clients that store the address (ETS, Home Assistant) have to be pointed at the one in use. KNXnet/IP routing follows the active interface and re-joins its multicast group on a cable change; discovery answers with the address of the active interface. Dashboard, mDNS and the online update check work over the cable, and the dashboard shows ethernet link, IP and MAC. The TUL (ESP32-C3) has no such header; it and the TULX32 are built without the ethernet code.
*   **Hardened Web Surface:** All state-changing HTTP endpoints are cross-origin (CSRF) gated — a request whose `Origin` does not match the `Host` is rejected, and so is one that reaches the stick under a name other than its IP address, `tul.local` or `tul` — and the captive AP is restricted to onboarding only (scan, connect, operating mode, status; in the fallback access point, connect and operating mode additionally need the push button held for more than 2 seconds). Same-origin browser UI and non-browser clients (curl/scripts) are unaffected.
*   **Installer Mode (Captive Portal):** If no Wi-Fi credentials exist, the device immediately broadcasts an open Access Point (`TUL AP xxxx`, with the last four hex digits of its MAC). Connecting to this network triggers a Captive Portal, instantly redirecting your smartphone or laptop to the built-in configuration dashboard. A gateway that is already carried by an ethernet cable stays off the air and does not open this AP.
*   **Fallback Access Point:** If Wi-Fi credentials are stored but the network is out of reach when the 120-second boot window ends, the gateway opens the same `TUL AP xxxx`. Storing a different network or the operating mode through it needs the push button (S1 on the TULX32) held for more than 2 seconds first — until then *Connect & Restart* is refused there, so that nobody in radio range can move the gateway to another network. The gateway tries the stored network once a minute — every five minutes while a client is connected to the access point — and closes the access point once a try succeeds. A gateway carried by an ethernet cable opens no fallback access point, and plugging the cable in closes one that is open.
*   **No KNX on the Setup Access Point:** The open access point `TUL AP xxxx` is for setup only. KNXnet/IP traffic that reaches it is dropped unanswered, and nothing KNXnet/IP is sent out over it. `/api/status` counts both as `knxip.rx_softap_dropped` and `knxip.tx_softap_dropped`. The same counters also count what the protected access point of Access Point Mode does not carry (routing).
*   **Answers Only to Single Hosts:** A KNXnet/IP request names the address its answer goes to. If that is a broadcast or multicast address (for example `255.255.255.255`), the gateway sends no answer, instead of one to every host on the network, and a connect request with such an address as its control endpoint opens no tunnel. The one exception is a search that names the KNXnet/IP System Setup Multicast Address `224.0.23.12`, as the KNXnet/IP specification suggests for finding servers on other subnetworks: the search response goes to that group. `/api/status` counts the answers held back as `knxip.tx_no_host_dropped`.
*   **Access Point Mode (no network on site):** Instead of joining a Wi-Fi network, the stick can run its own WPA2 access point with a name and password you set — meant for work on site where there is no network to join. It then joins no network: a laptop joins the access point and reaches the gateway at `192.168.4.1`. KNXnet/IP search, description, tunnelling and device management run over it; KNXnet/IP routing does not, and the stick does not announce it there. This was tested with a KNXnet/IP client on Linux; ETS itself has not been tested over the access point yet. Set it up in the Wi-Fi dialog, see [Own Access Point](#alternative-own-access-point-no-network-on-site). Joining a network again (*Connect & Restart*, *Back to the stored network*, or Improv over USB) switches back to station mode; *Clear Wi-Fi Settings* deletes the access point settings together with the network. The password is never shown again. If it is lost, holding the push button for more than 2 seconds closes the protected access point until the next restart and opens the setup access point `TUL AP xxxx` instead — without KNXnet/IP — where a new password can be set. A TUL32 whose ethernet cable carries the gateway parks the radio as in station mode; the access point returns when the cable is pulled.
*   **Web-Based Wi-Fi Setup:** Click the status badge in the web dashboard to open the Wi-Fi configuration modal. Perform a live scan of nearby networks, select your SSID, and enter the password. The gateway will save the credentials and seamlessly reboot into client mode. The same dialog switches the stick to its own access point (Access Point Mode).
*   **Improv-WiFi Provisioning:** Alternatively, connect via Serial (USB) and provision Wi-Fi credentials straight from your browser. ImprovSerial runs concurrently during the first 120 seconds after boot. First-time provisioning is reliable even while the captive AP is broadcasting — the strongest matching access point is selected without a forced radio channel that would otherwise break the WPA2 handshake in the AP+STA window. Provisioning also works while a stored network is out of reach — within the same 120 seconds, before the fallback access point opens — and while the stick runs in Access Point Mode, which it then leaves for the provisioned network.
*   **OTA Firmware Update:** Two paths, both with MD5 verification: (a) **online update** from the manifest at [install.busware.de/ip4knx/](https://install.busware.de/ip4knx/) — one click in the dashboard pulls the latest firmware over HTTPS; (b) **manual upload** of any `firmware_*.bin` through the same dashboard. Both apply to the TUL and TUL32; the TULX32 installs firmware through its recovery system (see Supported Hardware).
*   **Dual-OTA Anti-Brick:** Two app partitions plus bootloader app-rollback. A freshly OTA'd partition stays `PENDING_VERIFY` for the first 30 s; if the new firmware crashes before then, the bootloader falls back to the previous partition on next boot. A restart requested in the dashboard during these 30 s, for example by saving Wi-Fi settings, waits until they are over.
*   **Programming Mode Toggle:** One-click ETS programming-mode activation from the dashboard / `/api/progmode` (no more reaching for the physical button during commissioning); see [Individual Address](#individual-address).
*   **NCN5130 Boot Self-Test:** Checks the UART link to the transceiver and the bus voltage (VBUS) on every boot and keeps checking while running; the power rails (V20V/VDD2/VBUS/VFILT), XTAL and the thermal warning are reported alongside. Visible on the dashboard and in `/api/status`.
*   **Web-based Status Dashboard:** Built-in web server displaying system uptime, network details, active tunneling slots, NCN transceiver state, OTA partition + state, and real-time KNX Bus Statistics (Bus Load, RX/TX Counters).
*   **Zero-Conf / mDNS:** Reach the gateway interface locally via `http://tul.local`. Both interfaces additionally announce a DHCP hostname of the form `tul-<MAC suffix>` — the same suffix the fallback AP carries — so a stick is recognisable in the router's lease list instead of showing up under a generic platform default.
*   **Hardware Watchdog:** Active Task Watchdog Timer (TWDT) and Wi-Fi connection monitoring.
*   **KNX-Stack Robustness:** Inbound KNXnet/IP frames are validated against malformed and truncated cEMI before they reach the TP bus, and the transmit path fails safe under heap/allocation pressure — hardening adopted from upstream OpenKNX robustness work. The management plane is bounded as well: property, memory and function-property services reject short APDUs before any length-derived read, refuse writes that claim more element data than the payload carries, and clamp every response against both its frame buffer and the NVM size.
*   **Build Versioning:** Git hash and build number displayed in serial output and `/api/status` JSON.

## 🎛 Supported Hardware

### Busware TUL (ESP32-C3)
*   **Shop:** the TUL sold in the shop today carries an ESP32-C6 — that is the TUL32 below
*   **MCU:** ESP32-C3
*   **Transceiver:** NCN5130 (Galvanically isolated via ISO7221)
*   **Flash:** 4MB
*   **Target Env:** `tul_esp32c3`
*   **Pins:** LED=4, Button=9, RX=20, TX=21 (UART_NUM_1)

### Busware TUL32 (ESP32-C6)
*   **Shop:** [shop.busware.de/tul](https://shop.busware.de/tul) — sold as "TUL" with ESP32-C6; ethernet and PoE are order options
*   **MCU:** ESP32-C6-MINI-1-N4
*   **Transceiver:** NCN5130 (Galvanically isolated via ISO7221)
*   **Flash:** 4MB
*   **Target Env:** `tul32_esp32c6`
*   **Pins:** LED=8, Button=9, RX=5, TX=4 (UART_NUM_1)
*   **Optional:** FPC header for a W5500 ethernet module (see Features)
*   **Partition layout:** `partitions_4mb_ota.csv` (otadata + app0 0x10000/0x1F0000 + app1 0x200000/0x1F0000 + coredump). Same layout for the TUL and the TUL32.

### Busware TULX32 (ESP32-C6, bus-powered)
*   **Shop:** [TULX – bus-powered TPUART module](https://shop.busware.de/product_info.php?products_id=11)
*   **MCU:** ESP32-C6
*   **Transceiver:** NCN5130; the board runs from the KNX bus and has no USB port
*   **Flash:** 4MB
*   **Target Env:** `tulx32_esp32c6`
*   **Pins:** LED=8, Button=14 (S1), RX=5, TX=4 (UART_NUM_1); console on UART0 via service header J1
*   **Power budget:** Wi-Fi TX power capped at 18 dBm, brownout detector disabled
*   **Partition layout:** `partitions_tulx32_recovery.csv` — one application slot (`ota_0`) plus a recovery system in `factory`, fixed at delivery
*   **Installation:** not from the web flasher; the recovery system installs the image over the network, see **https://install.busware.de/tulx/**. Updates go the same way: the dashboard's *Restart into Recovery* button, then *Check online* in the recovery; the in-app OTA endpoints refuse with 409 on this layout.

## 🚀 Installation

### Option A: Web Flasher (Easiest, no toolchain needed)
The hosted web flasher detects your hardware and flashes the factory image directly from the browser:

→ **https://install.busware.de/ip4knx/**

Works in Chrome, Edge, and Opera (browsers with Web Serial API) for the TUL and TUL32; the TULX32 has no USB port and is installed through its recovery (see Supported Hardware). Plug in the stick, hit *Install*, the page walks you through factory image + Wi-Fi provisioning (Improv) in one flow. After a subsequent firmware bump, the same page can update existing devices, but it resets their stored settings (Wi-Fi and KNX configuration); the in-device online update keeps them (see Features above).

### Option B: Local `esptool.py`
The `binaries/` directory is intentionally empty in a fresh checkout — factory images are build artifacts, not source. Generate one first and flash it:

```bash
./scripts/build_factory.sh tul32_esp32c6    # or tul_esp32c3
esptool --chip esp32c6 write-flash 0x0 binaries/factory_tul32_esp32c6.bin
# esptool < 5.0 spells this: esptool.py --chip esp32c6 write_flash 0x0 ...
```

### Option C: Build from Source (PlatformIO)
This project uses PlatformIO. The required `knx` and `tpuart` libraries are vendored (included locally in `lib/`) to ensure the applied hardware patches remain stable.

1. Install [PlatformIO](https://platformio.org/).
2. Open the `tul-knx-gateway` folder.
3. Build and upload:
   ```bash
   pio run -e tul_esp32c3 -t upload
   # OR
   pio run -e tul32_esp32c6 -t upload
   ```
4. **TULX32:** `pio run -e tulx32_esp32c6` only builds; the image to install is `firmware.bin`. Every cable target (`upload`, `erase`, `erase_upload`, `uploadfs`, `uploadfsota`) is refused in this environment, so that the recovery bootloader and the recovery system stay intact. Install `.pio/build/tulx32_esp32c6/firmware.bin` through the recovery system (*Install from a file*). A full image with `scripts/build_factory.sh tulx32_esp32c6` needs the recovery binaries, which are not part of this repository.

## ⚙️ Initial Setup
For the first setup over Wi-Fi, the firmware offers an "Installer Mode":

1. **Plug the TUL stick into a USB port or power bank.**
2. **Connect to the Gateway:** If no Wi-Fi credentials are saved (factory state), the gateway will immediately broadcast an open Wi-Fi network named `TUL AP xxxx` (the last four hex digits of its MAC). Connect to this network with your smartphone or laptop.
3. **Captive Portal:** A sign-in prompt should automatically appear (Captive Portal), redirecting you to the gateway's web dashboard. If it doesn't, manually open `http://192.168.4.1` in your browser.
4. **Configure Wi-Fi:** Click on the "AP Mode Active" badge in the top right corner. A modal will open. Click "Scan Wi-Fi Networks", select the target Wi-Fi, enter the password, and hit "Connect & Restart". The device will save the credentials, disable the AP, and reboot into your local network.
5. **Manual AP Override:** Press and hold the push button for more than 2 seconds to open the access point at any time. The gateway then leaves your Wi-Fi network and stays in AP mode until you store a network (*Connect & Restart*) or restart it; KNXnet/IP is not available meanwhile unless an ethernet cable carries the gateway. In Access Point Mode the button closes the protected access point the same way, until the next restart.

### Alternative: Wired Ethernet (TUL32 with W5500 module)
With the W5500 module fitted, no Wi-Fi setup is needed:
1. **Connect the ethernet cable before powering the stick.** At boot the gateway waits briefly for a link and a DHCP lease; if the cable carries it, the Wi-Fi radio stays off and no access point is opened.
2. **Find the address** in your router's DHCP lease list (the stick registers as `tul-<4 hex digits>`) or open `http://tul.local`.
3. **Optional Wi-Fi fallback:** store Wi-Fi credentials through the dashboard — the scan wakes the radio, "Connect & Restart" restarts the gateway, and the cable takes over again. If the cable is pulled later, the gateway continues on Wi-Fi under its Wi-Fi address.

A stick without Wi-Fi credentials that boots without a cable opens its setup access point. Once the cable is plugged in and has its address, the gateway closes the setup access point — at once if no client is connected to it, otherwise as soon as the last client leaves. An access point opened with the button stays open until the next restart.

### Alternative: Own Access Point (no network on site)
Where there is no Wi-Fi network to join, the stick can run its own protected access point instead:
1. **Open the Wi-Fi dialog** (click the status badge) — in the setup access point `TUL AP xxxx` right after flashing, or over your network — and choose *Own access point*.
2. **Set name and password:** keep or change the name (default `TUL KNX xxxx`, with the same four hex digits as the setup access point), enter a password of 8 to 63 characters (ASCII, no umlauts) and press *Save & Restart*. An empty name keeps the stored one (or the default); an empty password keeps a stored one — the first time, a password is required.
3. **Connect:** join the access point with that password and open `http://192.168.4.1`. KNXnet/IP search is answered over the access point; a tool that does not search can use `192.168.4.1` directly. Only tunnelling runs here, no routing. Up to four devices can join at a time. There is no internet access behind this access point, and a laptop or phone may point that out.
4. **Back to a network:** in the same dialog, *Join a Wi-Fi network* → *Connect & Restart*, or *Back to the stored network*; Improv over USB works as well.

A scan for networks from the access point takes the radio off its channel for a few seconds; a tunnel open meanwhile can miss a reply.

### Alternative: Improv-WiFi Provisioning via USB
During the first 120 seconds after powering on, you can also provision Wi-Fi credentials via USB:
*   **Web-Serial:** Open the web flasher at [install.busware.de/ip4knx/](https://install.busware.de/ip4knx/) and connect to the device. The Improv handshake happens after the install step (or skip the flash and just provision an already-flashed stick).
*   **CLI Script:** Highly useful for automated setups or debugging:
    ```bash
    pip install pyserial
    python3 scripts/test_improv.py --port /dev/ttyACM0 --ssid 'My_WiFi_Network' --password 'SuperSecret123'
    ```

## Individual Address

ip4knx starts with the individual address `15.15.0`. Tunneling works with it; KNXnet/IP routing starts only once the stick has a different address, and the tunnel addresses follow the stick's line (see [Tunnel addresses](HowToHomeAssistant.md#tunnel-addresses)). Routing forwards main groups 14–31 only: main groups 0–13 would need a filter table, and without an ETS application the stick has none.

There is no ETS application (product database entry) for ip4knx, and the dashboard has no address field. The stick accepts an address in two ways:

*   **ETS, in programming mode:** Start programming the individual address in ETS, then switch programming mode on — *Programming Mode → Toggle* in the dashboard, or a short press (under 2 seconds) of the push button (S1 on the TULX32). Tested with ETS 6.4.1, one product with mask version 091A (KNXnet/IP router) as a placeholder in the project, and the stick's own tunnel as the connection; other placeholder products, other ETS versions and programming through another interface on the line are untested. Besides the address, ETS writes the placeholder's name and IP settings (friendly name, routing multicast address, TTL) into the stick and restarts it, so the stick is listed under that name afterwards.
*   **KNXnet/IP device management:** Write `PID_KNX_INDIVIDUAL_ADDRESS` (PID 52) of the KNXnet/IP parameter object.

The address is stored and survives a restart. *Stored Configuration → Reset* in the dashboard deletes it together with the tunnel addresses, the routing settings and the name ETS wrote, and restarts the stick with `15.15.0`.

## 🏠 Connecting Home Assistant

The built-in Home Assistant KNX integration connects to ip4knx directly through a KNXnet/IP tunnel — **no knxd and no add-on required.** See **[HowToHomeAssistant.md](HowToHomeAssistant.md)** for the setup, the tunnel addresses the stick hands out, and troubleshooting.

## 🏠 Connecting FHEM (without knxd)

ip4knx speaks KNXnet/IP tunneling and routing, so [FHEM](https://fhem.de/) can talk to it **directly via its `KNXIO` module — no `knxd` required.** See **[HowToFHEM.md](HowToFHEM.md)** for the step-by-step tunneling (Mode H) / routing (Mode M) setup and verification.

## 🔧 Utilities

### Build Factory Binary
Create combined factory images for ESP WebFlashTools:
```bash
./scripts/build_factory.sh tul_esp32c3   # For TUL (ESP32-C3)
./scripts/build_factory.sh tul32_esp32c6 # For TUL32 (ESP32-C6)
./scripts/build_factory.sh tulx32_esp32c6 # For TULX32 (needs the recovery binaries, not part of this repository)
```
Output: `binaries/factory_*.bin` (ready for flashing at 0x0000)

### Verify Factory Image
Automated verification script that tests the complete deployment workflow:
```bash
./scripts/verify_factory_image.sh \
    --target tul32_esp32c6 \
    --ssid 'MyWiFi' \
    --password 'Secret123' \
    [--port /dev/ttyACM0]  # Optional: auto-detected if not specified
```

The script performs:
1. **Flashing** - Writes factory binary to device
2. **WiFi Provisioning** - Sends credentials via ImprovSerial
3. **Web Dashboard Check** - Verifies HTTP/API endpoints
4. **KNX Test** - Sends a test telegram with `knxtool`; skipped when `knxtool` is missing or `/api/status` reports `knx_configured: false`

### Python Test Scripts
```bash
# WiFi provisioning via CLI
python3 scripts/test_improv.py --ssid 'MyWiFi' --password 'Secret123' --validate

# Scan available networks
python3 scripts/test_improv.py --scan

# Device info
python3 scripts/test_improv.py --info

# KNX/IP diagnostic & bidirectional test
python3 scripts/test_knx_ip_bidirectional.py --diagnose 192.168.1.50

# Tunnel source-address validation regression test
# (opens two tunnels, sends a frame with spoofed source from one,
# verifies the gateway rewrites it to the assigned IA before broadcasting)
python3 scripts/test_tunnel_source.py --host 192.168.1.50
```

## 🤝 Credits
This project heavily relies on the [OpenKNX](https://github.com/OpenKNX) library stack, which provides the robust KNX TP1 and IP protocol implementation.

## 📄 License
ip4knx is licensed under the GNU General Public License v3.0, see [LICENSE](LICENSE). The two OpenKNX libraries it builds on, the `knx` stack and `TPUart` (patched and vendored in `tul-knx-gateway/lib/`), are GPL-3.0 as well.
