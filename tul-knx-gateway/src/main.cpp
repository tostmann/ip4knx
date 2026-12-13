#include <Network.h>
#include <Arduino.h>
#include <WiFi.h>
#include <EEPROM.h>   // the KNX stack stores its configuration there (/api/knx/reset)
#include <DNSServer.h>
#include "version.h"
#include <knx.h>
#ifndef DISABLE_IMPROV
#include "ImprovWiFiLibrary.h"
#endif
#include "nvs_flash.h"
#include "nvs.h"      // the operating-mode setting (namespace "wifimode")
#include "busware/usb_reset_guard.h"
#include <esp_system.h>   // esp_reset_reason()

#include <ESPAsyncWebServer.h>
#include <ESPmDNS.h>
#include <mdns.h>          // mdns_netif_action()
#include <Update.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <esp_ota_ops.h>
#include "index_html.h"
#include <knx/bau091A.h>
#include <knx/ip_data_link_layer.h>

#include <TPUart/Interface/ESP32.h>
#include <TPUart/Types.h>   // U_INT_REG_RD_REQ_ACR0 / ACR0_FLAG_* for the ACR0 readback

#include <esp_mac.h>   // esp_read_mac() — every target, not just the W5500 ones
#include <esp_wifi.h>  // esp_wifi_set_max_tx_power() for the TULX32 cap

// One DHCP identity for the whole device. Without this a stick shows up in the
// router's lease list under the platform default: the Arduino ETH class sets no
// hostname at all, so the ethernet netif keeps lwIP's "espressif", and WiFi
// reports "esp32c6-…". The suffix is the one the fallback AP already uses
// ("TUL AP D501"), so the same stick is recognisable on the wire, over WiFi and
// in the AP list.
static const char* deviceHostname() {
    static char name[16] = {0};
    if (name[0] == 0) {
        uint8_t m[6] = {0};
        // ESP_MAC_WIFI_SOFTAP is what the AP name is built from (base MAC + 1).
        // Not esp_efuse_mac_get_default(): on the C6 that hands back the middle
        // of the EUI-64 form.
        if (esp_read_mac(m, ESP_MAC_WIFI_SOFTAP) == ESP_OK) {
            snprintf(name, sizeof(name), "tul-%02x%02x", m[4], m[5]);
        } else {
            snprintf(name, sizeof(name), "tul");
        }
    }
    return name;
}

// === Operating mode: join a Wi-Fi network, or run the stick's own access point
// "Access point" is for installers on site with no network to join: the stick
// runs a WPA2 access point with a key the user set, and KNXnet/IP tunnelling
// runs over it — ETS on a laptop that joins it. It is a mode of its own, not a
// fallback: no station runs beside it, so nothing takes the radio off the
// access point's channel and there is no second interface to forward between.
// The open setup access point ("TUL AP xxxx") stays what it was: setup only,
// with KNXnet/IP dropped there (esp32_platform.cpp).
//
// The setting lives in NVS and takes effect at the next start; the web UI
// restarts after saving it. An erased NVS (TULX factory reset) reads as
// "station", the state every stick ships in.
#define WIFI_MODE_NVS_NS "wifimode"
enum WifiOpMode : uint8_t { WIFI_OP_STATION = 0, WIFI_OP_ACCESS_POINT = 1 };

// NVS says "access point" and holds a valid key. Cleared at runtime only when
// Improv provisions a network, which is the user choosing the station.
static volatile bool apOpConfigured = false;
// Name and key of the protected access point. Written once in setup(), before
// anything that reads them runs; a change goes to NVS and needs a restart.
static String apOpSsid;
static String apOpPsk;
// For the web UI, whatever the mode: the stored access point name (or the
// default one) and whether a valid key is stored. Also written once in setup().
static String apStoredSsid;
static bool   apKeyStored = false;
// The station network stored in the driver, read once in setup(), so the web
// UI can offer the way back from the access point to it.
static String staStoredSsid;
// True only while the radio runs the protected access point. The lwIP thread
// reads it through knxUseSoftAp(), so it is cleared before any open access
// point goes up and set only once the driver reports the key in place.
static volatile bool apOperating = false;

// WPA2 passphrase: 8 to 63 printable ASCII characters (IEEE 802.11i).
static bool apPassphraseValid(const String& p) {
    if (p.length() < 8 || p.length() > 63) return false;
    for (size_t i = 0; i < p.length(); i++) {
        const uint8_t c = (uint8_t)p[i];
        if (c < 0x20 || c > 0x7E) return false;
    }
    return true;
}

// SSID: 1 to 32 octets without control characters.
static bool apSsidValid(const String& s) {
    if (s.length() < 1 || s.length() > 32) return false;
    for (size_t i = 0; i < s.length(); i++) {
        const uint8_t c = (uint8_t)s[i];
        if (c < 0x20 || c == 0x7F) return false;
    }
    return true;
}

// Same suffix as the setup access point "TUL AP xxxx", but a name of its own:
// a laptop that remembers the open setup network must not take the protected
// one for it.
static String defaultOperatingApSsid() {
    uint8_t m[6] = {0};
    char buf[16];
    if (esp_read_mac(m, ESP_MAC_WIFI_SOFTAP) == ESP_OK) {
        snprintf(buf, sizeof(buf), "TUL KNX %02X%02X", m[4], m[5]);
    } else {
        snprintf(buf, sizeof(buf), "TUL KNX");
    }
    return String(buf);
}

// Stored name and key, whatever the mode. Either may be empty.
static void wifiModeRead(uint8_t& mode, String& ssid, String& psk) {
    mode = WIFI_OP_STATION;
    ssid = "";
    psk = "";
    nvs_handle_t h;
    if (nvs_open(WIFI_MODE_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;   // never saved: station
    }
    char s[33] = {0};
    char k[64] = {0};
    size_t sl = sizeof(s);
    size_t kl = sizeof(k);
    nvs_get_u8(h, "mode", &mode);
    if (nvs_get_str(h, "ssid", s, &sl) == ESP_OK) ssid = s;
    if (nvs_get_str(h, "psk", k, &kl) == ESP_OK) psk = k;
    nvs_close(h);
}

static void wifiModeLoad() {
    uint8_t mode;
    String ssid, psk;
    wifiModeRead(mode, ssid, psk);
    apStoredSsid = apSsidValid(ssid) ? ssid : defaultOperatingApSsid();
    apKeyStored = apPassphraseValid(psk);
    if (mode != WIFI_OP_ACCESS_POINT) {
        return;
    }
    if (!apPassphraseValid(psk)) {
        // Never written that way by this firmware; refuse rather than open up.
        Serial.println("Access point mode: no valid key stored - running as station");
        return;
    }
    apOpSsid = apSsidValid(ssid) ? ssid : defaultOperatingApSsid();
    apOpPsk = psk;
    apOpConfigured = true;
}

// ssid/psk nullptr = keep what is stored.
static bool wifiModeSave(uint8_t mode, const char* ssid, const char* psk) {
    nvs_handle_t h;
    if (nvs_open(WIFI_MODE_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_u8(h, "mode", mode);
    if (err == ESP_OK && ssid) err = nvs_set_str(h, "ssid", ssid);
    if (err == ESP_OK && psk) err = nvs_set_str(h, "psk", psk);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

static bool wifiModeErase() {
    nvs_handle_t h;
    if (nvs_open(WIFI_MODE_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_erase_all(h);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

// Start the protected access point. KNXnet/IP may use it only once the radio
// really runs it with the key: the flag follows what the driver reports, not
// what was asked for.
static bool startOperatingAp(const char* why) {
    apOperating = false;
    Serial.printf("Access point mode: starting \"%s\" (%s)\n", apOpSsid.c_str(), why);
    WiFi.setAutoReconnect(false);   // no station in this mode; nothing may start one
    WiFi.mode(WIFI_AP);
    bool ok = WiFi.softAP(apOpSsid.c_str(), apOpPsk.c_str());
    wifi_config_t conf = {};
    ok = ok && esp_wifi_get_config(WIFI_IF_AP, &conf) == ESP_OK &&
         conf.ap.authmode != WIFI_AUTH_OPEN;
    if (!ok) {
        Serial.println("Access point mode: the protected access point did not come up");
        return false;
    }
    // WiFi.mode() started the access point with the configuration stored last,
    // which may be the open setup network; softAP() put the key in only after
    // that. Whoever joined in between goes, and comes back with the key.
    esp_wifi_deauth_sta(0);
    apOperating = true;
    Serial.printf("Access point mode: WPA2, IP %s, KNXnet/IP tunnelling over the access point\n",
                  WiFi.softAPIP().toString().c_str());
    return true;
}

// KNXnet/IP runs over the SoftAP only while it is the protected access point,
// never over the open setup network. Called by the KNX platform layer (weak
// symbol in esp32_platform.cpp), also from the lwIP thread: a flag read.
bool knxUseSoftAp() {
    return apOperating;
}

#ifdef W5500_ETH
#include <ETH.h>
#include <driver/spi_master.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_eth.h>
#include <esp_efuse.h>
#include <esp_efuse_table.h>

// === Optional W5500 ethernet (TUL32 FPC add-on) =============================
// The module is optional, so this is a runtime probe, not a build variant:
// ETH.begin() reads the W5500 chip version through esp_eth_driver_install and
// returns false when no chip answers. One binary serves both boards.
//
// Netif priority matters here. ESP_NETIF_INHERENT_DEFAULT_WIFI_STA has
// route_prio 100 and ..._ETH only 50, so with both interfaces up the default
// netif — and with it the IGMP join behind Esp32Platform::setupMultiCast(),
// which joins on IP4_ADDR_ANY — would stay on WiFi even with the cable
// plugged in. Raising ETH above the STA makes the wire win whenever it has a
// link, and esp_netif falls back to WiFi by itself when it does not.
#define ETH_ROUTE_PRIO 120

// Boot-time windows for the cable decision. The link wait is paid on every
// boot of a module-equipped stick with no cable plugged, so keep it short; the
// DHCP wait only runs once a link is actually there.
#define ETH_LINK_WAIT_MS 3000
#define ETH_DHCP_WAIT_MS 8000
// How long a radio the web UI woke up stays on without a connect following.
#define WIFI_REPARK_MS   120000

static bool ethPresent = false;    // W5500 answered → driver installed

// Which interface the KNX stack is speaking on. Tracked rather than derived per
// call so a change can be acted on exactly once.
enum ActiveIf { IF_NONE, IF_ETH, IF_WIFI };
static ActiveIf activeIf    = IF_NONE;
static uint32_t lastIfCheck = 0;

static const char* activeIfName(ActiveIf i) {
    return i == IF_ETH ? "ethernet" : i == IF_WIFI ? "wifi" : "none";
}

// True while ethernet is the interface KNX should be speaking on. The KNX
// platform layer calls this (weak symbol in esp32_platform.cpp) to report the
// right IP/mask/gateway/MAC in search responses and HPAI structures.
bool knxUseEthernet() {
    return ethPresent && ETH.linkUp() && ETH.localIP() != IPAddress((uint32_t)0);
}

// "Carrying the gateway" means associated AND holding an address — a STA can
// sit in WL_CONNECTED with 0.0.0.0 after a lost DHCP lease. In the operating
// mode "access point" the running protected access point carries it.
static ActiveIf currentActiveIf() {
    if (knxUseEthernet()) {
        return IF_ETH;
    }
    if (apOperating) {
        return IF_WIFI;
    }
    if (WiFi.status() == WL_CONNECTED && (uint32_t)WiFi.localIP() != 0) {
        return IF_WIFI;
    }
    return IF_NONE;
}

// Give the ethernet interface the busware MAC burnt into eFuse CUSTOM_MAC
// (BLOCK3) during production test, instead of the address ETH.begin() derives
// from the Espressif base MAC (base+eth_index with the locally-administered bit
// set — a0:f2:… becomes a2:f2:…). Devices then appear on the wire under the
// OUI they were sold with, and DHCP reservations survive a firmware change.
// A board without a burnt CUSTOM_MAC keeps the derived address.
static bool applyBuswareEthMac() {
    // Read the 48-bit field straight out of BLOCK3. esp_efuse_mac_get_custom()
    // is the wrong door on the C6: it hands back the first six bytes of the
    // EUI-64 form, so aa:bb:cc:dd:ee:ff comes out as aa:bb:cc:ff:fe:dd.
    uint8_t mac[6] = {0};
    if (esp_efuse_read_field_blob(ESP_EFUSE_USER_DATA_MAC_CUSTOM, mac, 48) != ESP_OK) {
        return false;
    }
    // An unburnt field reads as all-zero; so does a malformed one. Either way
    // there is no busware identity here, so keep the derived address.
    bool allZero = true;
    for (int i = 0; i < 6; i++) {
        if (mac[i]) { allZero = false; break; }
    }
    if (allZero || (mac[0] & 0x01)) {   // no multicast bit in a device MAC
        return false;
    }
    esp_eth_handle_t h = ETH.handle();
    esp_netif_t* nif = ETH.netif();
    if (!h || !nif) {
        return false;
    }
    // Both layers have to agree: the MAC driver answers ARP from its own copy,
    // esp_netif hands its copy to lwIP. Neither accepts the change while the
    // interface is running.
    esp_eth_stop(h);
    bool ok = esp_eth_ioctl(h, ETH_CMD_S_MAC_ADDR, mac) == ESP_OK;
    ok = (esp_netif_set_mac(nif, mac) == ESP_OK) && ok;
    esp_eth_start(h);
    return ok;
}

static void initEthernet() {
    // A board without the module is the normal case, not a fault. Muting the
    // driver tags for the probe keeps three red esp_eth/w5500 chip-ID errors
    // out of every boot log on the far more common unpopulated board; the
    // plain-language line below says the same thing without alarming anyone.
    esp_log_level_set("w5500.mac", ESP_LOG_NONE);
    esp_log_level_set("esp_eth", ESP_LOG_NONE);

    // SPI2 is the only general-purpose SPI host on the C6; SPI0/1 serve flash.
    ethPresent = ETH.begin(ETH_PHY_W5500, 1, W5500_CS, W5500_INT, W5500_RST,
                           SPI2_HOST, W5500_SCLK, W5500_MISO, W5500_MOSI, 20);

    esp_log_level_set("w5500.mac", ESP_LOG_ERROR);
    esp_log_level_set("esp_eth", ESP_LOG_ERROR);

    if (!ethPresent) {
        // ETH.begin() has no spi_bus_free() on its error path, so the bus would
        // stay initialised for a chip that is not there. Hand it back.
        spi_bus_free(SPI2_HOST);
        Serial.println("Ethernet: no W5500 on the FPC header - WiFi only");
        return;
    }
    // The Arduino ETH class never sets one, so without this the lease shows
    // lwIP's "espressif". Set before the link comes up, i.e. before the first
    // DHCP DISCOVER goes out.
    ETH.setHostname(deviceHostname());
    ETH.setRoutePrio(ETH_ROUTE_PRIO);
    bool ownMac = applyBuswareEthMac();
    Serial.printf("Ethernet: W5500 detected, MAC %s (%s)\n",
                  ETH.macAddress().c_str(),
                  ownMac ? "busware eFuse" : "derived");
}
#endif // W5500_ETH

static bool     wifiOffForEth = false; // radio parked because the cable carries us
static uint32_t wifiResumedAt = 0;     // millis() of the last resume, 0 = none

// Watchdog state lives below loop(); resume needs to prime it.
extern bool     wasConnected;
extern uint32_t wifiDownSince;
extern uint32_t lastReconnectKick;

#include <esp_mac.h>   // esp_read_mac() — needed on every target, not just W5500 ones

// The device's station MAC. WiFi.macAddress() asks the (possibly powered-down)
// radio and answers 00:00:00:00:00:00 once it is parked; the address itself is
// a chip property, so read it from efuse and keep reporting it either way.
static String deviceMacString() {
    uint8_t m[6] = {0};
    if (esp_read_mac(m, ESP_MAC_WIFI_STA) != ESP_OK) {
        return WiFi.macAddress();
    }
    char buf[18];
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
             m[0], m[1], m[2], m[3], m[4], m[5]);
    return String(buf);
}

// Radio off, credentials kept. The pair to wifiRadioResume().
static void wifiRadioPark(const char* why) {
    if (wifiOffForEth) return;
    Serial.printf("WiFi: radio off (%s)\n", why);
    apOperating = false;   // the protected access point goes down with the radio
    esp_netif_t* const netifs[] = {esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"),
                                   esp_netif_get_handle_from_ifkey("WIFI_AP_DEF")};
    if (WiFi.getMode() & WIFI_MODE_AP) {
        // The protected access point. disconnect() below would not stop it: it
        // fails at esp_wifi_disconnect() without a station and never gets to
        // switching the radio off. The stored credentials stay either way.
        WiFi.mode(WIFI_OFF);
    } else {
        WiFi.disconnect(true /*wifioff*/, false /*keep stored credentials*/);
    }
    // That destroyed both WiFi interfaces. mDNS keeps a pointer to every
    // interface it has seen and drops it only when the station disconnects or
    // the access point stops. A radio that was on for a scan sends neither, and
    // mDNS would use the freed memory at the next radio start (load access
    // fault in its task). Tell it now that they are gone, so that it cannot
    // look them up again.
    for (esp_netif_t* gone : netifs) {
        if (gone) {
            mdns_netif_action(gone, (mdns_event_actions_t)(MDNS_EVENT_DISABLE_IP4 | MDNS_EVENT_DISABLE_IP6));
        }
    }
    wifiOffForEth = true;
    wifiResumedAt = 0;
}

// Bring the radio back up after the cable was the only interface. Used when
// the link drops and when the web UI needs to scan or re-provision WiFi.
//
// autoConnect=false powers the radio without starting a connection. A caller
// that is about to call WiFi.begin(ssid, pass) itself MUST use it: begin()
// here would leave the STA in "connecting", and esp_wifi_set_config then
// refuses the new credentials ("sta is connecting, cannot set config") — the
// web UI would report success and reboot into the old network.
static void wifiRadioResume(const char* why, bool autoConnect = true) {
    if (!wifiOffForEth) return;
    wifiOffForEth = false;
    wifiResumedAt = millis();
    Serial.printf("WiFi: radio back on (%s)\n", why);
    // Prime the watchdog to "down, just started": the first sample then logs
    // the up-transition instead of a spurious "link down" warning.
    wasConnected      = false;
    wifiDownSince     = 0;
    lastReconnectKick = 0;
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(WIFI_PS_NONE);   // C6 rule: before every begin()
    WiFi.setAutoReconnect(true);
    if (autoConnect) {
        WiFi.begin();              // stored credentials, if any
    }
}

#ifdef W5500_ETH
extern bool isApMode;   // defined further down with the rest of the AP state

// Nothing carries the gateway any more: bring the radio back the way the
// operating mode wants it. The station path is wifiRadioResume(); the scan
// and connect paths of the web UI keep using that one in either mode, since
// they need the station.
static void wifiRadioResumeForOperation(const char* why) {
    if (!apOpConfigured) {
        wifiRadioResume(why);
        return;
    }
    // An open setup AP is left alone: the button opened it until the next
    // restart (the way back in when the key is lost), or it stands in for a
    // protected access point that did not come up. Its closing the protected
    // one is exactly what makes "nothing carries" true here.
    if (apOperating || isApMode) return;
    // Otherwise also when the radio was not parked: the web UI may have woken
    // the station for a scan, and that station is not the access point.
    wifiOffForEth = false;
    wifiResumedAt = 0;   // not a wake-up for the web UI: nothing to park again later
    Serial.printf("WiFi: radio back on (%s)\n", why);
    if (!startOperatingAp(why)) {
        // Not to be left without any network: the stored one, if there is one.
        wifiOffForEth = true;
        wifiRadioResume(why);
    }
}
#endif

AsyncWebServer server(80);
bool improvConnected = false;
#ifndef DISABLE_IMPROV
ImprovWiFi improvSerial(&Serial);

void onImprovWiFiErrorCb(ImprovTypes::Error err) {
    Serial.printf("Improv error: %d\n", err);
}

void onImprovWiFiConnectedCb(const char *ssid, const char *password) {
    Serial.printf("Improv Connected! SSID: %s\n", ssid);
    improvConnected = true;
}

// Improv connects through the library's own logic (strongest BSSID, ...), but a
// cable-carried gateway has its radio parked. Resume it first, as the web UI
// does, without auto-connect: begin() with the stored network would race the
// new credentials. wifiOffForEth and power save are then right while the
// station comes up, and loop() parks the radio again while the cable carries.
static improv_wifi_busware::ArduinoWiFiBackend improvConnectBackend;

// Defined further down with the rest of the AP state.
extern bool isApMode;
extern bool apModeIsFallback;
extern uint32_t lastFallbackRetry;

// Stops the station and keeps it stopped. With a stored network out of reach
// the core auto-reconnect retries it back to back (NO_AP_FOUND counts as
// reconnectable), so the station is "connecting" nearly all the time. While it
// is, scans and esp_wifi_set_config are refused ("sta is connecting, cannot
// set config"), and a SoftAP on the same radio is off its channel most of the
// time. WiFi.disconnect() only waits while the station is *connected*, so it
// returns before the driver has dropped an attempt in flight: wait for that
// here, probing with the stored config, and look again a moment later in case
// the core's one-time retry after the first failure started a new attempt.
// Auto-reconnect is left off; callers switch it back on where that is right.
// The fallback AP's next try (loop()) is pushed back as well, so it cannot
// start a new attempt right behind this one, e.g. between here and the
// caller's WiFi.begin().
static void quietStation(uint32_t maxMs = 3000) {
    WiFi.setAutoReconnect(false);
    lastFallbackRetry = millis();
    wifi_config_t cfg;
    if (esp_wifi_get_config(WIFI_IF_STA, &cfg) != ESP_OK) {
        return;   // station not initialised: nothing in flight
    }
    const uint32_t start = millis();
    do {
        esp_wifi_disconnect();
        delay(50);
        if (esp_wifi_set_config(WIFI_IF_STA, &cfg) != ESP_ERR_WIFI_STATE) {
            delay(200);   // let the disconnect event run through the core
            if (esp_wifi_set_config(WIFI_IF_STA, &cfg) != ESP_ERR_WIFI_STATE) {
                return;
            }
        }
    } while (millis() - start < maxMs);
    Serial.println("WiFi: station still busy, going on anyway");
}

// Improv provisioned a network while the stick ran its own access point: that
// is the user choosing the station. Switch over at once, the way the fallback
// AP leaves when its network returns; the watchdog in loop() then sees the
// link come up and rejoins the routing group on the station.
static void leaveOperatingApForStation() {
    apOperating = false;
    apOpConfigured = false;
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    wasConnected = false;
    wifiDownSince = 0;
    lastReconnectKick = 0;
    Serial.println("Access point mode: left for the network Improv provisioned");
}

static bool onImprovConnectWiFi(const char *ssid, const char *password) {
    wifiRadioResume("Improv is (re)configuring WiFi", false);
    // A stored network out of reach kept the station "connecting", and Improv
    // reported "Unable to connect" even for a network in reach: the backend's
    // scan and esp_wifi_set_config were refused. Stop the station first.
    quietStation();
    WiFi.setSleep(WIFI_PS_NONE);     // C6 rule: before every begin()
    const bool ok = improvConnectBackend.tryConnect(ssid, password);
    if (ok && apOpConfigured) {
        // Stored, so the next start is a station as well. A network
        // provisioned in the early Improv window, before setup() opens the
        // access point, keeps setup() from opening it at all.
        if (!wifiModeSave(WIFI_OP_STATION, nullptr, nullptr)) {
            Serial.println("Access point mode: could not store the station mode");
        }
        if (apOperating) {
            leaveOperatingApForStation();
        } else {
            apOpConfigured = false;
        }
        return ok;
    }
    if (!ok && apOperating) {
        // The protected access point carries on alone. tryConnect() switched
        // the station on; a station retrying a network out of reach would take
        // the radio off the access point's channel again and again.
        quietStation();
        WiFi.mode(WIFI_AP);
        return ok;
    }
    // In the fallback AP it stays off: loop() retries the network itself.
    WiFi.setAutoReconnect(!(isApMode && apModeIsFallback));
    return ok;
}

#ifdef W5500_ETH
// Improv 0x02/0x07: a W5500 that carries the gateway counts as connected, so
// ESP Web Tools offers "Visit device" instead of asking for Wi-Fi settings.
static bool onImprovWiredInterface(char *ip, size_t len) {
    if (!ethPresent) return false;
    snprintf(ip, len, "%s", knxUseEthernet() ? ETH.localIP().toString().c_str() : "");
    return true;
}
#endif
#endif

uint32_t bootTime = 0;
bool isApMode = false;
// True only for the *involuntary* fallback AP (boot window expired with no
// WiFi). Onboarding (no creds) and button-started APs leave this false: they
// are deliberate and must not be auto-exited when a stale STA re-associates.
bool apModeIsFallback = false;
// Last try at the stored network while in the fallback AP (see loop()).
uint32_t lastFallbackRetry = 0;
// True only for the onboarding AP setup() opens when it found neither stored
// credentials nor a cable with an address. A cable that gets its address later
// makes it pointless, so loop() closes it then (W5500 build) — unless somebody
// is connected to it.
bool apModeIsOnboarding = false;
// Authorizes /api/wifi/connect while in AP mode. True for onboarding (no creds)
// and button-started APs; false for the involuntary fallback AP, where the open
// AP + stored creds would otherwise let an RF-range attacker relocate the device
// onto their own network. A physical button long-press re-authorizes it (proves
// presence) so a moved device can still be reprovisioned via the captive portal.
bool apConnectAuthorized = false;
bool pendingReboot = false;
uint32_t rebootTime = 0;
// A fresh update is on probation until the rollback gate in loop() confirms it.
// A restart before that takes the bootloader back to the previous version, so a
// restart the web UI asks for waits until then. Installing another image ends
// the probation: the confirmation would go to that one, which has its own ahead.
static volatile bool updateOnProbation = false;

// A new or erased station network, handed from the web handlers to loop(). To
// store it the station has to leave the network it is on, and a request that
// came in over that network then lost its TCP connection inside the handler:
// the answer never arrived, and AsyncTCP went on with a connection lwIP had
// freed (assert or access fault). So the handlers only answer, and loop()
// stores or erases the network right before the restart that applies it.
enum StaChange : uint8_t { STA_KEEP = 0, STA_STORE, STA_ERASE };
static volatile uint8_t staChange = STA_KEEP;
static char staChangeSsid[33];   // both written before staChange is set
static char staChangePsk[65];

static void applyStaChange() {
    const uint8_t change = staChange;
    if (change == STA_KEEP) return;
    staChange = STA_KEEP;
    // It takes a running station, which neither the protected access point nor
    // a radio parked for the cable has, and one that is not connecting, or the
    // driver refuses the new settings. Nothing connects here any more. The
    // request has been answered, so a failure gets a second try.
    bool ok = false;
    for (int attempt = 0; attempt < 2 && !ok; attempt++) {
        if (!WiFi.STA.begin()) continue;
        quietStation();
        ok = change == STA_STORE
                 ? WiFi.STA.connect(staChangeSsid, staChangePsk, 0, nullptr, false /* store only */)
                 : WiFi.disconnect(false /* radio stays on */, true /* erase */, 1000);
    }
    Serial.printf("WiFi: stored network %s%s\n", change == STA_STORE ? "replaced" : "erased",
                  ok ? "" : ": FAILED");
}
uint32_t buttonPressStart = 0;
bool buttonState = HIGH;

// Prog-button debounce. 30 ms is far above any electrical disturbance on the
// shared RXD0 line and far below a human press.
#define BTN_DEBOUNCE_MS   30UL
#define BTN_PRESS_MIN_MS  50UL
DNSServer dnsServer;
const byte DNS_PORT = 53;

// M5: outcome of the NCN self-test, surfaced in /api/status so a FAIL is
// visible beyond the serial console.
//
// This is no longer a boot snapshot: the TPUart stack retries the handshake for
// as long as it is uninitialized, so a stick that started without bus power
// connects on its own once the bus is live — and the status the user sees has to
// follow that. loop() refreshes the code once a second; the async_tcp status
// handler turns it into text. Kept as a byte rather than a char[40] precisely
// because of that cross-task access: a byte store is atomic on RV32, a 40-char
// copy read concurrently by the web task is not.
enum NcnSelfTest : uint8_t {
    NCN_ST_PENDING = 0,
    NCN_ST_OK,
    NCN_ST_OK_NO_VBUS,
    NCN_ST_NO_UART,
    NCN_ST_NO_DL,
};
volatile uint8_t ncnSelfTest = NCN_ST_PENDING;

static const char* ncnSelfTestText(uint8_t st) {
    switch (st) {
        case NCN_ST_OK:         return "OK";
        case NCN_ST_OK_NO_VBUS: return "OK (no VBUS!)";
        case NCN_ST_NO_UART:    return "FAIL (no NCN UART response)";
        case NCN_ST_NO_DL:      return "FAIL (no DL layer)";
        default:                return "pending";
    }
}

// ACR0 readback. A VDD2 bit reading 0 is ambiguous: either the DC2 regulator is
// genuinely out of range, or DC2EN in ACR0 is simply off — and ACR0 survives a
// host reset, so a stuck bit looks exactly like broken hardware across reboots.
// Reading ACR0 back tells the two apart. The falling edge triggers a read on its
// own, because the interesting moment rarely coincides with someone watching.
// Single-byte/bool state, written by loop() and read by the async_tcp task:
// aligned 8/32-bit loads are atomic on RV32, no tearing.
volatile bool     acr0ReadRequested = false;   // a read is wanted
volatile bool     acr0FaultPending  = false;   // the pending read belongs to a VDD2 edge
volatile bool     acr0HaveReading   = false;
volatile uint8_t  acr0Value         = 0;
volatile unsigned long acr0ReadAtMs = 0;
// Kept apart from the rolling reading so a later manual or boot read cannot
// overwrite the one taken when VDD2 actually dropped.
volatile bool     acr0HaveFault     = false;
volatile uint8_t  acr0FaultValue    = 0;
volatile unsigned long acr0FaultAtMs = 0;
// A fault reading is only believed once two consecutive reads agree. The answer
// to a register read carries no marker of its own, so a single reading can in
// principle be some other byte that arrived first — and a wrong value frozen
// into fault_capture would be worse than no value at all, because it reads as
// hard evidence.
#define ACR0_FAULT_MAX_ATTEMPTS 12
volatile bool     acr0FaultHaveFirst  = false;
volatile uint8_t  acr0FaultFirstValue = 0;
volatile uint8_t  acr0FaultAttempts   = 0;

// Render the ACR0 block for /api/status. Split out so the "no data link layer"
// branch reports the same shape instead of omitting the key.
static String acr0StatusJson(unsigned int timeouts) {
    String j = "{\"valid\":";
    j += acr0HaveReading ? "true" : "false";
    if (acr0HaveReading) {
        const uint8_t v = acr0Value;
        char hex[8];
        snprintf(hex, sizeof(hex), "0x%02X", v);
        j += ",\"hex\":\"" + String(hex) + "\"";
        j += ",\"value\":" + String(v);
        j += ",\"dc2en\":"      + String((v & ACR0_FLAG_DC2EN)      ? "true" : "false");
        j += ",\"v20ven\":"     + String((v & ACR0_FLAG_V20VEN)     ? "true" : "false");
        j += ",\"xclken\":"     + String((v & ACR0_FLAG_XCLKEN)     ? "true" : "false");
        j += ",\"v20vclimit\":" + String(v & ACR0_MASK_V20VCLIMIT);
        j += ",\"trigen\":"     + String((v & ACR0_FLAG_TRIGEN)     ? "true" : "false");
        j += ",\"is_reset_value\":" + String(v == ACR0_RESET_VALUE ? "true" : "false");
        j += ",\"age_ms\":" + String((unsigned long)(millis() - acr0ReadAtMs));
    }
    j += ",\"timeouts\":" + String(timeouts);
    // The reading taken while VDD2 was low, kept for as long as the device runs.
    j += ",\"fault_capture\":";
    if (acr0HaveFault) {
        char fhex[8];
        snprintf(fhex, sizeof(fhex), "0x%02X", acr0FaultValue);
        j += "{\"hex\":\"" + String(fhex) + "\"";
        j += ",\"dc2en\":" + String((acr0FaultValue & ACR0_FLAG_DC2EN) ? "true" : "false");
        j += ",\"age_ms\":" + String((unsigned long)(millis() - acr0FaultAtMs)) + "}";
    } else {
        j += "null";
    }
    j += "}";
    return j;
}

#ifdef NCN_ACR0_WRITE_TEST
// Bench only, never in a shipped build: writing ACR0 can switch DC2 or the V20V
// regulator off, and the register survives a host reset. Every write therefore
// schedules its own restore in loop(), so the board recovers even if the write
// takes the network with it and no second request can be sent.
volatile bool     acr0WritePending  = false;
volatile uint8_t  acr0WriteValue    = 0;
volatile uint8_t  acr0RestoreValue  = ACR0_RESET_VALUE;
volatile unsigned long acr0RestoreAt = 0;   // millis deadline, 0 = nothing scheduled
#endif

// H2: KNX progMode is mutated only from loop() (the main task). Web handlers run
// in the async_tcp task; toggling the stack from there races knx.loop(). The
// /api/progmode handler sets these and loop() applies the change.
volatile bool progModeReqPending = false;
volatile bool progModeReqValue   = false;
// Set by /api/knx/reset; the stored KNX configuration is wiped in loop(), right
// before the restart, so a save scheduled in between cannot write it back.
volatile bool knxConfigResetPending = false;

// Longest time between two loop() passes since boot, for the status page. A
// received KNXnet/IP datagram -- a tunnel client's ack, say -- waits that long
// before the stack reads it.
uint32_t loopLastPassAt = 0;
volatile uint32_t loopGapMaxMs = 0;
volatile uint32_t loopGapMaxAt = 0;      // millis() when it ended
volatile uint32_t loopGapsOver1s = 0;

// ESP-IDF private brownout-disable (no public Arduino header for ESP32-C6)
extern "C" void esp_brownout_disable(void);

// ============================================================================
// Online-Update — pulls firmware over HTTPS from install.busware.de/ip4knx/.
// Manifest contains version + per-chip { path, md5 }. setInsecure() because
// pinning a Let's-Encrypt root rotates faster than firmware does; MD5 from the
// manifest provides the integrity check that TLS cert validation would.
// ============================================================================
#if defined(TULX32_RECOVERY)
  #define BW_IMG_VARIANT "tulx32"
#elif defined(CONFIG_IDF_TARGET_ESP32C6)
  #define BW_IMG_VARIANT "tul32"
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
  #define BW_IMG_VARIANT "tul"
#endif

#ifdef BW_IMG_VARIANT
// Image marker. The TULX32 recovery scans an uploaded image for it and installs
// firmware without it only after the user confirms. Printed at boot, which also
// keeps the linker from dropping it.
__attribute__((used, retain)) static const char bwImgMarker[] =
    "BWIMG1|variant=" BW_IMG_VARIANT "|version=" FW_VERSION_STRING "|";
#endif

static const char* UPDATE_MANIFEST_URL = "https://install.busware.de/ip4knx/manifest.json";

#if defined(TULX32_RECOVERY)
  // The TULX32 must never pick up the TUL32 image that shares the chip family.
  #define UPDATE_CHIP_KEY "ESP32-C6-TULX32"
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
  #define UPDATE_CHIP_KEY "ESP32-C3"
#elif defined(CONFIG_IDF_TARGET_ESP32C6)
  #define UPDATE_CHIP_KEY "ESP32-C6"
#else
  #define UPDATE_CHIP_KEY "ESP32"
#endif

enum UpdateState { UPD_IDLE, UPD_CHECKING, UPD_AVAILABLE, UPD_INSTALLING, UPD_DONE, UPD_ERROR };

struct UpdateInfo {
    // state/progress/total are read by /api/update/status (async_tcp task) while
    // updateInstallTask (separate task) writes them -> volatile so the reader
    // never caches a stale value. 32-bit aligned scalars are atomic on RISC-V.
    volatile UpdateState state = UPD_IDLE;
    // latestVersion/url/md5 are written by the ota_check task (doUpdateCheck) but
    // read from other tasks: latestVersion by the status handler and url/md5 by
    // the install pre-check, both on async_tcp. Fixed char[] (not String) so a
    // concurrent read cannot land on a realloc'd/freed String buffer (a
    // use-after-free); worst case is a torn read that self-corrects on the next
    // poll — same rationale as error[] below. Written via strlcpy.
    char latestVersion[24] = {0};
    char url[192] = {0};
    char md5[33] = {0};
    // error is written by updateInstallTask and read by the status handler in a
    // different task. A String there is a use-after-free (realloc frees the
    // reader's buffer); a fixed char[] degrades the worst case to a harmless
    // torn read that self-corrects on the next poll. Write via setUpdateError().
    char error[96] = {0};
    volatile size_t progress = 0;
    volatile size_t total = 0;
    uint32_t lastCheckMillis = 0;
};
static UpdateInfo updateInfo;

static void setUpdateError(const String& s) {
    strlcpy(updateInfo.error, s.c_str(), sizeof(updateInfo.error));
}

static const char* updateStateName(UpdateState s) {
    switch (s) {
        case UPD_IDLE:       return "idle";
        case UPD_CHECKING:   return "checking";
        case UPD_AVAILABLE:  return "available";
        case UPD_INSTALLING: return "installing";
        case UPD_DONE:       return "done";
        case UPD_ERROR:      return "error";
    }
    return "?";
}

// Compare MAJOR.MINOR.BUILD numerically. Returns >0 if a > b.
static int versionCompare(const String& a, const String& b) {
    int aM=0, an=0, ap=0, bM=0, bn=0, bp=0;
    sscanf(a.c_str(), "%d.%d.%d", &aM, &an, &ap);
    sscanf(b.c_str(), "%d.%d.%d", &bM, &bn, &bp);
    if (aM != bM) return aM - bM;
    if (an != bn) return an - bn;
    return ap - bp;
}

// Naive JSON string extractor — adequate for our flat, well-formed manifest.
static String jsonGetStr(const String& s, const String& key) {
    String pat = "\"" + key + "\"";
    int k = s.indexOf(pat);
    if (k < 0) return "";
    int colon = s.indexOf(':', k);
    if (colon < 0) return "";
    int q1 = s.indexOf('"', colon);
    if (q1 < 0) return "";
    int q2 = s.indexOf('"', q1 + 1);
    if (q2 < 0) return "";
    return s.substring(q1 + 1, q2);
}

// Look up "ota":{ "<UPDATE_CHIP_KEY>":{ <field>: "..." } } so we don't collide
// with the same chip-family string appearing inside builds[].
static String jsonGetOtaField(const String& body, const String& field) {
    int ota = body.indexOf("\"ota\"");
    if (ota < 0) return "";
    String chipPat = String("\"") + UPDATE_CHIP_KEY + "\"";
    int chip = body.indexOf(chipPat, ota);
    if (chip < 0) return "";
    int objStart = body.indexOf('{', chip);
    int objEnd = body.indexOf('}', objStart);
    if (objStart < 0 || objEnd < 0) return "";
    return jsonGetStr(body.substring(objStart, objEnd + 1), field);
}

// Escape a string for safe inclusion as a JSON string value. SSIDs in range and
// KNX-bus-derived strings are attacker-influenced; an unescaped " or \ corrupts
// the JSON (provisioning DoS) or injects keys. (M1)
static String jsonEscape(const String& in) {
    String out;
    out.reserve(in.length() + 8);
    for (size_t i = 0; i < in.length(); i++) {
        char c = in[i];
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if ((uint8_t)c < 0x20) {
                    char buf[7];
                    snprintf(buf, sizeof(buf), "\\u%04x", (uint8_t)c);
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    return out;
}

// --- C2 mitigation: cross-origin (CSRF) + AP-mode gate for mutating routes ---
// A malicious web page opened in a browser on the LAN can fire cross-site form
// POSTs at our endpoints through any NAT/firewall — the victim's browser is the
// confused deputy. Browsers attach an Origin header to every cross-origin POST;
// our own UI is same-origin (Origin matches Host) and non-browser clients
// (curl, scripts) send none. Policy: no Origin → allow; Origin host equal to
// the Host header → allow; anything else (including "null") → 403.
static String urlHostOnly(String s) {
    int p = s.indexOf("://");
    if (p >= 0) s = s.substring(p + 3);
    p = s.indexOf('/');
    if (p >= 0) s = s.substring(0, p);
    if (s.startsWith("[")) {            // bracketed IPv6 literal: keep [..]
        p = s.indexOf(']');
        if (p >= 0) s = s.substring(0, p + 1);
    } else {                            // strip :port
        p = s.indexOf(':');
        if (p >= 0) s = s.substring(0, p);
    }
    s.toLowerCase();
    return s;
}

static bool originAllowed(AsyncWebServerRequest *request) {
    if (!request->hasHeader("Origin")) return true;
    return urlHostOnly(request->header("Origin")) == urlHostOnly(request->host());
}

// DNS-rebinding defense. originAllowed() alone is bypassable: a rebinding
// attacker controls both Origin and Host (attacker.com resolves to the device
// IP, so a victim's browser sends Origin: attacker.com AND Host: attacker.com —
// they match). Pin Host to the device's own identities instead; a browser
// cannot forge Host to the device's LAN IP / mDNS name from an attacker-served
// page. Empty Host (odd non-browser client) is allowed — a browser rebinding
// request always carries a Host, and the Origin gate still applies.
static bool hostAllowed(AsyncWebServerRequest *request) {
    String h = urlHostOnly(request->host());   // lowercased, port stripped
    if (h.length() == 0) return true;
    if (h == "tul.local" || h == "tul") return true;
    if (h == WiFi.localIP().toString()) return true;
#ifdef W5500_ETH
    if (ethPresent && h == ETH.localIP().toString()) return true;
#endif
    if ((isApMode || apOperating) && h == WiFi.softAPIP().toString()) return true;
    return false;
}

// Gate for state-changing endpoints: why the request is refused, or nullptr.
// The provisioning AP is OPEN (no PSK) — anyone in RF range can join.
// While it is active the web surface is onboarding-only: scan/connect/status
// work, everything else is locked. allowInApMode=true exempts the onboarding
// route itself (origin check still applies). The protected access point of the
// operating mode "access point" is not that AP (isApMode stays false): joining
// it takes the user's key, so it counts like the network a station joins.
static const char *mutationRefusal(AsyncWebServerRequest *request, bool allowInApMode = false) {
    if (!originAllowed(request)) return "cross-origin request rejected";
    // Pin Host for normal operation. Skip it for the AP-mode onboarding route:
    // the captive portal is reached via hijacked hostnames (dnsServer resolves
    // * -> softAP IP) so its Host is not the device IP, and the AP threat model
    // is RF proximity, not remote DNS rebinding.
    if (!(isApMode && allowInApMode) && !hostAllowed(request)) return "host not recognized";
    if (isApMode && !allowInApMode) return "disabled in AP provisioning mode";
    return nullptr;
}

// Sends the 403 itself; the caller just returns.
static bool mutationAllowed(AsyncWebServerRequest *request, bool allowInApMode = false) {
    const char *why = mutationRefusal(request, allowInApMode);
    if (!why) return true;
    request->send(403, "application/json", String("{\"error\":\"") + why + "\"}");
    return false;
}

static bool doUpdateCheck() {
    updateInfo.state = UPD_CHECKING;
    setUpdateError("");
    updateInfo.lastCheckMillis = millis();

    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient https;
    if (!https.begin(client, UPDATE_MANIFEST_URL)) {
        setUpdateError("HTTPS begin failed");
        updateInfo.state = UPD_ERROR;
        return false;
    }
    int code = https.GET();
    if (code != HTTP_CODE_OK) {
        setUpdateError("HTTP " + String(code));
        updateInfo.state = UPD_ERROR;
        https.end();
        return false;
    }
    String body = https.getString();
    https.end();

    String latest = jsonGetStr(body, "version");
    if (latest.length() == 0) {
        setUpdateError("no version in manifest");
        updateInfo.state = UPD_ERROR;
        return false;
    }
    strlcpy(updateInfo.latestVersion, latest.c_str(), sizeof(updateInfo.latestVersion));

    String path = jsonGetOtaField(body, "path");
    String md5  = jsonGetOtaField(body, "md5");
    if (path.length() == 0 || md5.length() != 32) {
        setUpdateError("no ota entry for " UPDATE_CHIP_KEY);
        updateInfo.state = UPD_ERROR;
        return false;
    }
    String base = String(UPDATE_MANIFEST_URL);
    int lastSlash = base.lastIndexOf('/');
    String fullUrl = base.substring(0, lastSlash + 1) + path;
    strlcpy(updateInfo.url, fullUrl.c_str(), sizeof(updateInfo.url));
    strlcpy(updateInfo.md5, md5.c_str(), sizeof(updateInfo.md5));

    if (versionCompare(latest, FIRMWARE_VERSION) > 0) {
        updateInfo.state = UPD_AVAILABLE;
    } else {
        updateInfo.state = UPD_IDLE;
    }
    Serial.printf("Update check: current=%s latest=%s state=%s\n",
                  FIRMWARE_VERSION, latest.c_str(), updateStateName(updateInfo.state));
    return true;
}

// doUpdateCheck() does a blocking HTTPS GET (seconds). Running it directly from
// the /api/update/check handler would freeze the async_tcp task — the same
// class of bug fixed for WiFi.scanNetworks() (H3). Offload to its own task; the
// frontend polls /api/update/status while state == "checking".
static void updateCheckTask(void* arg) {
    doUpdateCheck();
    vTaskDelete(NULL);
}

static bool kickOffUpdateCheck() {
    if (updateInfo.state == UPD_CHECKING || updateInfo.state == UPD_INSTALLING)
        return false;
    updateInfo.state = UPD_CHECKING;
    setUpdateError("");
    BaseType_t ok = xTaskCreate(updateCheckTask, "ota_check", 8192, NULL, 1, NULL);
    if (ok != pdPASS) {
        setUpdateError("check task spawn failed");
        updateInfo.state = UPD_ERROR;
        return false;
    }
    return true;
}

static void updateInstallTask(void* arg) {
    updateInfo.state = UPD_INSTALLING;
    setUpdateError("");
    updateInfo.progress = 0;
    updateInfo.total = 0;

    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient https;
    if (!https.begin(client, updateInfo.url)) {
        setUpdateError("HTTPS begin failed");
        updateInfo.state = UPD_ERROR;
        vTaskDelete(NULL);
        return;
    }
    int code = https.GET();
    if (code != HTTP_CODE_OK) {
        setUpdateError("HTTP " + String(code));
        updateInfo.state = UPD_ERROR;
        https.end();
        vTaskDelete(NULL);
        return;
    }
    int len = https.getSize();
    updateInfo.total = (len > 0) ? (size_t)len : 0;

    WiFiClient* stream = https.getStreamPtr();
    if (!Update.begin(len > 0 ? (size_t)len : UPDATE_SIZE_UNKNOWN)) {
        setUpdateError(String("Update.begin: ") + Update.errorString());
        updateInfo.state = UPD_ERROR;
        https.end();
        vTaskDelete(NULL);
        return;
    }
    if (!Update.setMD5(updateInfo.md5)) {
        setUpdateError("setMD5 rejected (bad format)");
        updateInfo.state = UPD_ERROR;
        Update.abort();
        https.end();
        vTaskDelete(NULL);
        return;
    }

    Update.onProgress([](size_t progress, size_t total) {
        updateInfo.progress = progress;
        if (total != 0 && total != (size_t)-1) {
            updateInfo.total = total;
        }
    });

    // Manual fetch loop bypasses Update.writeStream() — which calls
    // data.peek() before the read loop. On some ESP32-Arduino +
    // WiFiClientSecure versions that peek can desync the stream by one
    // byte, producing an MD5 mismatch even though all bytes appear to
    // be received. Reading explicitly with stream->readBytes() into our
    // own buffer + Update.write() avoids that path entirely. Also lets
    // us print MD5 telemetry on failure.
    uint8_t* buf = (uint8_t*)malloc(2048);
    if (!buf) {
        setUpdateError("malloc(2048) failed");
        updateInfo.state = UPD_ERROR;
        Update.abort();
        https.end();
        vTaskDelete(NULL);
        return;
    }
    size_t written = 0;
    int timeout_failures = 0;
    while ((int)written < len) {
        int toRead = (int)((len - written) < 2048 ? (len - written) : 2048);
        int got = stream->readBytes((char*)buf, toRead);
        if (got <= 0) {
            if (++timeout_failures >= 300) {
                setUpdateError("stream read timeout");
                free(buf);
                Update.abort();
                https.end();
                updateInfo.state = UPD_ERROR;
                vTaskDelete(NULL);
                return;
            }
            delay(100);
            continue;
        }
        timeout_failures = 0;
        size_t w = Update.write(buf, (size_t)got);
        if (w != (size_t)got) {
            setUpdateError(String("Update.write short: ") + Update.errorString());
            free(buf);
            Update.abort();
            https.end();
            updateInfo.state = UPD_ERROR;
            vTaskDelete(NULL);
            return;
        }
        written += got;
    }
    free(buf);
    updateInfo.progress = written;

    if (!Update.end(true)) {
        setUpdateError(String("Update.end: ") + Update.errorString());
        updateInfo.state = UPD_ERROR;
        https.end();
        vTaskDelete(NULL);
        return;
    }
    updateOnProbation = false;
    https.end();
    updateInfo.state = UPD_DONE;
    Serial.printf("Online-OTA: %u bytes written, MD5 ok — rebooting\n", (unsigned)written);
    delay(2000);  // let the client poll /status once more
    ESP.restart();
}

static bool kickOffUpdateInstall() {
    if (updateInfo.state == UPD_INSTALLING) return false;
    if (updateInfo.url[0] == '\0' || strlen(updateInfo.md5) != 32) {
        setUpdateError("no pending update — run /api/update/check first");
        updateInfo.state = UPD_ERROR;
        return false;
    }
    // Set state BEFORE spawning the task so the HTTP response we're about to
    // send already reflects "installing" — otherwise there's a race where the
    // POST handler returns state="available" before the new task gets to set
    // it, and the frontend never starts polling.
    updateInfo.state = UPD_INSTALLING;
    setUpdateError("");
    updateInfo.progress = 0;
    updateInfo.total = 0;
    BaseType_t ok = xTaskCreate(updateInstallTask, "ota_install", 8192, NULL, 1, NULL);
    if (ok != pdPASS) {
        setUpdateError("task spawn failed");
        updateInfo.state = UPD_ERROR;
        return false;
    }
    return true;
}

static String updateStatusJson() {
    String j = "{";
    j += "\"state\":\"" + String(updateStateName(updateInfo.state)) + "\",";
    j += "\"current\":\"" + String(FIRMWARE_VERSION) + "\",";
    j += "\"latest\":\"" + String(updateInfo.latestVersion) + "\",";
    j += "\"available\":" + String(updateInfo.state == UPD_AVAILABLE ? "true" : "false") + ",";
    j += "\"progress\":" + String((unsigned)updateInfo.progress) + ",";
    j += "\"total\":" + String((unsigned)updateInfo.total) + ",";
    j += "\"error\":\"" + jsonEscape(String(updateInfo.error)) + "\",";
    j += "\"url\":\"" + jsonEscape(String(updateInfo.url)) + "\"";
    j += "}";
    return j;
}

// Debounced prog-button service, shared by the boot wait loop and loop().
// Returns the level to use for long-press (AP) logic and handles the short
// press itself — see setup() for why this is polled instead of interrupt-driven.
// Callers must assign the returned value to buttonState at the end of their
// iteration, as the existing AP logic already does.
static bool serviceProgButton() {
    static bool     raw      = HIGH;   // last raw sample
    static uint32_t rawSince = 0;      // when the raw level last changed
    static uint32_t rejected = 0;      // flickers that never stabilised
    static uint32_t reportAt = 0;

    bool now = digitalRead(KNX_BUTTON);
    if (now != raw) {
        raw = now;
        rawSince = millis();
        if (now != buttonState) rejected++;
    }
    // Report a noisy line instead of silently filtering it. On a stick whose
    // RXD0 is quiet this never prints.
    if (rejected > 0 && millis() - reportAt > 60000) {
        reportAt = millis();
        Serial.printf("Button: %lu unstable edges on GPIO%d in the last minute (ignored)\n",
                      (unsigned long)rejected, KNX_BUTTON);
        rejected = 0;
    }

    bool level = buttonState;
    if (raw != buttonState && millis() - rawSince >= BTN_DEBOUNCE_MS) {
        level = raw;
    }
    if (level == HIGH && buttonState == LOW) {
        // Released. A short, clean press is the programming-mode toggle; long
        // presses belong to the AP logic and must not also toggle.
        uint32_t held = millis() - buttonPressStart;
        if (held >= BTN_PRESS_MIN_MS && held < 2000) {
            Serial.println("Button: short press - toggling KNX programming mode");
            knx.toggleProgMode();
        }
    }
    return level;
}

// ---------------------------------------------------------------------------
// TULX32 TX power cap. The board lives on KNX bus power, and the coupling
// current through the 10k FANIN is the bottleneck: KNX traffic plus WLAN held
// up to 18.5 dBm in the load test, 802.11b at 20 dBm reset the board. The
// default maximum is 20 dBm. esp_wifi_set_max_tx_power() only takes effect
// once WiFi is started, so the cap is applied on every STA/AP start and on AP
// stop, not once before WiFi.mode(). 72 quarter-dBm = 18 dBm.
// ---------------------------------------------------------------------------
#ifdef TULX32_BUSPOWERED
static void capTxPower(const char *why) {
    esp_err_t err = esp_wifi_set_max_tx_power(72);
    if (err == ESP_ERR_WIFI_NOT_STARTED) return;   // radio off, nothing to cap
    int8_t q = 0;
    esp_wifi_get_max_tx_power(&q);
    Serial.printf("WiFi: TX power capped at %.2f dBm (%s, %s)\n", q / 4.0, why, esp_err_to_name(err));
}
#endif

// Reset reason for the boot log and /api/status.
static const char *resetReasonName(esp_reset_reason_t r) {
    switch (r) {
        case ESP_RST_POWERON:    return "poweron";
        case ESP_RST_EXT:        return "ext";
        case ESP_RST_SW:         return "sw";
        case ESP_RST_PANIC:      return "panic";
        case ESP_RST_INT_WDT:    return "int_wdt";
        case ESP_RST_TASK_WDT:   return "task_wdt";
        case ESP_RST_WDT:        return "wdt";
        case ESP_RST_DEEPSLEEP:  return "deepsleep";
        case ESP_RST_BROWNOUT:   return "brownout";
        case ESP_RST_SDIO:       return "sdio";
        case ESP_RST_USB:        return "usb";
        case ESP_RST_JTAG:       return "jtag";
        case ESP_RST_EFUSE:      return "efuse";
        case ESP_RST_PWR_GLITCH: return "pwr_glitch";
        case ESP_RST_CPU_LOCKUP: return "cpu_lockup";
        default:                 return "unknown";
    }
}

void setup() {
    // First, before anything starts WiFi. A reset over the USB-Serial-JTAG
    // port (a flasher's hard reset, a terminal toggling DTR/RTS) leaves the
    // modem as it was, and after a few percent of such resets the station
    // found no AP until the next reset. The guard then restarts once by
    // software, which resets the modem too — but not while an updated image
    // awaits its confirmation (rollback gate in loop()): the bootloader would
    // take that restart as a failed boot and roll the update back.
    busware_usb_reset_guard();

    // Bus-powered TULX32 hat <40 mA Bus-Strom-Budget (R6=10kΩ FANIN auf
    // NCN5130). 80 MHz CPU ist Kompromiss: 50% Strom-Reduktion vs 160 MHz
    // Default, aber UART-Baudrate-Init bleibt zuverlässig.
    setCpuFrequencyMhz(80);

    // Brownout-Detector deaktivieren: bus-powered V20-Pfad hat enge
    // Toleranzen, kurze WiFi-Init-Bursts können die VDD-Schiene unter
    // 2.51V (BOD-Default) drücken ohne dass die CPU tatsächlich Probleme
    // hat. BOD off → CPU läuft auch bei 2.3V VDD weiter, App-Logik wird
    // nicht durch transienten Spannungs-Dip neu gestartet. Erfordert dass
    // C13 (3.3V-Rail-Buffer) groß genug bemessen ist.
    // NUR für die bus-powered TULX32 (L4): auf USB-versorgten TUL/TUL32 bleibt
    // der BOD aktiv — dort gibt es keinen Strom-Engpass, und ein echter
    // Spannungseinbruch soll Flash-Writes weiterhin schützen.
#ifdef TULX32_BUSPOWERED
    esp_brownout_disable();
#endif

    Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
    Serial.setTxTimeoutMs(10);  // bound HWCDC write-stall when USB host is gone
#endif

    // The operating mode, before the early Improv window below: a network
    // provisioned there is the user choosing the station, and the handler has
    // to know what it is overriding. NVS is up already (initArduino()).
    wifiModeLoad();

    esp_ota_img_states_t imgState;
    updateOnProbation = esp_ota_get_state_partition(esp_ota_get_running_partition(), &imgState) == ESP_OK &&
                        imgState == ESP_OTA_IMG_PENDING_VERIFY;

#ifndef DISABLE_IMPROV
    // Setup Improv IMMEDIATELY - ESP Web Tools has only ~2s to detect it
    // after opening the serial port (which resets the device via USB-JTAG)
    improvSerial.onImprovConnected(onImprovWiFiConnectedCb);
    improvSerial.onImprovError(onImprovWiFiErrorCb);
    improvSerial.setCustomConnectWiFi(onImprovConnectWiFi);
#ifdef W5500_ETH
    improvSerial.setWiredInterface(onImprovWiredInterface);
#endif
#if defined(CONFIG_IDF_TARGET_ESP32C3)
    improvSerial.setDeviceInfo(ImprovTypes::ChipFamily::CF_ESP32_C3, "TUL KNX/IP Gateway", FIRMWARE_VERSION, "TUL Gateway");
#elif defined(CONFIG_IDF_TARGET_ESP32C6)
    improvSerial.setDeviceInfo(ImprovTypes::ChipFamily::CF_ESP32_C6, "TUL32 KNX/IP Gateway", FIRMWARE_VERSION, "TUL32 Gateway");
#else
    improvSerial.setDeviceInfo(ImprovTypes::ChipFamily::CF_ESP32, "TUL KNX/IP Gateway", FIRMWARE_VERSION, "TUL Gateway");
#endif

    // Handle Improv during early boot - ESP Web Tools sends commands ~2s after port open
    for (int i = 0; i < 200; i++) {
        improvSerial.handleSerial();
        delay(10);
    }
#endif

    Serial.println("Starting TUL KNX/IP Gateway");
    Serial.printf("Reset reason: %s%s\n", resetReasonName(esp_reset_reason()),
                  busware_usb_reset_guard_was_usb() ? " (USB reset guard restart)" : "");
#ifdef BW_IMG_VARIANT
    Serial.println(bwImgMarker);
#endif
    ArduinoPlatform::SerialDebug = &Serial;

    pinMode(KNX_LED, OUTPUT);
    digitalWrite(KNX_LED, HIGH); // Active low

    // Initialize NVS - required for WiFi and Improv
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        Serial.println("NVS: erasing and re-initializing...");
        nvs_flash_erase();
        nvs_flash_init();
    }
    Serial.print("NVS init: ");
    Serial.println(err == ESP_OK ? "OK" : "FAILED");

    bootTime = millis();

    // Bus-powered: lass C13 (330µF @ 3.3V) und C6 (270µF @ VFILT/28V) sich
    // vor dem WiFi-RF-Cal-Burst voll laden. WiFi.mode(WIFI_STA) initialisiert
    // intern das RF-Subsystem und zieht dabei ~150-200mA für ein paar ms,
    // was DC1+VFILT-Tank überfordert wenn die Caps nicht voll sind.
    // Bei FANIN R=10kΩ → 40mA Bus-Limit braucht VFILT+C13 ca. 400ms zum
    // vollen Laden; mit Headroom warten wir 800ms in idle (40MHz CPU,
    // ESP-active-Strom <15mA → Tank lädt parallel).
    Serial.println("Cap charge wait: 1500ms");
    delay(1500);

#ifdef W5500_ETH
    // Probe before WiFi: a cabled TUL32 then already has its link (and its
    // route priority) in place when the KNX stack joins the routing group.
    initEthernet();
#endif

    // === WiFi-Init mit Markern ===
    // Bei bus-powered Setup (V20 → DC1 → 3.3V, 40mA Bus-Limit) ist der
    // RF-Cal-Burst beim WiFi-Hardware-Init kritisch. Die Sendeleistung laesst
    // sich erst nach dem Start begrenzen (siehe capTxPower()).

    Serial.println("[A] WiFi.persistent(true)");
    Serial.flush();
    delay(50);
    WiFi.persistent(true);

#ifdef TULX32_BUSPOWERED
    // Registered before the first start, so every later start is covered too —
    // the fallback AP, the return to STA, the Improv path.
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t) { capTxPower("STA start"); },
                 ARDUINO_EVENT_WIFI_STA_START);
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t) { capTxPower("AP start"); },
                 ARDUINO_EVENT_WIFI_AP_START);
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t) { capTxPower("AP stop"); },
                 ARDUINO_EVENT_WIFI_AP_STOP);
#endif

    // Global default for every netif created from here on; the STA netif reads
    // it when WiFi.mode() creates it, so this has to come first.
    WiFi.setHostname(deviceHostname());
    Serial.println("[C] WiFi.mode(WIFI_STA) — RF init, biggest burst");
    Serial.flush();
    delay(200);
    WiFi.mode(WIFI_STA);

    Serial.println("[D] WiFi.mode survived");
#ifdef TULX32_BUSPOWERED
    capTxPower("after mode()");   // before the first begin(), not left to the event task
#endif
    Serial.flush();
    delay(50);

    Serial.println("[E] WiFi.setSleep(WIFI_PS_NONE)");
    Serial.flush();
    delay(50);
    // PS_NONE is mandatory on ESP32-C6 (and used on C3 too): WiFi-6 modem-sleep
    // defaults (WIFI_PS_MIN/MAX_MODEM) break the WPA2 4-way handshake on the C6
    // (reproducible 4WAY_HANDSHAKE_TIMEOUT / ASSOC_LEAVE reason 8) and drop KNX
    // multicast/broadcast routing telegrams during DTIM sleep windows. Must be
    // set before every WiFi.begin().
    WiFi.setSleep(WIFI_PS_NONE);

    // Belt-and-suspenders: arm the core STA auto-reconnect. The loop() watchdog
    // below is the real recovery path (handles silent drops + lost DHCP leases),
    // but this covers the plain clean-disassoc case without waiting for a grace
    // window.
    WiFi.setAutoReconnect(true);

    Serial.println("[F] read SSID/PSK");
    Serial.flush();
    delay(50);
    // WiFi.SSID() names the network the station is associated with, so before
    // the first connect it is empty even with credentials stored: an open
    // network (empty PSK) then counted as "no credentials" and the onboarding
    // AP opened instead. Read the stored station config.
    wifi_config_t staConf = {};
    const size_t storedSsidLen =
        esp_wifi_get_config(WIFI_IF_STA, &staConf) == ESP_OK
            ? strnlen(reinterpret_cast<const char*>(staConf.sta.ssid), sizeof(staConf.sta.ssid))
            : 0;
    bool hasCredentials = storedSsidLen > 0;
    {
        // 32 octets need not end in a NUL.
        char ssidBuf[sizeof(staConf.sta.ssid) + 1] = {0};
        memcpy(ssidBuf, staConf.sta.ssid, storedSsidLen);
        staStoredSsid = ssidBuf;
    }
    Serial.print("WiFi SSID length: ");
    Serial.println(storedSsidLen);
    Serial.print("WiFi PSK length: ");
    Serial.println(WiFi.psk().length());
    Serial.println("[G] WiFi early-init done");

    const uint32_t improvWindowMs = 120000;  // 120 seconds

    bool ethCarries = false;
#ifdef W5500_ETH
    // Decide before touching the radio, or the stick associates first and gets
    // its WiFi taken away a moment later. The W5500 does not report a link the
    // instant the driver is up, so give it a window: a short one for the PHY,
    // and only if a cable is actually there the longer one for DHCP.
    if (ethPresent) {
        uint32_t t0 = millis();
        while (!ETH.linkUp() && millis() - t0 < ETH_LINK_WAIT_MS) {
            delay(50);
        }
        if (ETH.linkUp()) {
            Serial.printf("Ethernet: link after %lu ms, waiting for DHCP\n",
                          (unsigned long)(millis() - t0));
            while (!knxUseEthernet() && millis() - t0 < ETH_LINK_WAIT_MS + ETH_DHCP_WAIT_MS) {
                delay(50);
            }
            Serial.printf("Ethernet: %s after %lu ms\n",
                          knxUseEthernet() ? "ready" : "no IPv4",
                          (unsigned long)(millis() - t0));
        }
    }
    ethCarries = knxUseEthernet();
#endif

    if (ethCarries) {
        // Cable wins, so the radio is parked: two addresses in one subnet make
        // the source address of KNX's INADDR_ANY socket a matter of lwIP netif
        // order rather than of route priority, and a device that is reachable
        // over the wire has no business opening an unprotected onboarding AP.
        // Credentials stay in NVS; wifiRadioResume() brings it back.
#ifdef W5500_ETH
        Serial.printf("Ethernet carries the gateway (%s)\n",
                      ETH.localIP().toString().c_str());
#endif
        wifiRadioPark("cable carries the gateway at boot");
    } else if (apOpConfigured && startOperatingAp("operating mode at boot")) {
        // Nothing else to do here: no station, no boot window to wait for.
        // Started before knx.start() below, so the KNXnet/IP endpoint opens on
        // the access point and its routing-group membership covers it.
    } else if (!hasCredentials || apOpConfigured) {
        // apOpConfigured here means the protected access point failed to come
        // up. The open setup access point keeps the stick reachable instead.
        Serial.println(apOpConfigured
                           ? "Access point mode failed - Starting the setup AP instead!"
                           : "No WiFi credentials stored - Starting AP immediately!");
        // AP_STA so the captive portal can scan() while broadcasting.
        WiFi.mode(WIFI_AP_STA);
        WiFi.disconnect();
        String mac = WiFi.softAPmacAddress();
        mac.replace(":", "");
        String apName = "TUL AP " + mac.substring(mac.length() - 4);
        WiFi.softAP(apName.c_str());
        dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());
        isApMode = true;
        apModeIsOnboarding = true;
        // Onboarding: nothing to protect yet. Not so when the protected access
        // point failed to come up: its key is stored, and anyone in radio range
        // could otherwise set a key of their own — the button authorizes then,
        // as in the fallback AP.
        apConnectAuthorized = !apOpConfigured;
        Serial.print("AP IP Address: ");
        Serial.println(WiFi.softAPIP());
    } else {
        Serial.println("WiFi credentials found, attempting auto-reconnect...");
        // setSleep wurde oben gesetzt; die Sendeleistung begrenzt capTxPower().
        Serial.println("[H] WiFi.begin() — connect to AP");
        Serial.flush();
        delay(50);
        WiFi.begin();
        Serial.println("[I] WiFi.begin returned");
    }



    // === KNX Setup ===
    
    // Setup KNX Hardware Interface for TUL/TUL32
    // using UART_NUM_1 to leave UART_NUM_0 alone if needed
    auto knxInterface = new TPUart::Interface::ESP32(KNX_RX_PIN, KNX_TX_PIN, UART_NUM_1);
    knx.platform().interface(knxInterface);
    
    knx.ledPin(KNX_LED);
    knx.buttonPin(KNX_BUTTON);

    // The prog button is NOT a plain button on this hardware: GPIO9 sits on
    // RXD0 through 1 kΩ so a host can hold it low at power-on to enter the
    // bootloader. The stack would attachInterrupt(CHANGE) and decide on edge
    // *spacing* alone — buttonEvent() never reads the level, so any two edges
    // 50–500 ms apart toggle programming mode. On a C6 whose console runs over
    // USB-CDC that line is free to pick up noise, and the result is a prog mode
    // that flips several times a second. Poll a debounced level in loop()
    // instead; pinMode is ours to set once the stack skips its own setup.
    knx.setButtonISRFunction(nullptr);
    pinMode(KNX_BUTTON, INPUT_PULLUP);

    // Initialize EEPROM and read config
    knx.readMemory();

    if (knx.configured()) {
        Serial.println("KNX Device configured via ETS.");
    } else {
        Serial.println("KNX Device NOT configured. Awaiting ETS programming.");
    }

    knx.start();
    Serial.printf("KNX Gateway running! (Build %lu, Git %s)\n", (unsigned long)BUILD_NUMBER, BUILD_GIT);

    // === NCN5130 Boot Self-Test ===
    // Pump knx.loop() so the stack completes tryInitialize() (U_RESET_REQ →
    // U_RESET_IND, sets baud) and then issues U_STATE_REQ + U_SYSTEM_STATE_REQ
    // whose responses fill SystemState. Proves ESP↔NCN UART link is alive.
    Serial.println("\n=== NCN Self-Test ===");
    {
        unsigned long st0 = millis();
        while (millis() - st0 < 500) {
            knx.loop();
            delay(10);
        }
        auto tpDl = ((Bau091A&)knx.bau()).getSecondaryDataLinkLayer();
        if (!tpDl) {
            ncnSelfTest = NCN_ST_NO_DL;
            Serial.println("Result: FAIL (no DL layer)");
        } else {
            auto& tp = tpDl->getTPUart();
            auto& sys = tp.getSystemState();
            Serial.printf("State: %s\n", tp.getBcuStateInfo());
            if (tp.isConnected()) {
                Serial.printf("Baud : %u  Mode: %s\n", tp.getBaudrate(), sys.modeString());
                // Printed before the ACR0 read below, so this is the count from
                // the handshake alone. Expect zero here: the one parity event
                // per boot that used to look mysterious is the boot read itself,
                // which has not happened yet at this point.
                Serial.printf("Line : parity errors %u, frame errors %u after handshake\n",
                              tp.uartParityErrors(), tp.uartFrameErrors());
                Serial.printf("Rails: V20V%c VDD2%c VBUS%c VFILT%c XTAL%c TW%c\n",
                              sys.v20v()  ? '+' : '-',
                              sys.vdd2()  ? '+' : '-',
                              sys.vbus()  ? '+' : '-',
                              sys.vfilt() ? '+' : '-',
                              sys.xtal()  ? '+' : '-',
                              sys.thermalWarning() ? '!' : ' ');
                // Reference reading while the rails are healthy. A value taken
                // during a fault is only worth something next to a known-good
                // one, and boot is the one moment the line is reliably quiet.
                if (tp.requestInternalRegister(U_INT_REG_RD_REQ_ACR0)) {
                    unsigned long t0 = millis();
                    while (millis() - t0 < 100 && !tp.internalRegisterValid()) {
                        knx.loop();
                        delay(2);
                    }
                    if (tp.internalRegisterValid()) {
                        const uint8_t v = tp.internalRegisterValue();
                        acr0Value = v;
                        acr0ReadAtMs = tp.internalRegisterReadAt();
                        acr0HaveReading = true;
                        Serial.printf("ACR0 : 0x%02X (V20VEN%c DC2EN%c XCLKEN%c TRIGEN%c CLIMIT=%d)%s\n",
                                      v,
                                      (v & ACR0_FLAG_V20VEN) ? '+' : '-',
                                      (v & ACR0_FLAG_DC2EN)  ? '+' : '-',
                                      (v & ACR0_FLAG_XCLKEN) ? '+' : '-',
                                      (v & ACR0_FLAG_TRIGEN) ? '+' : '-',
                                      v & ACR0_MASK_V20VCLIMIT,
                                      v == ACR0_RESET_VALUE ? "  [reset value]" : "");
                    } else {
                        // Issued but unanswered — retry from loop(), same as a
                        // refused one, so the reference reading is not lost.
                        Serial.println("ACR0 : no answer within 100 ms, retrying from loop()");
                        acr0ReadRequested = true;
                    }
                } else {
                    // Busy line, quiet window, or link not connected yet — the
                    // loop() path retries, so the reference reading is not lost.
                    Serial.println("ACR0 : not issued yet, retrying from loop()");
                    acr0ReadRequested = true;
                }
                ncnSelfTest = sys.vbus() ? NCN_ST_OK : NCN_ST_OK_NO_VBUS;
                Serial.println(sys.vbus() ? "Result: OK" : "Result: OK (no VBUS!)");
            } else {
                ncnSelfTest = NCN_ST_NO_UART;
                Serial.println("Result: FAIL (no NCN UART response)");
                // Not a dead end any more: the stack keeps retrying the
                // handshake every 2 s, so plugging the bus in is enough.
                Serial.println("Hint: no KNX bus power? The gateway keeps retrying,");
                Serial.println("      connect the bus and it comes up without a reboot.");
            }
        }
    }
    Serial.println("======================\n");

#ifdef NCN_DC2_DIAG
    // Bench diagnosis only: does VDD2 react to DC2EN? The datasheet (NCN5130
    // p.19) makes DC2 optional — a board that does not need it ties VDD2MV to
    // VDD1 and DC2 can never report "in range". Switching DC2EN on tells the
    // two cases apart: if VDD2 goes high, DC2 was merely disabled; if it stays
    // low with VFILT set, this board does not run DC2 at all.
    {
        Serial.println("=== DC2 diagnosis ===");
        auto dl = ((Bau091A&)knx.bau()).getSecondaryDataLinkLayer();
        if (dl) {
            auto& tp = dl->getTPUart();
            auto& sys = tp.getSystemState();
            auto pump = [&](unsigned long ms) {
                unsigned long t0 = millis();
                while (millis() - t0 < ms) { knx.loop(); delay(5); }
            };
            // powerControl() reports false while the line is busy and writes
            // nothing at all in that case, so retry instead of assuming.
            auto call = [&](bool on) {
                for (int i = 0; i < 100; i++) {
                    if (dl->powerControl(on)) return true;
                    pump(20);
                }
                return false;
            };
            auto show = [&](const char *tag) {
                Serial.printf("%-16s ACR0=0x%02X%s | V20V=%d VDD2=%d VFILT=%d VBUS=%d mode=%s\n",
                              tag, tp.internalRegisterValue(),
                              tp.internalRegisterValid() ? "" : " (no fresh read)",
                              sys.v20v(), sys.vdd2(), sys.vfilt(), sys.vbus(), sys.modeString());
            };

            tp.requestInternalRegister(U_INT_REG_RD_REQ_ACR0);
            pump(300);
            show("as-found");

            bool offOk = call(false);   // clears DC2EN and V20VEN
            pump(2500);
            show(offOk ? "after off" : "off REFUSED");

            bool onOk = call(true);     // back to the reset value 0x74
            pump(2500);
            show(onOk ? "after on" : "on REFUSED");

            if (!onOk) {
                // Never leave the bench with the regulators off.
                Serial.println("!! restore failed, retrying until it takes");
                for (int i = 0; i < 200 && !dl->powerControl(true); i++) pump(50);
                pump(2000);
                show("after retry");
            }
        } else {
            Serial.println("no DL layer");
        }
        Serial.println("=====================\n");
    }
#endif

    server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){
        // Stream straight from PROGMEM via AsyncProgmemResponse. The const char*
        // overload routes to AsyncBasicResponse, which copies the whole 65 KB body
        // into a heap String and re-substrings it per ACK; on C3/C6 the post-first-
        // window reallocation fails on a fragmented heap and the page truncates at
        // ~one TCP window (GitHub #3). The (uint8_t*,len) overload memcpy_P's in
        // chunks with no large contiguous allocation.
        request->send(200, "text/html", (const uint8_t *)index_html, sizeof(index_html) - 1);
    });

    // Captive Portal Handlers
    server.on("/generate_204", HTTP_GET, [](AsyncWebServerRequest *request){
        request->redirect(String("http://") + WiFi.softAPIP().toString() + "/");
    });
    server.on("/hotspot-detect.html", HTTP_GET, [](AsyncWebServerRequest *request){
        request->redirect(String("http://") + WiFi.softAPIP().toString() + "/");
    });
    server.on("/canonical.html", HTTP_GET, [](AsyncWebServerRequest *request){
        request->redirect(String("http://") + WiFi.softAPIP().toString() + "/");
    });
    server.onNotFound([](AsyncWebServerRequest *request) {
        if (isApMode) {
            request->redirect(String("http://") + WiFi.softAPIP().toString() + "/");
        } else {
            request->send(404, "text/plain", "Not found");
        }
    });

    // H3: async scan. WiFi.scanNetworks(true) returns immediately; results are
    // collected later via scanComplete(). A blocking WiFi.scanNetworks() here
    // would freeze the entire async_tcp task (all HTTP + TCP callbacks) for the
    // multi-second scan duration — an unauthenticated DoS. Protocol: GET ?start=1
    // kicks a fresh scan; plain GET polls. Returns {"scanning":true} while in
    // progress, else a JSON array of {ssid,rssi}. SSID is JSON-escaped (M1).
    server.on("/api/wifi/scan", HTTP_GET, [](AsyncWebServerRequest *request){
        // Reachable over the cable with the radio parked: switch it back on so
        // the user can still pick a network from the web UI. In access point
        // mode for the scan only: the stick joins no network then, and a
        // connected station would carry the gateway once the cable is pulled,
        // instead of the access point.
        wifiRadioResume("web UI requested a scan", !apOpConfigured);
        int n = WiFi.scanComplete();
        if (n == WIFI_SCAN_RUNNING) {
            request->send(200, "application/json", "{\"scanning\":true}");
            return;
        }
        if (request->hasParam("start") || n == WIFI_SCAN_FAILED) {
            WiFi.scanDelete();
            WiFi.scanNetworks(true /*async*/);
            request->send(200, "application/json", "{\"scanning\":true}");
            return;
        }
        String json = "[";
        for (int i = 0; i < n; ++i) {
            if (i > 0) json += ",";
            json += "{\"ssid\":\"" + jsonEscape(WiFi.SSID(i)) + "\",\"rssi\":" + String(WiFi.RSSI(i)) + "}";
        }
        json += "]";
        WiFi.scanDelete();
        request->send(200, "application/json", json);
    });

    server.on("/api/wifi/connect", HTTP_POST, [](AsyncWebServerRequest *request){
        // Onboarding route, but only exempt from the AP-mode lock when connect is
        // authorized (onboarding / button AP). In the involuntary fallback AP the
        // lock stays on so an RF-range attacker can't relocate the device; a
        // button long-press (physical presence) re-authorizes. STA mode is
        // unaffected (mutationAllowed only gates on isApMode).
        if (!mutationAllowed(request, apConnectAuthorized)) return;
        if(request->hasParam("ssid", true)) {
            String ssid = request->getParam("ssid", true)->value();
            String pass = request->hasParam("password", true) ? request->getParam("password", true)->value() : "";

            Serial.printf("Received WiFi config via Web Portal. SSID: %s\n", ssid.c_str());

            if (ssid.length() == 0 || ssid.length() >= sizeof(staChangeSsid) || pass.length() >= sizeof(staChangePsk)) {
                request->send(400, "application/json", "{\"error\":\"network name: 1 to 32 bytes, password: up to 64\"}");
                return;
            }
            // Joining a network is the operating mode "station". The access
            // point's name and key stay stored for a later switch back.
            if (!wifiModeSave(WIFI_OP_STATION, nullptr, nullptr)) {
                request->send(500, "application/json", "{\"error\":\"could not store the operating mode\"}");
                return;
            }
            // Stored by loop() right before the restart, see applyStaChange().
            strlcpy(staChangeSsid, ssid.c_str(), sizeof(staChangeSsid));
            strlcpy(staChangePsk, pass.c_str(), sizeof(staChangePsk));
            staChange = STA_STORE;

            request->send(200, "application/json", "{\"status\":\"ok\"}");

            pendingReboot = true;
            rebootTime = millis();
        } else {
            request->send(400, "application/json", "{\"error\":\"missing ssid\"}");
        }
    });

    server.on("/api/wifi/ap_mode", HTTP_POST, [](AsyncWebServerRequest *request){
        // Locked in AP mode too: pointless there, and in *fallback* AP an RF
        // neighbor could otherwise wipe the stored credentials.
        if (!mutationAllowed(request)) return;
        Serial.println("Received request to clear WiFi credentials and start AP mode.");
        // The access point's name and key go as well, or the restart would
        // bring the protected access point back instead of the setup one.
        if (!wifiModeErase()) {
            request->send(500, "application/json", "{\"error\":\"could not erase the access point settings\"}");
            return;
        }
        staChange = STA_ERASE;   // by loop() right before the restart, see applyStaChange()
        request->send(200, "application/json", "{\"status\":\"ok\"}");
        pendingReboot = true;
        rebootTime = millis();
    });

    // Operating mode: mode=station, or mode=access_point with ssid (optional,
    // default "TUL KNX xxxx") and password (8 to 63 printable ASCII characters;
    // empty keeps a valid stored one). Takes effect after the restart that
    // follows. Allowed where /api/wifi/connect is: an installer standing at a
    // fresh stick with no network around sets it up from the open setup AP.
    server.on("/api/wifi/mode", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!mutationAllowed(request, apConnectAuthorized)) return;
        const String mode = request->hasParam("mode", true) ? request->getParam("mode", true)->value() : "";
        if (mode == "station") {
            if (!wifiModeSave(WIFI_OP_STATION, nullptr, nullptr)) {
                request->send(500, "application/json", "{\"error\":\"could not store the operating mode\"}");
                return;
            }
            Serial.println("Operating mode: station (applied after the restart)");
        } else if (mode == "access_point") {
            String ssid = request->hasParam("ssid", true) ? request->getParam("ssid", true)->value() : "";
            String pass = request->hasParam("password", true) ? request->getParam("password", true)->value() : "";
            uint8_t storedMode;
            String storedSsid, storedPsk;
            wifiModeRead(storedMode, storedSsid, storedPsk);
            // Empty fields keep what is stored: the name the web UI shows
            // (stored or default, see apStoredSsid), and a valid stored key.
            if (ssid.length() == 0) {
                ssid = apSsidValid(storedSsid) ? storedSsid : defaultOperatingApSsid();
            }
            if (!apSsidValid(ssid)) {
                request->send(400, "application/json", "{\"error\":\"access point name: 1 to 32 bytes, no control characters\"}");
                return;
            }
            if (pass.length() == 0) {
                pass = storedPsk;
            }
            if (!apPassphraseValid(pass)) {
                request->send(400, "application/json", "{\"error\":\"password: 8 to 63 printable ASCII characters\"}");
                return;
            }
            if (!wifiModeSave(WIFI_OP_ACCESS_POINT, ssid.c_str(), pass.c_str())) {
                request->send(500, "application/json", "{\"error\":\"could not store the operating mode\"}");
                return;
            }
            Serial.printf("Operating mode: access point \"%s\" (applied after the restart)\n", ssid.c_str());
        } else {
            request->send(400, "application/json", "{\"error\":\"mode must be station or access_point\"}");
            return;
        }
        request->send(200, "application/json", "{\"status\":\"ok\"}");
        pendingReboot = true;
        rebootTime = millis();
    });

    // OTA firmware upload. Multipart-form 'firmware' field carries the .bin.
    // Optional MD5 in header 'X-MD5' (32 hex chars, lowercase) — verified by
    // Update.h; on mismatch Update.end() returns false and the boot partition
    // is NOT switched, so a corrupt upload cannot brick the device.
    server.on("/api/ota", HTTP_POST,
        [](AsyncWebServerRequest *request) {
            // Gate first: the upload handler below already refused to start
            // Update for gated requests, so without this check the handler
            // would answer a rejected upload with 200/"ok".
            if (!mutationAllowed(request)) return;
#ifdef TULX32_RECOVERY
            // One application slot: Update.begin() can only fail here, with
            // "No Partition Available" instead of saying where firmware comes
            // from on this variant. Answer like /api/update/install does.
            request->send(409, "application/json", "{\"error\":\"install through the recovery system\"}");
            return;
#endif
            bool ok = !Update.hasError();
            String body = ok
                ? String("{\"status\":\"ok\"}")
                : String("{\"error\":\"") + Update.errorString() + "\"}";
            AsyncWebServerResponse *resp = request->beginResponse(ok ? 200 : 500, "application/json", body);
            resp->addHeader("Connection", "close");
            request->send(resp);
            if (ok) {
                Serial.println("OTA: success, scheduling reboot");
                pendingReboot = true;
                rebootTime = millis();
            }
        },
        [](AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {
            if (index == 0) {
                // This body handler runs BEFORE the response handler above —
                // a gated request must never reach Update.begin(), otherwise
                // the image is already in flash when the 403 goes out. The
                // chunks below drain harmlessly (isRunning() stays false).
                if (const char *why = mutationRefusal(request)) {
                    Serial.printf("OTA: rejected (%s)\n", why);
                    return;
                }
#ifdef TULX32_RECOVERY
                // Never reach Update.begin() on the single-slot layout; the
                // chunks drain here and the response handler answers 409.
                return;
#endif
                Serial.printf("OTA: upload start: %s\n", filename.c_str());
                if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
                    Update.printError(Serial);
                    return;
                }
                if (request->hasHeader("X-MD5")) {
                    String md5 = request->header("X-MD5");
                    md5.trim();
                    md5.toLowerCase();
                    if (md5.length() == 32) {
                        if (!Update.setMD5(md5.c_str())) {
                            Serial.println("OTA: setMD5 rejected (bad format)");
                        } else {
                            Serial.printf("OTA: MD5 target = %s\n", md5.c_str());
                        }
                    } else {
                        Serial.printf("OTA: X-MD5 ignored (length=%u)\n", md5.length());
                    }
                } else {
                    Serial.println("OTA: no X-MD5 header — proceeding without checksum");
                }
            }
            // isRunning() guard: when begin() was never called (gated request)
            // the remaining chunks/final must no-op silently instead of
            // printError-spamming per chunk.
            if (len && Update.isRunning() && !Update.hasError()) {
                // M3: size cap. Update.begin(UPDATE_SIZE_UNKNOWN) set the limit
                // to the OTA partition's capacity; reject an oversized upload
                // early with a clean abort instead of letting it run until a
                // generic short-write error near the end.
                if ((index + len) > Update.size()) {
                    Serial.printf("OTA: image exceeds partition (%u > %u) — abort\n",
                                  (unsigned)(index + len), (unsigned)Update.size());
                    Update.abort();
                } else if (Update.write(data, len) != len) {
                    Update.printError(Serial);
                }
            }
            if (final && Update.isRunning()) {
                if (!Update.end(true)) {
                    Update.printError(Serial);
                } else {
                    updateOnProbation = false;
                    Serial.printf("OTA: %u bytes written, awaiting reboot\n", (unsigned)(index + len));
                }
            }
        }
    );

    // Online-Update: HTTPS-pull from install.busware.de/ip4knx/manifest.json.
    server.on("/api/update/check", HTTP_GET, [](AsyncWebServerRequest *request){
        // GET, but side-effecting (spawns an outbound HTTPS task), so gate it
        // like the mutating routes — otherwise a cross-origin page could churn
        // the update state / spam install.busware.de. Same-origin frontend GETs
        // send no Origin and carry the device's own Host, so they pass.
        if (!mutationAllowed(request)) return;
        // Async: spawn the blocking HTTPS check on its own task and return the
        // current status immediately (state="checking"). Frontend polls
        // /api/update/status until it flips to available/idle/error.
        kickOffUpdateCheck();
        request->send(200, "application/json", updateStatusJson());
    });
    server.on("/api/update/install", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!mutationAllowed(request)) return;
#ifdef TULX32_RECOVERY
        // One application slot: firmware is installed from the recovery system.
        request->send(409, "application/json", "{\"error\":\"install through the recovery system\"}");
        return;
#endif
        bool ok = kickOffUpdateInstall();
        AsyncWebServerResponse *resp = request->beginResponse(ok ? 202 : 409,
            "application/json", updateStatusJson());
        request->send(resp);
    });
    server.on("/api/update/status", HTTP_GET, [](AsyncWebServerRequest *request){
        request->send(200, "application/json", updateStatusJson());
    });

#ifdef TULX32_RECOVERY
    // Restart into the recovery system (factory partition). Setting the boot
    // partition verifies the recovery image first and erases otadata; the
    // recovery points otadata back at the application as soon as it starts, so
    // a power cycle without an upload returns here.
    server.on("/api/recovery", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!mutationAllowed(request)) return;
        const esp_partition_t *factory = esp_partition_find_first(
            ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
        esp_err_t err = factory ? esp_ota_set_boot_partition(factory) : ESP_ERR_NOT_FOUND;
        if (err != ESP_OK) {
            request->send(500, "application/json",
                String("{\"error\":\"recovery not available: ") + esp_err_to_name(err) + "\"}");
            return;
        }
        Serial.println("Recovery: boot partition set, restarting");
        request->send(200, "application/json", "{\"status\":\"ok\"}");
        updateOnProbation = false;   // otadata is erased: nothing to fall back from
        pendingReboot = true;
        rebootTime = millis();
    });
#endif

    // Delete the stored KNX configuration (individual address, tunnel addresses,
    // routing settings) and restart. Wi-Fi credentials live elsewhere in NVS and
    // are kept. The wipe itself runs in loop(), not in the async_tcp task.
    server.on("/api/knx/reset", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!mutationAllowed(request)) return;
        Serial.println("Received request to reset the stored KNX configuration.");
        knxConfigResetPending = true;
        request->send(200, "application/json", "{\"status\":\"ok\"}");
        pendingReboot = true;
        rebootTime = millis();
    });

    // ProgMode toggle: accepts ?state=on|off|toggle (default: toggle).
    // Returns the new state after the operation.
    server.on("/api/progmode", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!mutationAllowed(request)) return;
        String state = "toggle";
        if (request->hasParam("state", true)) {
            state = request->getParam("state", true)->value();
        } else if (request->hasParam("state")) {
            state = request->getParam("state")->value();
        }
        bool newState;
        if (state == "on")        newState = true;
        else if (state == "off")  newState = false;
        else                      newState = !knx.progMode();
        // H2: don't mutate the KNX stack from the async_tcp task — defer the
        // write to loop(). The UI re-syncs to the real state via /api/status.
        progModeReqValue = newState;
        progModeReqPending = true;
        Serial.printf("ProgMode requested via web: %s (applied in loop)\n", newState ? "ON" : "OFF");
        String json = "{\"prog_mode\":";
        json += newState ? "true" : "false";
        json += "}";
        request->send(200, "application/json", json);
    });

    // Manual ACR0 readback. The read itself has to happen on the main task
    // (it touches the NCN link), so this only asks; /api/status carries the
    // answer one poll cycle later.
    server.on("/api/ncn/acr0", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!mutationAllowed(request)) return;
        acr0ReadRequested = true;
        Serial.println("ACR0 readback requested via web (applied in loop)");
        request->send(202, "application/json",
                      "{\"queued\":true,\"hint\":\"read acr0 from /api/status\"}");
    });

#ifdef NCN_ACR0_WRITE_TEST
    // Bench harness: write ACR0, then let loop() put it back. restore_ms is
    // capped and never optional — an unattended board must not be left with a
    // regulator switched off.
    // Deliberately not "/api/ncn/acr0/write": AsyncCallbackWebHandler treats a
    // registered URI as a prefix (url.startsWith(_uri + "/")), so the readback
    // handler above would answer this path instead — measured, not assumed.
    server.on("/api/ncn/acr0_write", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!mutationAllowed(request)) return;
        if (!request->hasParam("value", true) && !request->hasParam("value")) {
            request->send(400, "application/json", "{\"error\":\"value required\"}");
            return;
        }
        String vs = request->hasParam("value", true)
                        ? request->getParam("value", true)->value()
                        : request->getParam("value")->value();
        long v = strtol(vs.c_str(), nullptr, 0);
        if (v < 0 || v > 255) {
            request->send(400, "application/json", "{\"error\":\"value out of range\"}");
            return;
        }
        long restore = 10000;
        if (request->hasParam("restore_ms", true))
            restore = request->getParam("restore_ms", true)->value().toInt();
        else if (request->hasParam("restore_ms"))
            restore = request->getParam("restore_ms")->value().toInt();
        if (restore < 1000)  restore = 1000;
        if (restore > 60000) restore = 60000;

        // Restore to what is actually there now, falling back to the datasheet
        // reset value if nothing has been read back yet.
        acr0RestoreValue = acr0HaveReading ? acr0Value : ACR0_RESET_VALUE;
        acr0WriteValue = (uint8_t)v;
        acr0RestoreAt = millis() + (unsigned long)restore;
        acr0WritePending = true;
        Serial.printf("ACR0 write test requested: 0x%02X for %ld ms, restore to 0x%02X\n",
                      (uint8_t)v, restore, acr0RestoreValue);
        String j = "{\"queued\":true,\"value\":" + String(v) +
                   ",\"restore_ms\":" + String(restore) +
                   ",\"restore_value\":" + String(acr0RestoreValue) + "}";
        request->send(202, "application/json", j);
    });
#endif

    server.on("/api/status", HTTP_GET, [](AsyncWebServerRequest *request){
        String json = "{";
        
        // uptime
        uint32_t secs = millis() / 1000;
        uint32_t d = secs / 86400;
        uint8_t h = (secs % 86400) / 3600;
        uint8_t m = (secs % 3600) / 60;
        uint8_t s = secs % 60;
        char upStr[64];
        snprintf(upStr, sizeof(upStr), "%lud %02dh %02dm %02ds", (unsigned long)d, h, m, s);
        
        json += "\"uptime\":\"" + String(upStr) + "\",";
        // usb_guard_restart: the chip was reset over the USB port and the USB
        // reset guard restarted it once more (reset reads "sw" then).
        json += "\"boot\":{\"reset\":\"" + String(resetReasonName(esp_reset_reason())) +
                "\",\"usb_guard_restart\":" + String(busware_usb_reset_guard_was_usb() ? "true" : "false") + "},";
        json += "\"is_ap_mode\":" + String(isApMode ? "true" : "false") + ",";
        if (isApMode) {
            String mac = WiFi.softAPmacAddress();
            mac.replace(":", "");
            String apName = "TUL AP " + mac.substring(mac.length() - 4);
            json += "\"ssid\":\"" + apName + "\",";
            json += "\"ip\":\"" + WiFi.softAPIP().toString() + "\",";
            json += "\"mac\":\"" + WiFi.softAPmacAddress() + "\",";
            json += "\"wifi_connected\":true,";
        } else if (apOperating) {
            json += "\"ssid\":\"" + jsonEscape(apOpSsid) + "\",";
            json += "\"ip\":\"" + WiFi.softAPIP().toString() + "\",";
            json += "\"mac\":\"" + WiFi.softAPmacAddress() + "\",";
            json += "\"wifi_connected\":true,";
        } else {
            json += "\"ssid\":\"" + jsonEscape(WiFi.status() == WL_CONNECTED ? WiFi.SSID() : String("N/A")) + "\",";
            json += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
            json += "\"mac\":\"" + deviceMacString() + "\",";
            json += "\"wifi_connected\":" + String(WiFi.status() == WL_CONNECTED ? "true" : "false") + ",";
        }
        // Operating mode as stored, and the protected access point. The key
        // itself is never reported, only whether a valid one is stored.
        json += "\"wifi_mode\":\"" + String(apOpConfigured ? "access_point" : "station") + "\",";
        json += "\"ap\":{\"operating\":" + String(apOperating ? "true" : "false") +
                ",\"ssid\":\"" + jsonEscape(apStoredSsid) + "\"" +
                ",\"key_set\":" + String(apKeyStored ? "true" : "false") +
                ",\"clients\":" + String((apOperating || isApMode) ? WiFi.softAPgetStationNum() : 0) + "},";
        {
            // Live where the driver can say it: a failed Improv attempt stores
            // its network too, and the boot-time copy would then name the old
            // one. With the radio off the driver cannot, and the copy has to do.
            String staSsid = staStoredSsid;
            wifi_config_t sc = {};
            if (esp_wifi_get_config(WIFI_IF_STA, &sc) == ESP_OK) {
                char b[sizeof(sc.sta.ssid) + 1] = {0};
                memcpy(b, sc.sta.ssid, sizeof(sc.sta.ssid));
                staSsid = b;
            }
            json += "\"sta_ssid\":\"" + jsonEscape(staSsid) + "\",";
        }
#ifdef W5500_ETH
        json += "\"wifi_off_for_eth\":" + String(wifiOffForEth ? "true" : "false") + ",";
        json += "\"eth\":{";
        json += "\"present\":" + String(ethPresent ? "true" : "false") + ",";
        json += "\"link\":" + String(ethPresent && ETH.linkUp() ? "true" : "false") + ",";
        json += "\"active\":" + String(knxUseEthernet() ? "true" : "false") + ",";
        json += "\"ip\":\"" + String(ethPresent ? ETH.localIP().toString() : String("0.0.0.0")) + "\",";
        json += "\"mac\":\"" + String(ethPresent ? ETH.macAddress() : String("")) + "\",";
        json += "\"speed\":" + String(ethPresent && ETH.linkUp() ? ETH.linkSpeed() : 0);
        json += "},";
#endif
        json += "\"knx_configured\":" + String(knx.configured() ? "true" : "false") + ",";
        json += "\"prog_mode\":" + String(knx.progMode() ? "true" : "false") + ",";

        uint16_t pa = knx.individualAddress();
        json += "\"knx_pa\":\"" + String((pa >> 12) & 0x0F) + "." + String((pa >> 8) & 0x0F) + "." + String(pa & 0xFF) + "\",";
        
        json += "\"knx_led_pin\":" + String(KNX_LED) + ",";
        json += "\"knx_btn_pin\":" + String(KNX_BUTTON) + ",";
#ifdef KNX_TUNNELING
        json += "\"knx_max_tunnels\":" + String(KNX_TUNNELING) + ",";
#else
        json += "\"knx_max_tunnels\":0,";
#endif

        uint8_t activeClients = 0;
        auto dl = ((Bau091A&)knx.bau()).getPrimaryDataLinkLayer();
        if(dl) activeClients = dl->getActiveTunnelCount();
        json += "\"active_clients\":" + String(activeClients) + ",";
        // KNXnet/IP datagrams the gateway had to drop on receive since boot.
        json += "\"knxip_rx_dropped\":" + String(knx.platform().udpRxDropped()) + ",";
        // KNXnet/IP routing runs only once an individual address other than 15.15.0 is set,
        // and never over the protected access point (tunnelling only there).
        json += "\"knx_routing\":" + String(dl && dl->routingActive() ? "true" : "false") + ",";

        // Measurement counters since boot: loop() pass gaps, the KNXnet/IP receive
        // backlog, routing, and how tunnel clients acknowledge what they get.
        json += "\"loop\":{\"gap_max_ms\":" + String(loopGapMaxMs) +
                ",\"gap_max_at_s\":" + String(loopGapMaxAt / 1000) +
                ",\"gaps_over_1s\":" + String(loopGapsOver1s) + "},";
        json += "\"knxip\":{\"rx_backlog_peak\":" + String(knx.platform().udpRxBacklogPeak()) +
                ",\"rx_softap_dropped\":" + String(knx.platform().udpRxFromSoftAp()) +
                ",\"tx_softap_dropped\":" + String(knx.platform().udpTxToSoftAp()) +
                ",\"tx_failed\":" + String(knx.platform().udpTxFailed()) +
                ",\"tx_no_host_dropped\":" + String(knx.platform().udpTxToNoHost());
        if (dl) {
            const KnxIpStats& st = dl->stats();
            json += ",\"routing\":{\"tx\":" + String(st.routingTx) +
                    ",\"tx_failed\":" + String(st.routingTxFailed) +
                    ",\"queue_drops\":" + String(st.routingQueueDrops) +
                    ",\"queue_peak\":" + String(st.routingQueuePeak) +
                    ",\"tx_peak_per_s\":" + String(st.routingPeakPerSecond) +
                    ",\"rx_lost_message\":" + String(st.routingRxLostMessage) +
                    ",\"tx_lost_message\":" + String(st.routingTxLostMessage) +
                    ",\"rx_busy\":" + String(st.routingRxBusy) + "}";
            // PID 72 to 75 of the KNXnet/IP parameter object.
            const KnxIpCounters& pc = ((Bau091A&)knx.bau()).counters();
            json += ",\"counters\":{\"overflow_to_ip\":" + String(pc.overflowToIp()) +
                    ",\"overflow_to_knx\":" + String(pc.overflowToKnx()) +
                    ",\"transmit_to_ip\":" + String(pc.transmitToIp()) +
                    ",\"transmit_to_knx\":" + String(pc.transmitToKnx()) + "}";
            json += ",\"tunnel\":{\"requests\":" + String(st.tunnelRequests) +
                    ",\"acks\":" + String(st.tunnelAcks) +
                    ",\"config_requests\":" + String(st.configRequests) +
                    ",\"config_acks\":" + String(st.configAcks) +
                    ",\"ack_unknown_channel\":" + String(st.ackUnknownChannel) +
                    ",\"ack_foreign\":" + String(st.ackForeign) +
                    ",\"ack_stale\":" + String(st.ackStale) +
                    ",\"ack_error\":" + String(st.ackError) +
                    ",\"ack_rtt_max_ms\":" + String(st.ackRttMaxMs) +
                    ",\"resends\":" + String(st.tunnelResends) +
                    ",\"ack_timeouts\":" + String(st.tunnelAckTimeouts) +
                    ",\"queue_drops\":" + String(st.tunnelQueueDrops) +
                    ",\"queue_peak\":" + String(st.tunnelQueuePeak) +
                    ",\"queue_bytes_peak\":" + String(st.tunnelQueueBytesPeak) +
                    ",\"queued_bytes\":" + String(KnxIpTunnelConnection::QueuedBytes) +
                    ",\"rx_repeats\":" + String(st.tunnelRxRepeats) +
                    ",\"rx_out_of_order\":" + String(st.tunnelRxOutOfOrder) +
                    ",\"config_rx_repeats\":" + String(st.configRxRepeats) +
                    ",\"config_rx_out_of_order\":" + String(st.configRxOutOfOrder);
#ifdef KNX_TUNNELING
            // The open channels, each counted since its connect.
            json += ",\"slots\":[";
            const KnxIpTunnelConnection* slots = dl->tunnelSlots();
            bool firstSlot = true;
            for (int i = 0; i < KNX_TUNNELING; i++) {
                const KnxIpTunnelConnection& t = slots[i];
                if (t.ChannelId == 0)
                    continue;
                json += firstSlot ? "{" : ",{";
                firstSlot = false;
                json += "\"channel\":" + String(t.ChannelId) +
                        ",\"ia\":\"" + String((t.IndividualAddress >> 12) & 0x0F) + "." +
                        String((t.IndividualAddress >> 8) & 0x0F) + "." + String(t.IndividualAddress & 0xFF) + "\"" +
                        ",\"config\":" + String(t.IsConfig ? "true" : "false") +
                        ",\"requests\":" + String(t.StatRequests) +
                        ",\"acks\":" + String(t.StatAcks) +
                        ",\"resends\":" + String(t.StatResends) +
                        ",\"drops\":" + String(t.StatDrops) +
                        ",\"queued\":" + String(t.TxCount) +
                        ",\"queue_peak\":" + String(t.StatQueuePeak) +
                        ",\"repeats\":" + String(t.StatRepeats) +
                        ",\"out_of_order\":" + String(t.StatOutOfOrder) + "}";
            }
            json += "]";
#endif
            json += "}";
        }
        json += "},";
        
        auto tpLayer = ((Bau091A&)knx.bau()).getSecondaryDataLinkLayer();
        if (tpLayer) {
            auto& tp = tpLayer->getTPUart();
            auto& stats = tp.getStatistics();
            auto& sys = tp.getSystemState();
            json += "\"rx_bytes\":" + String(stats.getRxBusBytes()) + ",";
            json += "\"tx_bytes\":" + String(stats.getTxFrameBytes()) + ",";
            json += "\"rx_frames\":" + String(stats.getRxFrames()) + ",";
            json += "\"tx_frames\":" + String(stats.getTxFrames()) + ",";
            json += "\"bus_load\":" + String(stats.getBusLoad()) + ",";
            json += "\"ncn\":{";
            json += "\"type\":\"NCN5120/5121/5130\",";
            json += "\"state\":\"" + String(tp.getBcuStateInfo()) + "\",";
            json += "\"connected\":" + String(tp.isConnected() ? "true" : "false") + ",";
            // The bus usable now: false 2-3 s after the chip falls silent, or without
            // bus voltage. Tunnel clients get E_KNX_CONNECTION from it.
            json += "\"bus_operational\":" + String(tp.busOperational() ? "true" : "false") + ",";
            json += "\"unanswered_probes\":" + String(tp.unansweredProbes()) + ",";
            json += "\"baud\":" + String(tp.getBaudrate()) + ",";
            json += "\"mode\":\"" + String(sys.modeString()) + "\",";
            json += "\"v20v\":"  + String(sys.v20v()  ? "true" : "false") + ",";
            json += "\"vdd2\":"  + String(sys.vdd2()  ? "true" : "false") + ",";
            json += "\"vbus\":"  + String(sys.vbus()  ? "true" : "false") + ",";
            json += "\"vfilt\":" + String(sys.vfilt() ? "true" : "false") + ",";
            json += "\"xtal\":"  + String(sys.xtal()  ? "true" : "false") + ",";
            json += "\"thermal_warning\":" + String(sys.thermalWarning() ? "true" : "false") + ",";
            json += "\"self_test\":\"" + String(ncnSelfTestText(ncnSelfTest)) + "\",";
            json += "\"rx_discarded\":" + String(stats.getRxDiscardedBytes()) + ",";
            json += "\"uart_parity_err\":" + String(tp.uartParityErrors()) + ",";
            json += "\"uart_frame_err\":" + String(tp.uartFrameErrors()) + ",";
            json += "\"uart_line_err_unexpected\":" + String(tp.uartUnexpectedLineErrors()) + ",";
            json += "\"acr0_dropped\":" + String(tp.internalRegisterDropped()) + ",";
            json += "\"rx_stack_free\":" + String(tp.rxTaskStackFree()) + ",";
            json += "\"desync_resets\":" + String(tp.desyncResets()) + ",";
            json += "\"tx_dropped\":" + String(tp.txDropped()) + ",";
            // Acknowledges the receive task had to park, how long until written;
            // resets for a missing confirmation; queue high water; confirmations
            // that came outside the echo path (since boot).
            json += "\"ack_parked\":" + String(tp.ackParked()) + ",";
            json += "\"ack_park_replaced\":" + String(tp.ackParkReplaced()) + ",";
            json += "\"ack_park_written\":" + String(tp.ackParkWritten()) + ",";
            json += "\"ack_park_age_max_us\":" + String(tp.ackParkAgeMaxUs()) + ",";
            json += "\"ack_park_dropped\":" + String(tp.ackParkDropped()) + ",";
            json += "\"tx_watchdog_resets\":" + String(tp.txWatchdogResets()) + ",";
            json += "\"tx_queue_peak\":" + String((unsigned)tp.txQueuePeak()) + ",";
            json += "\"orphan_cons\":" + String(tp.orphanCons()) + ",";
            json += "\"orphan_cons_idle\":" + String(tp.orphanConsIdle()) + ",";
#ifdef TPUART_DROP_TEST_MS
            json += "\"drop_test\":{\"resets\":" + String(tp.dropTestResets()) +
                    ",\"armed_while_pending\":" + String(tp.dropTestArmedWhilePending()) +
                    ",\"second_round\":" + String(tp.dropTestSecondRound()) +
                    ",\"last_reset_ms\":" + String(tp.dropTestResetMs()) + "},";
#endif
            // Whether the transceiver acknowledges by itself. It should not: it never
            // gets the address, so every acknowledge is the host's decision.
            json += "\"auto_ack\":" + String(tp.isAutoAcknowledge() ? "true" : "false") + ",";
#ifdef TPUART_CON_DIAG
            {
                using R = TPUart::Receiver;
                const R& r = tp.conDiag();
                json += "\"con_diag\":{\"data_cons\":" + String(r._diagDataCons) +
                        ",\"orphan_cons\":" + String(r._diagOrphanCons) +
                        ",\"ackn_other\":" + String(r._diagAcknOther) +
                        ",\"ackn_timeout\":" + String(r._diagAcknTimeout) +
                        ",\"state_taken\":" + String(r._diagStateTaken) + ",\"other_vals\":\"";
                for (uint8_t i = 0; i < R::DIAG_SNAPS; i++) {
                    char b[4];
                    snprintf(b, sizeof b, "%02X ", r._diagOtherVal[i]);
                    json += b;
                }
                json += "\",\"snaps\":[";
                const uint32_t n = r._diagSnapCount;
                const uint8_t k = n < R::DIAG_SNAPS ? n : R::DIAG_SNAPS;
                for (uint8_t s = 0; s < k; s++) {
                    const uint8_t slot = (n - 1 - s) % R::DIAG_SNAPS; // newest first
                    json += s ? ",\"" : "\"";
                    json += r._diagSnapTx[slot] ? "tx " : "-- ";
                    for (uint8_t i = 0; i < R::DIAG_HIST; i++) {
                        char b[10];
                        snprintf(b, sizeof b, "%02X+%u ", r._diagSnap[slot][2 * i], r._diagSnap[slot][2 * i + 1]);
                        json += b;
                    }
                    json += "\"";
                }
                json += "]},";
            }
#endif
            json += "\"acr0\":" + acr0StatusJson(tp.internalRegisterTimeouts());
            json += "}";
        } else {
            json += "\"rx_bytes\":0,";
            json += "\"tx_bytes\":0,";
            json += "\"rx_frames\":0,";
            json += "\"tx_frames\":0,";
            json += "\"bus_load\":0,";
            json += "\"ncn\":{\"type\":\"NCN5120/5121/5130\",\"state\":\"NoLayer\","
                    "\"connected\":false,\"bus_operational\":false,\"unanswered_probes\":0,\"baud\":0,\"mode\":\"-\","
                    "\"v20v\":false,\"vdd2\":false,\"vbus\":false,\"vfilt\":false,"
                    "\"xtal\":false,\"thermal_warning\":false,";
            json += "\"self_test\":\"" + String(ncnSelfTestText(ncnSelfTest)) + "\",";
            json += "\"rx_discarded\":0,";
            json += "\"uart_parity_err\":0,";
            json += "\"uart_frame_err\":0,";
            json += "\"uart_line_err_unexpected\":0,";
            json += "\"acr0_dropped\":0,";
            json += "\"rx_stack_free\":0,";
            json += "\"desync_resets\":0,";
            json += "\"tx_dropped\":0,";
            json += "\"ack_parked\":0,\"ack_park_replaced\":0,\"ack_park_written\":0,"
                    "\"ack_park_age_max_us\":0,\"ack_park_dropped\":0,\"tx_watchdog_resets\":0,\"tx_queue_peak\":0,"
                    "\"orphan_cons\":0,\"orphan_cons_idle\":0,";
            json += "\"auto_ack\":false,";
            json += "\"acr0\":" + acr0StatusJson(0) + "}";
        }

        // Build info
        json += ",\"build\":{";
        json += "\"version\":\"" + String(FIRMWARE_VERSION) + "\",";
        json += "\"number\":" + String(BUILD_NUMBER) + ",";
        json += "\"git\":\"" + String(BUILD_GIT) + "\",";
        const esp_partition_t* running_p = esp_ota_get_running_partition();
        const char* part_label = running_p ? running_p->label : "?";
        const char* state_str = "?";
        if (running_p) {
            esp_ota_img_states_t st;
            if (esp_ota_get_state_partition(running_p, &st) == ESP_OK) {
                switch (st) {
                    case ESP_OTA_IMG_NEW:            state_str = "new"; break;
                    case ESP_OTA_IMG_PENDING_VERIFY: state_str = "pending_verify"; break;
                    case ESP_OTA_IMG_VALID:          state_str = "valid"; break;
                    case ESP_OTA_IMG_INVALID:        state_str = "invalid"; break;
                    case ESP_OTA_IMG_ABORTED:        state_str = "aborted"; break;
                    case ESP_OTA_IMG_UNDEFINED:      state_str = "undefined"; break;
                }
            }
        }
        json += "\"partition\":\"" + String(part_label) + "\",";
        json += "\"ota_state\":\"" + String(state_str) + "\",";
#ifdef TULX32_RECOVERY
        json += "\"recovery\":true";
#else
        json += "\"recovery\":false";
#endif
        json += "},";

        // Hardware info
        json += "\"hardware\":{";
        json += "\"chip_model\":\"" + String(ESP.getChipModel()) + "\",";
        json += "\"chip_rev\":" + String(ESP.getChipRevision()) + ",";
        json += "\"cpu_freq\":" + String(ESP.getCpuFreqMHz()) + ",";
        json += "\"heap_total\":" + String(ESP.getHeapSize()) + ",";
        json += "\"heap_free\":" + String(ESP.getFreeHeap());
        json += "}";

        json += "}";
        request->send(200, "application/json", json);
    });

    server.begin();
    Serial.println("Webserver started.");

    if (MDNS.begin("tul")) {
        MDNS.addService("http", "tcp", 80);
        Serial.println("mDNS responder started: http://tul.local");
    }

    // Wait for connection OR wait for Improv/Button. With the cable up there is
    // nothing to wait for — Improv keeps being served from loop(). That holds
    // for a cable that got its address only after the boot window as well;
    // loop() then takes the radio back. The same goes for the protected access
    // point: it is up already, and the button is handled in loop(). And a
    // restart the web UI asked for (settings saved from the setup access point)
    // is loop()'s to do: it must not wait for the end of this window.
    while (!wifiOffForEth && !apOperating && !pendingReboot && WiFi.status() != WL_CONNECTED &&
#ifdef W5500_ETH
           !knxUseEthernet() &&
#endif
           (millis() - bootTime < improvWindowMs)) {
#ifndef DISABLE_IMPROV
        improvSerial.handleSerial();
#endif
        // Keep the KNX stack alive: NCN5130 sends U_State/U_SystemStat replies
        // every second. Without knx.loop(), the receiver's _lastReceivedTime
        // stale-detect (5s) flips BCU to DISCONNECTED, which silently drops
        // every L_Data.req in TpUartDataLinkLayer::sendFrame.
        knx.loop();
        if (isApMode) {
            dnsServer.processNextRequest();
        }

        bool currentButtonState = serviceProgButton();
        if (currentButtonState == LOW && buttonState == HIGH) {
            buttonPressStart = millis();
        } else if (currentButtonState == LOW && buttonState == LOW) {
            if (!isApMode && (millis() - buttonPressStart > 2000)) {
                Serial.println("Button held > 2s during boot - Starting Access Point!");
                // A stored network out of reach is retried back to back by the
                // core auto-reconnect; stop the station, or the SoftAP is off
                // its channel most of the time and nobody can join it. Like the
                // AP itself, this lasts until the next restart.
                quietStation();   // keeps the stored network
                WiFi.mode(WIFI_AP_STA);
                String mac = WiFi.softAPmacAddress();
                mac.replace(":", "");
                String apName = "TUL AP " + mac.substring(mac.length() - 4);
                WiFi.softAP(apName.c_str());
                dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());
                isApMode = true;
                apModeIsOnboarding = false;   // asked for: stays open at the cable
                apConnectAuthorized = true;   // button = physical presence
                Serial.print("AP IP Address: ");
                Serial.println(WiFi.softAPIP());

                // Optional: clear credentials so it stays in AP mode if it was failing?
                // Let's just start AP.
            }
        }
        buttonState = currentButtonState;
        
        delay(10);
    }

    if (improvConnected) {
        Serial.println("[Info] WiFi configured via Improv");
    }

#ifdef W5500_ETH
    // knx.start() already joined the routing group on the right interface, so
    // record where we are instead of letting loop() see a change and rejoin for
    // nothing.
    activeIf = currentActiveIf();
#endif

    if (wifiOffForEth) {
        digitalWrite(KNX_LED, LOW);   // LED ON: the gateway is up, over the wire
    } else if (apOperating) {
        digitalWrite(KNX_LED, LOW);   // LED ON: the gateway is up, on its own access point
    } else if (WiFi.status() == WL_CONNECTED) {
        Serial.println("WiFi connected!");
        Serial.print("IP Address: ");
        Serial.println(WiFi.localIP());
        if (isApMode) {
            Serial.println("Shutting down AP as Station connected successfully.");
            WiFi.softAPdisconnect(true);
            WiFi.mode(WIFI_STA);
            isApMode = false;
            apModeIsOnboarding = false;
        }
        digitalWrite(KNX_LED, LOW); // LED ON (Active Low)
    } else {
#ifdef W5500_ETH
        // A gateway that is reachable over the cable needs no recovery AP;
        // opening one would only put an unprotected SSID on the air.
        if (!isApMode && knxUseEthernet()) {
            Serial.print("WiFi not connected, but ethernet is up: ");
            Serial.println(ETH.localIP());
        } else
#endif
        if (!isApMode) {
            Serial.println("[Warning] WiFi not connected - Starting Fallback Access Point!");
            // The stored network is out of reach, and the core auto-reconnect
            // retries it back to back (NO_AP_FOUND counts as reconnectable),
            // scanning every channel each time. The SoftAP shares the radio and
            // is off its channel most of the time: clients time out
            // authenticating and nobody gets onto the AP. Stop that loop;
            // loop() tries the network once every FALLBACK_STA_RETRY_MS instead.
            quietStation();   // keeps the stored network, sets lastFallbackRetry
            WiFi.mode(WIFI_AP_STA);
            String mac = WiFi.softAPmacAddress();
            mac.replace(":", "");
            String apName = "TUL AP " + mac.substring(mac.length() - 4);
            WiFi.softAP(apName.c_str());
            Serial.print("AP IP Address: ");
            Serial.println(WiFi.softAPIP());
            dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());
            isApMode = true;
            apModeIsFallback = true;
        }
        digitalWrite(KNX_LED, LOW); // LED ON anyway
    }
}

// Is there an interface that could carry KNXnet/IP right now? The ethernet build
// tracks which one that is; everywhere else it is the station, and "associated"
// alone is not enough — a station holding 0.0.0.0 has no netif to join on.
static bool knxNetworkUp() {
#ifdef W5500_ETH
    return currentActiveIf() != IF_NONE;
#else
    return apOperating ||
           (WiFi.status() == WL_CONNECTED && (uint32_t)WiFi.localIP() != 0);
#endif
}

// Re-arm the KNXnet/IP routing group on whatever interface carries us now.
// enabled(false/true) is closeMultiCast() + setupMultiCast() on the IP data
// link layer; only call it when an interface is actually up (see loop()).
//
// Not only for the ethernet build: a multicast membership belongs to the
// interface that held it, and it does not survive that interface going down and
// coming back. Without this the gateway keeps link and address after the network
// returns, reports a healthy state, and answers no SEARCH_REQUEST until someone
// power-cycles it.
static void knxRejoinRouting(const char* why) {
    auto ipDl = ((Bau091A&)knx.bau()).getPrimaryDataLinkLayer();
    if (!ipDl)
        return;

    if (!ipDl->enabled()) {
        // No endpoint at all, including a join that failed at boot or on the
        // previous attempt. Opening it is exactly what is missing then.
        Serial.printf("KNX: opening routing group on %s\n", why);
        ipDl->enabled(true);
        return;
    }

    Serial.printf("KNX: rejoining routing group on %s\n", why);
    ipDl->enabled(false);
    ipDl->enabled(true);
}

#ifdef W5500_ETH
// An AP that only exists for want of a network has nothing left to do once the
// cable carries the gateway: the fallback AP, and the onboarding AP as long as
// nobody is connected to it. The button AP was asked for and stays.
static bool apObsoleteForEthernet() {
    return isApMode && (apModeIsFallback ||
                        (apModeIsOnboarding && WiFi.softAPgetStationNum() == 0));
}

static void leaveApForEthernet() {
    Serial.printf("%s: ethernet carries the gateway, leaving AP mode\n",
                  apModeIsFallback ? "Fallback-AP" : "Onboarding-AP");
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    dnsServer.stop();
    isApMode = false;
    apModeIsFallback = false;
    apModeIsOnboarding = false;
    apConnectAuthorized = false;
    digitalWrite(KNX_LED, LOW); // LED ON (Active Low)
}
#endif

uint32_t lastWifiCheck = 0;
bool wasConnected = true;

// Rollback gate, part 1. The Arduino core's initArduino() runs before setup()
// and, unless this weak hook says otherwise, marks a PENDING_VERIFY image
// valid on the spot (cores/esp32/esp32-hal-misc.c). Without this override the
// 30 s gate in loop() never saw PENDING_VERIFY and a freshly updated image
// that crashed in setup() or early loop() was kept instead of rolled back.
extern "C" bool verifyRollbackLater() { return true; }

// WiFi active-reconnect watchdog. The core auto-reconnect recovers a clean
// disassociation but NOT a silent drop or a lost DHCP lease; these track the
// down-duration so loop() can force a fresh re-association + DHCP itself.
#define WIFI_WATCHDOG_GRACE_MS  30000UL   // let core auto-reconnect try first
#define WIFI_WATCHDOG_RETRY_MS  30000UL   // then force begin() at this cadence
#define FALLBACK_STA_RETRY_MS   60000UL   // fallback AP: one try at the stored network per minute
#define FALLBACK_STA_RETRY_BUSY_MS 300000UL  // ... every 5 min while a client is on the AP
uint32_t wifiDownSince     = 0;           // 0 = link considered up
uint32_t lastReconnectKick = 0;           // last forced WiFi.begin() timestamp

void loop() {
    const uint32_t passAt = millis();

    // For PID_KNXNETIP_DEVICE_STATE: whether the IP side can carry KNXnet/IP.
    static uint32_t ipStateAt = 0;
    if (passAt - ipStateAt >= 1000) {
        ipStateAt = passAt;
        ((Bau091A&)knx.bau()).ipNetworkUp(knxNetworkUp());
    }
    if (loopLastPassAt != 0) {   // the first pass follows setup(), which is not a gap
        const uint32_t gap = passAt - loopLastPassAt;
        if (gap > loopGapMaxMs) {
            loopGapMaxMs = gap;
            loopGapMaxAt = passAt;
        }
        if (gap > 1000)
            loopGapsOver1s = loopGapsOver1s + 1;
    }
    loopLastPassAt = passAt;

    knx.loop();

    // H2: apply web-requested progMode change here (main task only).
    if (progModeReqPending) {
        bool v = progModeReqValue;
        progModeReqPending = false;
        knx.progMode(v);
    }

    // Rollback gate, part 2. The bootloader is built with
    // CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y, so a freshly updated partition
    // boots as PENDING_VERIFY and stays there (verifyRollbackLater() above
    // keeps the core from confirming it early). Any reset before this point —
    // crash, watchdog, power loss, a restart over KNX — makes the bootloader
    // revert to the previous slot. 30 s of loop() is the gate; a restart the
    // web UI asks for waits for it (updateOnProbation).
    if (updateOnProbation && millis() > 30000) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        Serial.printf("OTA: %s app valid (was PENDING_VERIFY)\n",
                      err == ESP_OK ? "marked" : "FAILED to mark");
        updateOnProbation = false;
    }

    // BCU watchdog: if the secondary DLL has been disconnected for >10s,
    // force a reset() which sends U_RESET_REQ. The stack's passive recovery
    // (only triggered when _interface->available()) doesn't fire reliably
    // because the UART task drains the buffer before process() can see it.
    static unsigned long lastBcuRecoveryAttempt = 0;
    if (millis() - lastBcuRecoveryAttempt > 10000) {
        lastBcuRecoveryAttempt = millis();
        auto tpDl = ((Bau091A&)knx.bau()).getSecondaryDataLinkLayer();
        if (tpDl && !tpDl->getTPUart().isConnected()) {
            Serial.println("BCU disconnected, forcing TPUart reset");
            tpDl->getTPUart().reset();
        }
    }

#ifdef W5500_ETH
    // Which interface carries KNX changes under us when the cable is plugged or
    // pulled, and the routing multicast group is joined on exactly one netif —
    // so the join has to follow. It may only follow to an interface that exists
    // AND has an address: setupMultiCast() calls fatalError() (an endless blink
    // loop) on a missing netif, and a parked radio has no STA netif at all.
    if (millis() - lastIfCheck > 1000) {
        lastIfCheck = millis();
        ActiveIf now = currentActiveIf();
        if (now != activeIf) {
            Serial.printf("Interface: %s -> %s\n", activeIfName(activeIf), activeIfName(now));
            activeIf = now;
            if (now == IF_ETH) {
                if (apObsoleteForEthernet()) {
                    // The fallback and the onboarding AP exist only because no
                    // network was reachable. One is now — close it, same as the
                    // STA re-association exit below does.
                    leaveApForEthernet();
                }
                // The button AP is left alone, and so is an onboarding AP with a
                // client — somebody is using it right now. The branch below
                // closes the onboarding AP once that client has left.
                if (!isApMode && WiFi.getMode() != WIFI_OFF) {
                    wifiRadioPark("ethernet took over");
                }
                knxRejoinRouting("ethernet");
            } else if (now == IF_WIFI) {
                knxRejoinRouting("wifi");
            } else {
                // Nothing carries the gateway any more (cable pulled). Get the
                // radio back, as station or protected access point; the rejoin
                // follows once it carries, on the next transition through this
                // same check.
                wifiRadioResumeForOperation("ethernet link lost");
            }
        } else if (now == IF_ETH && wifiResumedAt && !isApMode && !pendingReboot &&
                   WiFi.getMode() != WIFI_OFF &&
                   WiFi.scanComplete() != WIFI_SCAN_RUNNING &&
                   millis() - wifiResumedAt > WIFI_REPARK_MS) {
            // The web UI woke the radio for a scan but nobody followed up with
            // a connect (that path reboots). Back to cable-only, or the two
            // interfaces share the subnet again for the rest of the uptime.
            wifiRadioPark("web UI finished with the radio");
        } else if (now == IF_ETH && !wifiOffForEth && !wifiResumedAt && !pendingReboot &&
                   WiFi.getMode() != WIFI_OFF &&
                   WiFi.scanComplete() != WIFI_SCAN_RUNNING &&
                   (!isApMode || apObsoleteForEthernet())) {
            // The radio is still on from boot although the cable carries. The
            // cable got its address after the boot window had handed the gateway
            // to the radio, but before setup() ended, so the branch above never
            // saw a change: a station still trying to connect, or the open
            // onboarding AP. Also reached once the last client has left an
            // onboarding AP that was in use when the cable took over.
            if (isApMode) {
                leaveApForEthernet();
            }
            wifiRadioPark("ethernet took over");
            knxRejoinRouting("ethernet");
        }
    }
#endif

#ifdef KNX_REJOIN_TEST_MS
    // Bench harness only, never defined in a release build: closes and reopens
    // the KNXnet/IP endpoint every N ms, as an interface change does, so that
    // path can be exercised without pulling a cable or dropping the WiFi.
    static unsigned long lastRejoinTest = 0;
    if (millis() - lastRejoinTest > KNX_REJOIN_TEST_MS) {
        lastRejoinTest = millis();
        knxRejoinRouting("bench");
    }
#endif

    // Keep the routing group alive in networks where nobody asks. A switch or
    // access point that snoops IGMP ages its table out after a few minutes and
    // relies on a querier to refresh it; in a network without one — which is what
    // most homes and small installations are — multicast to this device simply
    // stops, while link, address and status page stay healthy. Measured in the lab:
    // the group was gone minutes after boot and a single query brought it back.
    // Two minutes is comfortably inside the usual aging time, and costs one small
    // packet. Not a leave-and-join: that would prune the group for the moment it
    // takes to come back.
    static unsigned long lastMcastRefresh = 0;
    if (millis() - lastMcastRefresh > 120000UL) {
        lastMcastRefresh = millis();
        auto ipDl = ((Bau091A&)knx.bau()).getPrimaryDataLinkLayer();
        if (ipDl) {
            if (!ipDl->enabled() && knxNetworkUp()) {
                // No endpoint while an interface is up: a join can fail at boot or
                // on a socket shortage, and neither produces the interface edge the
                // other two call sites wait for. Without this the gateway stays
                // silent until someone power-cycles it.
                knxRejoinRouting("retry");
            } else {
                ipDl->refreshMultiCast();
            }
        }
    }

    // Track the NCN link so /api/status reports what is true now, not what was
    // true at boot. Without this a stick that started with no bus attached kept
    // reporting the boot FAIL after the stack had already reconnected itself.
    static unsigned long lastNcnPoll = 0;
    if (millis() - lastNcnPoll > 1000) {
        lastNcnPoll = millis();
        auto tpDl = ((Bau091A&)knx.bau()).getSecondaryDataLinkLayer();
        uint8_t now = NCN_ST_NO_DL;
        if (tpDl) {
            auto& tp = tpDl->getTPUart();
            auto& sys = tp.getSystemState();
            now = !tp.isConnected()               ? NCN_ST_NO_UART
                : sys.vbus()                      ? NCN_ST_OK
                                                  : NCN_ST_OK_NO_VBUS;

            // Report line-integrity events when they move. Silence is the normal
            // case, so a single line is worth more than a periodic zero.
            // Report only what is not self-inflicted: each register answer raises
            // the parity count by one on its own, so the raw counter would
            // announce our own diagnostics as if the link were degrading.
            static unsigned int lastUnexpected = 0;
            const unsigned int unexpected = tp.uartUnexpectedLineErrors();
            if (unexpected != lastUnexpected) {
                Serial.printf("NCN UART line errors (unexpected): %u (+%d) "
                              "[raw parity %u, frame %u]\n",
                              unexpected, (int)(unexpected - lastUnexpected),
                              tp.uartParityErrors(), tp.uartFrameErrors());
                lastUnexpected = unexpected;
            }
            // Discards are reported, not re-driven: a fault sequence retries on
            // its own through the bounded path below, and re-requesting here
            // would loop for as long as the line keeps erroring — one read and
            // one log line per second, forever. Damped for the same reason.
            static unsigned int lastDropped = 0, loggedDrops = 0;
            const unsigned int dropped = tp.internalRegisterDropped();
            if (dropped != lastDropped) {
                if (loggedDrops < 3 || (dropped % 60) == 0) {
                    Serial.printf("ACR0 reading discarded (line error in flight), total %u\n", dropped);
                    loggedDrops++;
                }
                lastDropped = dropped;
            }

            // --- ACR0 readback, see the globals for why ---------------------
            // Arm on the falling edge of VDD2. Per DS p.23 a VFILT brown-out
            // takes DC2 and V20V down together, so V20V staying high already
            // points away from the supply; ACR0 then says whether DC2EN is off.
            static bool vdd2Seen = false;
            static bool vdd2Last = true;
            if (tp.isConnected()) {
                const bool v = sys.vdd2();
                // Two ways in. The falling edge is the obvious one. The other is
                // finding VDD2 already low on the first look — which is exactly
                // how the original report presented itself (low across several
                // reboots, ACR0 surviving each one) and which an edge detector
                // by construction never sees.
                // SystemState starts out all-zero, so vdd2() reads false before
                // the first U_SystemStat.ind has been processed — on a stick
                // whose bus arrives late that would look like a fault. A real
                // low has the neighbouring rails reporting in, so require that.
                const bool railsReporting = sys.vbus() || sys.vfilt() || sys.v20v();
                const bool edge    = vdd2Seen && vdd2Last && !v;
                const bool bootLow = !vdd2Seen && !v && railsReporting;
                if ((edge || bootLow) && !acr0HaveFault && !acr0FaultPending) {
                    Serial.printf("VDD2 %s (V20V=%d VFILT=%d VBUS=%d) - reading ACR0 back\n",
                                  edge ? "dropped" : "low on first look",
                                  sys.v20v(), sys.vfilt(), sys.vbus());
                    acr0FaultPending = true;
                    acr0FaultHaveFirst = false;
                    acr0FaultAttempts = 0;
                    acr0ReadRequested = true;
                }
                // Only a populated SystemState counts as "seen". Recording the
                // all-zero default would latch vdd2Seen=true with vdd2Last=false,
                // after which the edge (wants vdd2Last true) and the boot-low
                // path (wants vdd2Seen false) can both never fire again — the
                // very case this is here to catch would be lost for the whole
                // uptime.
                if (railsReporting) {
                    vdd2Last = v;
                    vdd2Seen = true;
                }
            }

            // Collect an answered read. internalRegisterReadAt() changes per
            // answer, which is what distinguishes a fresh value from the last.
            if (tp.internalRegisterValid() &&
                tp.internalRegisterRequest() == U_INT_REG_RD_REQ_ACR0) {
                const unsigned long at = tp.internalRegisterReadAt();
                if (!acr0HaveReading || at != acr0ReadAtMs) {
                    const uint8_t v = tp.internalRegisterValue();
                    acr0Value = v;
                    acr0ReadAtMs = at;
                    acr0HaveReading = true;
                    Serial.printf("ACR0 = 0x%02X (V20VEN=%d DC2EN=%d XCLKEN=%d TRIGEN=%d V20VCLIMIT=%d)\n",
                                  v, !!(v & ACR0_FLAG_V20VEN), !!(v & ACR0_FLAG_DC2EN),
                                  !!(v & ACR0_FLAG_XCLKEN), !!(v & ACR0_FLAG_TRIGEN),
                                  v & ACR0_MASK_V20VCLIMIT);
                    if (acr0FaultPending) {
                        if (sys.vdd2()) {
                            // The rail recovered before the reading could be
                            // confirmed; it says nothing about the fault.
                            acr0FaultPending = false;
                            acr0FaultHaveFirst = false;
                        } else if (!acr0FaultHaveFirst) {
                            acr0FaultFirstValue = v;
                            acr0FaultHaveFirst = true;
                            acr0ReadRequested = true;   // confirm before believing
                            Serial.printf("  ^ VDD2 low, first reading 0x%02X - confirming\n", v);
                        } else if (!(v & ACR0_FLAG_V20VEN) && sys.v20v()) {
                            // The value says the 20 V regulator is disabled while
                            // the rail reports it in range — those cannot both be
                            // true, so this byte is not ACR0. Catches the one
                            // collision that agreement alone would not: U_State.ind
                            // is deterministically 0x07, so two of them would
                            // confirm each other.
                            Serial.printf("  ^ reading 0x%02X contradicts the V20V rail - discarding\n", v);
                            acr0FaultHaveFirst = false;
                        } else if (v == acr0FaultFirstValue) {
                            acr0FaultValue = v;
                            acr0FaultAtMs = at;
                            acr0HaveFault = true;
                            acr0FaultPending = false;
                            acr0FaultHaveFirst = false;
                            Serial.printf("  ^ confirmed 0x%02X with VDD2 low: DC2 is %s\n", v,
                                          (v & ACR0_FLAG_DC2EN) ? "enabled, so the regulator itself is out of range"
                                                                : "DISABLED in ACR0 - something switched DC2EN off");
                        } else {
                            // Two different values means at least one of them was
                            // not the register. Throw both away.
                            Serial.printf("  ^ readings disagree (0x%02X vs 0x%02X) - discarding both\n",
                                          acr0FaultFirstValue, v);
                            acr0FaultHaveFirst = false;
                        }
                    }
                }
            }

#ifdef NCN_ACR0_WRITE_TEST
            // Restore first: if a write is still queued behind it, the restore
            // deadline of that write is what counts, not this one.
            if (acr0RestoreAt != 0 && (long)(millis() - acr0RestoreAt) >= 0) {
                if (tp.writeInternalRegister(U_INT_REG_WR_REQ_ACR0, acr0RestoreValue)) {
                    Serial.printf("ACR0 restore -> 0x%02X (rails now V20V=%d VDD2=%d VFILT=%d)\n",
                                  acr0RestoreValue, sys.v20v(), sys.vdd2(), sys.vfilt());
                    acr0RestoreAt = 0;
                    acr0ReadRequested = true;   // prove the restore landed
                }
            }
            if (acr0WritePending) {
                if (tp.writeInternalRegister(U_INT_REG_WR_REQ_ACR0, acr0WriteValue)) {
                    Serial.printf("ACR0 write -> 0x%02X (rails before V20V=%d VDD2=%d VFILT=%d)\n",
                                  acr0WriteValue, sys.v20v(), sys.vdd2(), sys.vfilt());
                    acr0WritePending = false;
                    acr0ReadRequested = true;   // did it land?
                }
            }
#endif
            // An outstanding fault reading keeps asking: a read that timed out
            // must not quietly forfeit the one measurement worth having. The
            // bound counts completed attempts; a request that stays parked
            // because the line never goes quiet retries silently and for free,
            // which is the behaviour we want on a busy bus.
            if (acr0FaultPending && !acr0ReadRequested && !tp.internalRegisterPending()) {
                if (acr0FaultAttempts < ACR0_FAULT_MAX_ATTEMPTS) {
                    acr0FaultAttempts = acr0FaultAttempts + 1;
                    acr0ReadRequested = true;
                } else {
                    Serial.println("ACR0: giving up on the fault reading (no quiet line)");
                    acr0FaultPending = false;
                    acr0FaultHaveFirst = false;
                }
            }

        }
        if (now != ncnSelfTest) {
            Serial.printf("NCN state: %s -> %s\n",
                          ncnSelfTestText(ncnSelfTest), ncnSelfTestText(now));
            ncnSelfTest = now;
        }
    }

    // Issuing is attempted on every pass rather than once a second. The guards
    // refuse while the line is busy, and the stack's own state poll runs at 1 Hz
    // as well — retrying at 1 Hz could phase-lock against it and never find a
    // quiet window. At loop speed the next gap is milliseconds away.
    if (acr0ReadRequested) {
        auto acrDl = ((Bau091A&)knx.bau()).getSecondaryDataLinkLayer();
        if (acrDl) {
            auto& acrTp = acrDl->getTPUart();
            if (!acrTp.internalRegisterPending() &&
                acrTp.requestInternalRegister(U_INT_REG_RD_REQ_ACR0)) {
                acr0ReadRequested = false;
            }
        }
    }

    if (pendingReboot && !updateOnProbation && (millis() - rebootTime > 2000)) {
        applyStaChange();
        if (knxConfigResetPending) {
            // The KNX stack keeps its configuration in the EEPROM emulation. An
            // erased image reads back as "all invalid", so the next boot starts
            // unprogrammed. write() marks the buffer dirty; a bare memset would not.
            for (uint16_t i = 0; i < EEPROM.length(); i++)
                EEPROM.write(i, 0xFF);
            bool ok = EEPROM.commit();
            Serial.printf("KNX configuration reset (%s), rebooting...\n", ok ? "ok" : "commit failed");
        } else {
            Serial.println("Rebooting to apply new WiFi credentials...");
        }
        ESP.restart();
    }
    
#ifndef DISABLE_IMPROV
    // Improv-Serial: lib enforces a 120 s window after boot, then goes
    // hard-silent so the UART is free for application traffic.
    // Re-provisioning happens via reboot (the window opens unconditionally).
    improvSerial.handleSerial();
#endif

    // Button long-press logic for AP mode
    bool currentButtonState = serviceProgButton();
    if (currentButtonState == LOW && buttonState == HIGH) {
        buttonPressStart = millis();
    } else if (currentButtonState == LOW && buttonState == LOW) {
        if (!isApMode && (millis() - buttonPressStart > 2000)) {
            Serial.println("Button held > 2s - Starting Access Point!");
            if (apOperating) {
                // The protected access point gives way to the open setup one
                // until the next restart: the way back in when the key is lost.
                // KNXnet/IP stops before the open network goes up.
                Serial.println("Access point mode: closed until the next restart");
                apOperating = false;
            }
            // On a cable-carried gateway the radio is parked, and the mode
            // change below powers it up without the state ever saying so:
            // wifiOffForEth would stay true, /api/status would keep reporting
            // the radio as off for ethernet, and the web UI would show that
            // instead of the AP the user is standing in front of. It also
            // wedges wifiRadioPark(), which no-ops on an already-parked flag,
            // so the radio could never be parked again after the AP closes.
            // No-op when the radio was never parked.
            wifiRadioResume("button opened the access point", false);
            WiFi.disconnect();
            WiFi.mode(WIFI_AP_STA);
            String mac = WiFi.softAPmacAddress();
            mac.replace(":", "");
            String apName = "TUL AP " + mac.substring(mac.length() - 4);
            WiFi.softAP(apName.c_str());
            dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());
            Serial.print("AP IP Address: ");
            Serial.println(WiFi.softAPIP());
            isApMode = true;
            apModeIsOnboarding = false;   // asked for: stays open at the cable
            apConnectAuthorized = true;   // button = physical presence
            if (knx.progMode()) {
                knx.progMode(false);
            }
        } else if (isApMode && !apConnectAuthorized &&
                   (millis() - buttonPressStart > 2000)) {
            // Physical-presence override for a device stuck in the fallback AP
            // (e.g. moved to a new network), or in the setup AP that stands in
            // for a protected access point that did not come up: a long-press
            // authorizes /api/wifi/connect and /api/wifi/mode so it can be
            // reprovisioned via the captive portal. An RF-range attacker on the
            // open AP cannot press the button. Leaves apModeIsFallback set so
            // the auto-exit still fires if the original network happens to return.
            Serial.println("Button held > 2s in setup AP - reprovisioning authorized");
            apConnectAuthorized = true;
        }
    }
    buttonState = currentButtonState;

    if (isApMode) {
        // The fallback AP is a recovery state, not a destination. It is entered
        // in setup() when the boot window expired with no WiFi; the stored
        // network is retried once a minute (below). If it re-associates
        // and gets an IP, tear the AP down and resume normal STA operation so
        // the WiFi watchdog is armed again — otherwise the gateway would sit in
        // the open captive-portal AP until a manual power-cycle even though the
        // network is back (the exact silent-until-power-cycle failure the
        // watchdog exists to prevent). Onboarding and button-started APs are
        // deliberate (apModeIsFallback == false) and are NOT auto-exited here;
        // a cable that carries closes an unused onboarding AP (see the
        // interface check above).
        if (apModeIsFallback &&
            WiFi.status() == WL_CONNECTED && (uint32_t)WiFi.localIP() != 0) {
            Serial.print("Fallback-AP: STA re-associated, leaving AP mode. IP: ");
            Serial.println(WiFi.localIP());
            WiFi.softAPdisconnect(true);
            WiFi.mode(WIFI_STA);
            dnsServer.stop();
            isApMode = false;
            apModeIsFallback = false;
            WiFi.setAutoReconnect(true);   // off while in the fallback AP, see setup()
            digitalWrite(KNX_LED, LOW); // LED ON (Active Low)
            // Prime the watchdog to the "up" state so the next 5 s sample sees
            // steady-connected and does not log a spurious down-transition.
            wasConnected = true;
            wifiDownSince = 0;
            lastReconnectKick = 0;
            // Fall through to normal WiFi monitoring this iteration.
        } else {
            // Fallback AP: auto-reconnect is off (see setup()), so try the
            // stored network once a minute. While a client is on the AP only
            // every five minutes: the attempt takes the radio off the AP
            // channel for a moment, but a client must not keep the gateway in
            // the open AP for good once its network is back.
            const int apClients = WiFi.softAPgetStationNum();
            if (apModeIsFallback &&
                millis() - lastFallbackRetry >=
                    (apClients == 0 ? FALLBACK_STA_RETRY_MS : FALLBACK_STA_RETRY_BUSY_MS)) {
                lastFallbackRetry = millis();
                Serial.printf("Fallback-AP: trying the stored network (%d client(s) on the AP)\n",
                              apClients);
                WiFi.setSleep(WIFI_PS_NONE);   // C6 rule: before every (re)connect
                WiFi.reconnect();
            }
            dnsServer.processNextRequest();
            // Double flash pattern for AP mode: 100ms ON, 100ms OFF, 100ms ON, 700ms OFF
            uint32_t t = millis() % 1000;
            if (t < 100 || (t > 200 && t < 300)) {
                digitalWrite(KNX_LED, LOW); // ON (Active Low)
            } else {
                digitalWrite(KNX_LED, HIGH); // OFF
            }
            return; // Skip normal WiFi monitoring while in AP mode
        }
    }

    // Monitor WiFi + active reconnect watchdog. The core auto-reconnect recovers
    // a clean disassociation, but not a silent drop or a lost DHCP lease (the STA
    // can even report WL_CONNECTED while holding 0.0.0.0). We treat "associated
    // AND has an IP" as the real up-state and force re-association + DHCP once the
    // grace window passes — otherwise the gateway goes silent until a power-cycle.
    // Not on the protected access point: there is no station to watch, and a
    // reconnect would start one and take the radio off the access point's channel.
    // Nor in that operating mode while the cable carries the gateway: the
    // station is then awake for a scan (/api/wifi/scan) and joins no network.
#ifdef W5500_ETH
    const bool stationForScanOnly = apOpConfigured && knxUseEthernet();
#else
    const bool stationForScanOnly = false;
#endif
    if (!wifiOffForEth && !apOperating && !stationForScanOnly &&
        millis() - lastWifiCheck > 5000) {
        lastWifiCheck = millis();
        bool associated = (WiFi.status() == WL_CONNECTED);
        bool hasIp      = ((uint32_t)WiFi.localIP() != 0);
        bool isConnected = associated && hasIp;
        
        if (isConnected != wasConnected) {
            wasConnected = isConnected;
            if (isConnected) {
                Serial.print("WiFi up! IP Address: ");
                Serial.println(WiFi.localIP());
                digitalWrite(KNX_LED, LOW); // LED ON (Active Low)
                wifiDownSince = 0;
                lastReconnectKick = 0;
                // The STA netif went down and came back, so the multicast
                // membership that lived on it is gone. Re-arm it here, where the
                // interface is up and has an address — the block above only runs
                // while WiFi carries the gateway, so this never fights the
                // ethernet route change.
                knxRejoinRouting("wifi reconnect");
            } else {
                Serial.printf("WARNING: WiFi link down (assoc=%d ip=%d) - watchdog active\n",
                              associated, hasIp);
                digitalWrite(KNX_LED, HIGH); // LED OFF
                wifiDownSince = millis();
            }
        }

        // Active recovery: once down past the grace window, force a re-assoc +
        // fresh DHCP every WIFI_WATCHDOG_RETRY_MS until the link is really back.
        if (!isConnected) {
            if (wifiDownSince == 0) wifiDownSince = millis();
            uint32_t downFor = millis() - wifiDownSince;
            if (downFor >= WIFI_WATCHDOG_GRACE_MS &&
                (lastReconnectKick == 0 ||
                 millis() - lastReconnectKick >= WIFI_WATCHDOG_RETRY_MS)) {
                lastReconnectKick = millis();
                Serial.printf("WiFi down %lus - forcing reconnect (disconnect + begin)\n",
                              (unsigned long)(downFor / 1000));
                WiFi.setSleep(WIFI_PS_NONE);   // keep PS off across re-assoc (C6 rule)
                // reconnect() = esp_wifi_disconnect()+connect() WITHOUT set_config,
                // so it won't collide with an in-flight core auto-reconnect (avoids
                // "sta is connecting, cannot set config"); reuses stored creds and
                // restarts DHCP on re-association.
                WiFi.reconnect();
            }
        }
        
        // Feed hardware-independent WDT manually if needed by checking system sanity here.
        // The Arduino core handles the FreeRTOS IDLE/Loop task WDT automatically.
    }
}
