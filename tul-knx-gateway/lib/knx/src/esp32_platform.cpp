#include "esp32_platform.h"

#ifdef ARDUINO_ARCH_ESP32
#include <Arduino.h>
#include <EEPROM.h>

#include "knx/bits.h"
#include "lwip/igmp.h"
#include "lwip/ip.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"

// Received KNXnet/IP datagrams wait here until IpDataLinkLayer::loop() reads
// them. A socket queues them in its lwIP receive mailbox instead, and that
// holds six (CONFIG_LWIP_UDP_RECVMBOX_SIZE, fixed in the precompiled core):
// ten disconnect requests sent back to back were all in before loop() ran
// once, four were dropped, and their tunnels stayed open until the 120 s
// heartbeat timeout. Each datagram is copied out here as lwIP delivers it, so
// the pbuf — on WiFi a driver receive buffer — is released at once.
#define UDP_RX_BUFFER_SIZE 4096
// The largest datagram IpDataLinkLayer::loop() reads.
#define UDP_RX_MAX_DATAGRAM 512

struct UdpRxHeader
{
    uint32_t addr;   // sender, network byte order
    uint16_t port;
    uint16_t len;
};

struct UdpSend
{
    struct udp_pcb* pcb;
    struct pbuf* p;
    ip_addr_t dst;
    uint16_t port;
    err_t err;
    bool toSoftAp;   // not sent: the route led out over the SoftAP
    bool unicast;    // an answer to an endpoint a request named (HPAI)
    bool search;     // a SEARCH_RESPONSE(_EXTENDED), see udpSendInCore()
    bool toNoHost;   // not sent: that endpoint names no single host
};

// #ifndef KNX_SERIAL
//     #define KNX_SERIAL Serial1
//     #pragma warn "KNX_SERIAL not defined, using Serial1"
// #endif
 
#if defined(KNX_IP_LAN)
    #include "ETH.h"
    #define KNX_NETIF ETH
#elif defined(W5500_ETH)
    // Optional W5500 add-on (TUL32 FPC header): which interface carries KNX is
    // a property of the board in front of us, not of the build, so the choice
    // has to be made per call. The application owns the answer and defines
    // knxUseEthernet(); this weak default keeps the stack linkable without it.
    #include <WiFi.h>
    #include "ETH.h"
    bool __attribute__((weak)) knxUseEthernet() { return false; }
#else // KNX_IP_WIFI
    #include <WiFi.h>
    #define KNX_NETIF WiFi
#endif

#if !defined(KNX_IP_LAN)
    // Whether KNXnet/IP runs over the SoftAP. The application answers true only
    // while the SoftAP is the stick's protected access point (operating mode
    // "access point", WPA2 with the user's key), never for the open setup
    // network. Called from the lwIP thread as well, so it has to be a plain
    // flag read. The weak default keeps every SoftAP off limits.
    bool __attribute__((weak)) knxUseSoftAp() { return false; }
#else
    static bool knxUseSoftAp() { return false; }
#endif

#ifdef W5500_ETH
    #define KNX_IF_LOCALIP()   (knxUseSoftAp() ? WiFi.softAPIP() : knxUseEthernet() ? ETH.localIP()   : WiFi.localIP())
    #define KNX_IF_NETMASK()   (knxUseSoftAp() ? WiFi.softAPSubnetMask() : knxUseEthernet() ? ETH.subnetMask() : WiFi.subnetMask())
    #define KNX_IF_GATEWAY()   (knxUseSoftAp() ? IPAddress((uint32_t)0) : knxUseEthernet() ? ETH.gatewayIP()  : WiFi.gatewayIP())
    #define KNX_IF_MAC(a)      (knxUseSoftAp() ? (void)WiFi.softAPmacAddress(a) : knxUseEthernet() ? (void)ETH.macAddress(a) : (void)WiFi.macAddress(a))
#elif !defined(KNX_IP_LAN)
    // The access point is the network itself: its own address, no gateway.
    #define KNX_IF_LOCALIP()   (knxUseSoftAp() ? WiFi.softAPIP() : WiFi.localIP())
    #define KNX_IF_NETMASK()   (knxUseSoftAp() ? WiFi.softAPSubnetMask() : WiFi.subnetMask())
    #define KNX_IF_GATEWAY()   (knxUseSoftAp() ? IPAddress((uint32_t)0) : WiFi.gatewayIP())
    #define KNX_IF_MAC(a)      (knxUseSoftAp() ? (void)WiFi.softAPmacAddress(a) : (void)WiFi.macAddress(a))
#else
    #define KNX_IF_LOCALIP()   KNX_NETIF.localIP()
    #define KNX_IF_NETMASK()   KNX_NETIF.subnetMask()
    #define KNX_IF_GATEWAY()   KNX_NETIF.gatewayIP()
    #define KNX_IF_MAC(a)      KNX_NETIF.macAddress(a)
#endif

// The esp_netif that carries KNXnet/IP: its routing group is refreshed there,
// and an endpoint can only be opened once it exists.
static const char* knxIfKey()
{
#if defined(KNX_IP_LAN)
    return "ETH_DEF";
#elif defined(W5500_ETH)
    if (knxUseSoftAp())
        return "WIFI_AP_DEF";
    return knxUseEthernet() ? "ETH_DEF" : "WIFI_STA_DEF";
#else
    return knxUseSoftAp() ? "WIFI_AP_DEF" : "WIFI_STA_DEF";
#endif
}

Esp32Platform::Esp32Platform()
{
}

Esp32Platform::Esp32Platform(TPUart::Interface::Abstract* interface) : ArduinoPlatform(interface)
{
}

uint32_t Esp32Platform::currentIpAddress()
{
    return KNX_IF_LOCALIP();
}

uint32_t Esp32Platform::currentSubnetMask()
{
    return KNX_IF_NETMASK();
}

uint32_t Esp32Platform::currentDefaultGateway()
{
    return KNX_IF_GATEWAY();
}

void Esp32Platform::macAddress(uint8_t * addr)
{
    KNX_IF_MAC(addr);
}

uint32_t Esp32Platform::uniqueSerialNumber()
{
    uint64_t chipid = ESP.getEfuseMac();
    uint32_t upperId = (chipid >> 32) & 0xFFFFFFFF;
    uint32_t lowerId = (chipid & 0xFFFFFFFF);
    return (upperId ^ lowerId);
}

void Esp32Platform::restart()
{
    println("restart");
    ESP.restart();
}

bool Esp32Platform::setupMultiCast(uint32_t addr, uint16_t port)
{
    esp_netif_t* check = esp_netif_get_handle_from_ifkey(knxIfKey());
    if (check == nullptr)
    {
        // No endless blink loop here: without an interface there is simply no
        // endpoint yet. Saying so lets the caller retry when one appears, instead
        // of requiring a power cycle.
        println("No network interface initialized");
        return false;
    }
    IPAddress mcastaddr(htonl(addr));
    
    // Kept apart from _remoteIP/_remotePort: readBytesMultiCast() overwrites those
    // with the sender of every datagram, so a routing indication sent to them went
    // by unicast to whoever had sent last -- a search client, a tunnel client, another
    // router -- instead of to the group.
    _multicastIP = mcastaddr;
    _multicastPort = port;

    println("Initializing KNX multicast.");
    print("  Bind ");
    print(mcastaddr.toString().c_str());
    print(":");
    println(port);

    if (_udpRx == nullptr)
        _udpRx = xRingbufferCreate(UDP_RX_BUFFER_SIZE, RINGBUF_TYPE_NOSPLIT);
    if (_udpRx == nullptr)
    {
        println("KNX multicast: no memory for the receive buffer");
        return false;
    }

    closeMultiCast();   // same port: an endpoint still open would refuse the bind
    ip4_addr_set_u32(&_udpGroup, htonl(addr));
    esp_err_t result = esp_netif_tcpip_exec(udpOpen, this);
    if (result != ESP_OK)
        println("KNX multicast join failed");

    return result == ESP_OK;
}

// udpOpen(), udpClose() and udpSendInCore() go through esp_netif_tcpip_exec(),
// which with core locking runs them in the calling task while it holds the
// lwIP core lock. lwIP calls udpReceive() in the tcpip thread with that lock
// held. Keep all four short: while they run, lwIP processes nothing else.

esp_err_t Esp32Platform::udpOpen(void* ctx)
{
    Esp32Platform* self = (Esp32Platform*)ctx;
    struct udp_pcb* pcb = udp_new_ip_type(IPADDR_TYPE_V4);
    if (pcb == nullptr)
        return ESP_ERR_NO_MEM;

    ip_set_option(pcb, SOF_REUSEADDR);
    udp_set_multicast_ttl(pcb, self->_multicastTtl);
    if (udp_bind(pcb, IP4_ADDR_ANY, self->_multicastPort) != ERR_OK)
    {
        udp_remove(pcb);
        return ESP_FAIL;
    }
    // Any interface, as before: the socket's IP_ADD_MEMBERSHIP with
    // imr_interface = INADDR_ANY came down to this same call.
    if (igmp_joingroup(IP4_ADDR_ANY4, &self->_udpGroup) != ERR_OK)
    {
        // A join can fail part way through the interfaces; undo the rest.
        igmp_leavegroup(IP4_ADDR_ANY4, &self->_udpGroup);
        udp_remove(pcb);
        return ESP_FAIL;
    }
    udp_recv(pcb, udpReceive, self);
    self->_udpPcb = pcb;
    return ESP_OK;
}

esp_err_t Esp32Platform::udpClose(void* ctx)
{
    Esp32Platform* self = (Esp32Platform*)ctx;
    if (self->_udpPcb == nullptr)
        return ESP_OK;

    igmp_leavegroup(IP4_ADDR_ANY4, &self->_udpGroup);
    udp_remove(self->_udpPcb);
    self->_udpPcb = nullptr;
    return ESP_OK;
}

// True for the SoftAP's lwIP interface. Both look-ups just read fields and
// take no lock, so this is fine in the tcpip thread.
static bool isSoftAp(struct netif* n)
{
    if (n == nullptr)
        return false;
    esp_netif_t* nif = esp_netif_get_handle_from_netif_impl(n);
    if (nif == nullptr)
        return false;
    const char* key = esp_netif_get_ifkey(nif);
    return key != nullptr && strcmp(key, "WIFI_AP_DEF") == 0;
}

// KNXnet/IP service families (octet 2 of the header) the protected access point
// carries: core (search, description, connection management), device
// management and tunnelling.
#define KNXIP_FAMILY_CORE        0x02
#define KNXIP_FAMILY_DEVICE_MGMT 0x03
#define KNXIP_FAMILY_TUNNELLING  0x04

// What the SoftAP may deliver. On the open setup network ("TUL AP ...") anyone
// in radio range can join, and a client there got a KNXnet/IP tunnel -- and
// with it the bus -- so nothing at all. On the protected access point of the
// operating mode "access point" (knxUseSoftAp()), joining takes the user's key:
// search, description, tunnelling and device management, and nothing else.
// Routing in particular stays off the access point in both directions
// (udpSendInCore(), Esp32Platform::ipRoutingAvailable()).
static bool softApAccepts(struct pbuf* p)
{
    if (!knxUseSoftAp())
        return false;
    if (p->tot_len < 6)   // shorter than a KNXnet/IP header
        return false;
    const uint8_t family = pbuf_get_at(p, 2);
    return family == KNXIP_FAMILY_CORE || family == KNXIP_FAMILY_DEVICE_MGMT ||
           family == KNXIP_FAMILY_TUNNELLING;
}

bool Esp32Platform::ipRoutingAvailable()
{
    return !knxUseSoftAp();
}

void Esp32Platform::udpReceive(void* arg, struct udp_pcb* pcb, struct pbuf* p, const ip_addr_t* addr, uint16_t port)
{
    (void)pcb;
    Esp32Platform* self = (Esp32Platform*)arg;
    // KNXnet/IP over the SoftAP only as far as softApAccepts() allows; the rest
    // is dropped unanswered (ip_current_input_netif() is valid here, inside the
    // receive callback). The station and the cable are not filtered.
    if (isSoftAp(ip_current_input_netif()) && !softApAccepts(p))
    {
        self->_udpRxFromSoftAp = self->_udpRxFromSoftAp + 1;
        pbuf_free(p);
        return;
    }
    // An empty datagram has nothing to read; the socket returned nothing for
    // those either, so it is neither queued nor counted.
    if (p->tot_len > 0)
    {
        void* item = nullptr;
        if (p->tot_len <= UDP_RX_MAX_DATAGRAM &&
            xRingbufferSendAcquire(self->_udpRx, &item, sizeof(UdpRxHeader) + p->tot_len, 0) == pdTRUE)
        {
            UdpRxHeader* hdr = (UdpRxHeader*)item;
            hdr->addr = ip4_addr_get_u32(ip_2_ip4(addr));
            hdr->port = port;
            hdr->len = p->tot_len;
            pbuf_copy_partial(p, (uint8_t*)item + sizeof(UdpRxHeader), p->tot_len, 0);
            xRingbufferSendComplete(self->_udpRx, item);
            self->_udpRxQueued = self->_udpRxQueued + 1;
            const uint32_t backlog = self->_udpRxQueued - self->_udpRxTaken;
            if (backlog > self->_udpRxBacklogPeak)
                self->_udpRxBacklogPeak = backlog;
        }
        else
            self->_udpRxDropped = self->_udpRxDropped + 1;   // reported from readBytesMultiCast(), not from here
    }
    pbuf_free(p);
}

// True if d names no single host: a multicast group, 0.0.0.0, the limited
// broadcast or the broadcast address of a network this device is on. A
// KNXnet/IP request names the endpoint its answer goes to (HPAI), and with
// 255.255.255.255 there lwIP sent the answer to every host on the network.
// Walks the interface list, so it runs in the tcpip thread like the callers.
static bool isNoHost(const ip4_addr_t* d)
{
    if (ip4_addr_ismulticast(d) || ip4_addr_isany(d) || ip4_addr_get_u32(d) == IPADDR_BROADCAST)
        return true;
    struct netif* n;
    NETIF_FOREACH(n)
    {
        if (netif_is_up(n) && ip4_addr_isbroadcast(d, n))
            return true;
    }
    return false;
}

struct HostCheck
{
    ip4_addr_t addr;
    bool noHost;
};

static esp_err_t hostCheckInCore(void* ctx)
{
    HostCheck* c = (HostCheck*)ctx;
    c->noHost = isNoHost(&c->addr);
    return ESP_OK;
}

bool Esp32Platform::isHostAddress(uint32_t addr)
{
    HostCheck c = {};
    ip4_addr_set_u32(&c.addr, htonl(addr));
    esp_netif_tcpip_exec(hostCheckInCore, &c);
    return !c.noHost;
}

// The KNXnet/IP System Setup Multicast Address (03_08_02 8.5.2.1).
#define KNXIP_SYSTEM_SETUP_MULTICAST PP_HTONL(LWIP_MAKEU32(224, 0, 23, 12))

static esp_err_t udpSendInCore(void* ctx)
{
    UdpSend* s = (UdpSend*)ctx;
    // One answer may go to a group: a client looking for servers on other
    // subnetworks typically names the System Setup Multicast Address as the
    // endpoint of its search (03_08_02 4.2). The SoftAP rule below still keeps
    // that multicast off the access point.
    if (s->unicast && isNoHost(ip_2_ip4(&s->dst)) &&
        !(s->search && ip4_addr_get_u32(ip_2_ip4(&s->dst)) == KNXIP_SYSTEM_SETUP_MULTICAST))
    {
        s->toNoHost = true;
        return ESP_OK;
    }
    // With neither station nor cable up, the SoftAP is the default interface,
    // and a routing indication to the multicast group would leave through it:
    // bus traffic on the open setup network. Nothing goes out over the open
    // setup network, and over the protected access point only unicast --
    // search and description responses, tunnelling -- no routing multicast.
    // This is the route udp_sendto() takes itself, as no multicast interface is
    // set on this PCB.
    if (isSoftAp(ip_route(&s->pcb->local_ip, &s->dst)) &&
        (!knxUseSoftAp() || ip4_addr_ismulticast(ip_2_ip4(&s->dst))))
    {
        s->toSoftAp = true;
        return ESP_OK;
    }
    s->err = udp_sendto(s->pcb, s->p, &s->dst, s->port);
    return ESP_OK;
}

bool Esp32Platform::udpSend(const IPAddress& ip, uint16_t port, const uint8_t* buffer, uint16_t len, bool unicast)
{
    if (_udpPcb == nullptr)
        return false;

    struct pbuf* p = pbuf_alloc(PBUF_TRANSPORT, len, PBUF_RAM);
    if (p == nullptr)
        return false;
    memcpy(p->payload, buffer, len);

    UdpSend s = {};
    s.pcb = _udpPcb;
    s.p = p;
    IP_ADDR4(&s.dst, ip[0], ip[1], ip[2], ip[3]);
    s.port = port;
    s.err = ERR_OK;
    s.unicast = unicast;
    // Service type in octets 2 and 3: SEARCH_RESPONSE or SEARCH_RESPONSE_EXTENDED.
    s.search = unicast && len >= 4 && buffer[2] == 0x02 && (buffer[3] == 0x02 || buffer[3] == 0x0C);
    esp_netif_tcpip_exec(udpSendInCore, &s);
    pbuf_free(p);
    if (s.toNoHost)
    {
        _udpTxToNoHost++;
        return true;   // held back on purpose, not a failure
    }
    if (s.toSoftAp)
    {
        _udpTxToSoftAp++;
        return true;   // held back on purpose, not a failure
    }
    return s.err == ERR_OK;
}

// Re-send the IGMP membership reports for this interface. Deliberately not a
// leave-and-join: the leave prunes the group at the switch for the moment it takes
// to come back, and routing telegrams in that window are lost. lwIP's
// igmp_joingroup on a group already joined only raises its use count and sends
// nothing, so the report has to be asked for directly. It runs in the TCP/IP task,
// which is where the lwIP core lock lives.
static esp_err_t knxRefreshIgmpReports(void* ctx)
{
    igmp_report_groups((struct netif*)ctx);
    return ESP_OK;
}

void Esp32Platform::refreshMultiCast()
{
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey(knxIfKey());
    if (netif == nullptr)
        return;

    struct netif* stack_netif = (struct netif*)esp_netif_get_netif_impl(netif);
    if (stack_netif == nullptr)
        return;

    esp_netif_tcpip_exec(knxRefreshIgmpReports, stack_netif);
}

void Esp32Platform::closeMultiCast()
{
    esp_netif_tcpip_exec(udpClose, this);

    // A closed socket discarded what it had queued; so does this endpoint.
    if (_udpRx != nullptr)
    {
        size_t size = 0;
        void* item;
        while ((item = xRingbufferReceive(_udpRx, &size, 0)) != nullptr)
        {
            vRingbufferReturnItem(_udpRx, item);
            _udpRxTaken = _udpRxTaken + 1;
        }
    }
}

bool Esp32Platform::sendBytesMultiCast(uint8_t * buffer, uint16_t len)
{
    //printHex("<- ",buffer, len);
    // The real result: a refused send was reported as sent.
    if (udpSend(_multicastIP, _multicastPort, buffer, len, false))
        return true;
    _udpTxFailed++;
    return false;
}

int Esp32Platform::readBytesMultiCast(uint8_t * buffer, uint16_t maxLen, uint32_t& src_addr, uint16_t& src_port)
{
    // Reported here and at most once a second: udpReceive() runs in the tcpip
    // thread with the core lock held, and printing there under a flood would
    // hold up all networking.
    const uint32_t dropped = _udpRxDropped;
    if (dropped != _udpRxDroppedReported && millis() - _udpRxReportedAt >= 1000)
    {
        print("KNX/IP receive: ");
        print(dropped - _udpRxDroppedReported);
        println(" datagram(s) dropped (buffer full or too long)");
        _udpRxDroppedReported = dropped;
        _udpRxReportedAt = millis();
    }

    if (_udpRx == nullptr)
        return 0;

    size_t size = 0;
    uint8_t* item = (uint8_t*)xRingbufferReceive(_udpRx, &size, 0);
    if (item == nullptr)
        return 0;

    UdpRxHeader hdr;
    memcpy(&hdr, item, sizeof(hdr));
    int len = 0;
    if (hdr.len > maxLen)
        println("Unexpected UDP data packet length - drop packet");
    else
    {
        memcpy(buffer, item + sizeof(hdr), hdr.len);
        len = hdr.len;
        _remoteIP = IPAddress(hdr.addr);
        _remotePort = hdr.port;
        src_addr = ntohl(hdr.addr);
        src_port = hdr.port;
    }
    vRingbufferReturnItem(_udpRx, item);
    _udpRxTaken = _udpRxTaken + 1;

    // print("Remote IP: ");
    // print(_remoteIP.toString().c_str());
    // printHex("-> ", buffer, len);

    return len;
}

bool Esp32Platform::sendBytesUniCast(uint32_t addr, uint16_t port, uint8_t* buffer, uint16_t len)
{
    IPAddress ucastaddr(htonl(addr));

    if(!addr)
        ucastaddr = _remoteIP;
    
    if(!port)
        port = _remotePort;

    if (udpSend(ucastaddr, port, buffer, len, true))
        return true;
    _udpTxFailed++;
    return false;
}

uint8_t * Esp32Platform::getEepromBuffer(uint32_t size)
{
    uint8_t * eepromptr = EEPROM.getDataPtr();
    if(eepromptr == nullptr) {
        EEPROM.begin(size);
        eepromptr = EEPROM.getDataPtr();
    }
    return eepromptr;
}

void Esp32Platform::commitToEeprom()
{
    EEPROM.getDataPtr(); // trigger dirty flag in EEPROM lib to make sure data will be written to flash
    EEPROM.commit();
}

#endif
