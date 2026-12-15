# Connecting FHEM to ip4knx — without knxd

ip4knx is itself a full KNXnet/IP gateway (Routing **and** Tunneling). FHEM speaks
KNXnet/IP natively through its `KNXIO` I/O module, so it can talk to ip4knx
**directly — no `knxd` in between.**

The FHEM wiki puts it plainly: *"If a KNX-Gateway supports multicast, you don't
need a knxd installation."* The same holds for tunneling.

## Why drop knxd?

* One less service and one less failure layer between FHEM and the bus.
* `KNXIO` has its own connection-state heartbeat + auto-reconnect (tunneling) and
  needs no extra daemon.
* Fewer moving parts to configure, restart, and keep in sync.

## Prerequisites

* The stick must be running the **ip4knx firmware** — that is what turns it into
  a KNXnet/IP gateway. A plain serial-bridge firmware will not work here: it
  speaks no KNXnet/IP, which is exactly why such setups need `knxd`. Flash ip4knx
  straight from the browser with the web flasher at
  **<https://install.busware.de/ip4knx/>** (Chrome / Edge / Opera); it also walks
  you through Wi-Fi provisioning (Improv) in the same flow, and can update an
  existing device later. Other install options (esptool, PlatformIO) are in the
  [README](README.md).
* Once the stick is on Wi-Fi, note its IP address — from the built-in dashboard,
  mDNS (`http://tul.local`), or your router's lease list.
* A current FHEM. The required modules — `KNXIO` (I/O, file `00_KNXIO.pm`) and
  `KNX` (device, `10_KNX.pm`) — ship with FHEM out of the box.

  > The legacy `EIB` / `TUL` / `KNXTUL` modules are **not** needed (and `EIB` no
  > longer exists in current FHEM). Use `KNX` + `KNXIO`.

## Step 1 — Define the I/O (KNXIO)

Recommended: **Mode H (Host / Tunneling)** — unicast UDP, the same protocol ETS
uses.

```
define KNXGW KNXIO H <IP-OF-IP4KNX>:3671 <FREE-IA>
```

* `<IP-OF-IP4KNX>` — the address shown on the dashboard; `3671` is the standard
  KNXnet/IP port.
* `<FREE-IA>` — an individual address for FHEM, e.g. `1.1.200`. With tunneling
  it does not appear on the bus: ip4knx assigns each tunnel its own individual
  address and **rewrites** the source address of every telegram FHEM sends
  through the tunnel to it — also when FHEM fills in its own, a deliberate
  deviation from the KNXnet/IP Tunnelling specification, which would pass that
  unchanged. It only has to be a syntactically valid address. The address that
  has to be free on the bus is the tunnel address — see
  [Tunnel addresses](#tunnel-addresses).

Check it came up:

```
list KNXGW
```

`STATE` should read `connected`. On the ip4knx dashboard the active tunnel/client
count goes to 1.

**Alternative — Mode M (Multicast / Routing):**

```
define KNXGW KNXIO M 224.0.23.12:3671 <FREE-IA>
```

`224.0.23.12:3671` is the standard KNX routing multicast group. Caveats:

* ip4knx starts KNXnet/IP routing only once the stick has an individual address
  other than `15.15.0`, assigned with ETS (see
  [Individual Address](README.md#individual-address)). Until then the dashboard shows
  *IP Routing: Off until a physical address is set (tunnelling works)*, and a
  Mode M connection sees no telegrams.
* Without an ETS application the stick has no filter table, so routing forwards
  main groups 14–31 only; telegrams to main groups 0–13 are not routed. Mode H
  carries all group addresses.
* Routing does **not** rewrite the source address, so `<FREE-IA>` must be a
  genuinely free, unique address in your ETS project — otherwise you create a
  bus address conflict.
* Multicast delivery to a Wi-Fi client can be less reliable than a unicast
  tunnel.

**Mode H is the recommended default.** If FHEM sends several commands right after
one another, read
[Known issue: commands in quick succession](#known-issue-commands-in-quick-succession-mode-h).

> Timing note (from the FHEM KNXIO wiki, applies to Mode H): the tunneling
> protocol is timing-sensitive — FHEM delays larger than ~1 second can drop the
> connection. Recovery is automatic (KNXIO reconnects), though a few messages may
> be lost across the reconnect.

## Step 2 — Define a KNX device

Point a device at a group address and its datapoint type. For a simple switch
(1-bit, DPT 1):

```
define myLight KNX <MAIN>/<MIDDLE>/<SUB>:dpt1
```

Example:

```
define myLight KNX 1/2/3:dpt1
```

Now control it:

```
set myLight on
set myLight off
set myLight toggle
```

If you run more than one `KNXIO` I/O, pin the device explicitly:
`attr myLight IODev KNXGW`.

## Verifying it works

* **Send:** `set myLight on` — the ip4knx dashboard's TX counter increments (each
  group write is one L_Data frame on the bus).
* **Receive:** operate the load from a physical KNX switch/actuator — the RX
  counter increments and the FHEM device state follows automatically.

That round-trip — command out, external change reflected back — confirms the
direct, knxd-free path works in both directions.

## Tunnel addresses

In Mode H, telegrams from FHEM appear on the bus with the tunnel's individual
address. Unless tunnel addresses were written through KNXnet/IP device
management, the stick takes them from the top of its own line:
`<area>.<line>.241` to `<area>.<line>.250` — **`15.15.241` to `15.15.250`** while
the stick still has the default address `15.15.0`. If the stick's own address
lies in that range, it is skipped and the range ends at `.251`. Firmware up to
v1.4.29 used `.1` to `.10`; a stick updated from it moves to the new range with
the next connection.

Tunnel addresses must be unique on the bus:

* **Two unprogrammed ip4knx sticks on the same KNX line hand out the same
  addresses.** ip4knx does not forward a telegram to a tunnel whose address
  equals the telegram's source, so a client on one stick does not receive what
  a client with the same address on the other stick sends (measured). Give each
  stick its own individual address with ETS.
* **After an individual address is assigned, the tunnel addresses move to that
  line** — `1.1.241` to `1.1.250` for a stick at `1.1.0`, `1.1.241` to `1.1.249`
  and `1.1.251` for a stick at `1.1.250`. No device on that line may use these
  addresses. The move takes effect with the next connection; a
  tunnel that is already open keeps its address until it reconnects.
* Every KNXnet/IP connection — tunneling or device management — takes one of the
  10 slots; an 11th connection is refused.

## Mode reference

| KNXIO mode | Connects to | knxd needed? |
|---|---|---|
| **H** (Host) | KNXnet/IP **Tunneling** (unicast) → **ip4knx directly** | No |
| **M** (Multicast) | KNXnet/IP **Routing** (multicast) → **ip4knx directly** | No |
| T (TCP) | knxd via TCP (`:6720`) | Yes |
| S (Socket) | knxd via UNIX socket | Yes |

Only **H** and **M** talk to a gateway directly; **T** and **S** are knxd
back-ends.

## Known issue: commands in quick succession (Mode H)

When FHEM sends several telegrams right after one another, single ones may never
reach the bus. FHEM logs no error.

The cause is in `KNXIO` (`00_KNXIO.pm` Rev. 30897): it sends the next telegram
after 70 ms even if the acknowledgement of the previous one has not arrived yet,
and then both carry the same sequence number. KNXnet/IP requires a gateway to
acknowledge the second one and discard it, so ip4knx cannot make up for this.
Measured over Wi-Fi with one telegram every 80 ms, 29 of 1000 were lost.

* **What to do:** leave a pause between commands that follow each other directly,
  for example `set myLight1 on; sleep 0.5; set myLight2 on`. Inside a `define`
  (`notify`, `at`, …), write `;;` instead of `;`. For a `structure` or a
  `LightScene`, use its attribute: `attr <name> async_delay 0.5`. Measured with
  pairs of commands over Wi-Fi, 7 of 500 telegrams were lost without the pause
  and none of 500 with it. A loss stays possible if an acknowledgement takes
  longer than the pause.
* **Does it happen to you?** Open `http://<IP-OF-IP4KNX>/api/status` and look for
  `rx_repeats` under `knxip`, `tunnel`. It counts the telegrams discarded because
  of a repeated sequence number (firmware 1.4.203, release v1.4.38, and later). A
  regular repetition after a lost acknowledgement counts as well.
* **Fix:** a patch for `KNXIO` is under discussion in the
  [FHEM forum](https://forum.fhem.de/index.php?topic=127792.msg1373196#msg1373196)
  (in German).

## Troubleshooting

* **`KNXIO` STATE not `connected`:** verify the ip4knx IP and that UDP port 3671
  is reachable from the FHEM host (same subnet / no firewall in between).
* **Address conflict on the bus:** in Mode M, pick a `<FREE-IA>` that no real
  device uses. In Mode H, the address on the bus is the tunnel address — see
  [Tunnel addresses](#tunnel-addresses).
* **Mode M sees no telegrams:** the stick still has `15.15.0`, so routing is
  off. Use Mode H, or assign an individual address with ETS.
* **Single commands have no effect when FHEM sends several at once (Mode H):** see
  [Known issue](#known-issue-commands-in-quick-succession-mode-h).
* **Connection drops after some time:** isolate the side at fault first —
  power-cycle **only** the ip4knx stick and leave FHEM running. If it recovers on
  its own, the fault is on the gateway/Wi-Fi side (check Wi-Fi signal and your
  router's DHCP lease time); if only a FHEM restart helps, the fault is on the
  host side.
* **No answer while connected to `TUL AP …`:** the stick's open setup access
  point carries no KNXnet/IP. Use the stick's address in your Wi-Fi network or
  on the cable, or switch the stick to its own protected access point (README,
  Access Point Mode), which carries KNXnet/IP tunnelling.

## Reference

* FHEM wiki: [KNXIO](https://wiki.fhem.de/wiki/KNXIO)
