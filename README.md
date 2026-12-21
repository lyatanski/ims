# IMS
IP Multimedia Subsystem

```mermaid
---
title: Architecture
---
architecture-beta

    service test(server)[test]
    service smf(server)[SMF]
    service upf(server)[UPF]
    service hss(server)[HSS]
    service pcrf(server)[PCRF]
    service pcscf(server)[PCSCF]
    service icscf(server)[ICSCF]
    service scscf(server)[SCSCF]
    service ibcf(server)[IBCF]
    service trgw(server)[TrGW]
    service agw(server)[AGW]
    service ocs(server)[OCS]
    junction Mw

    test:T -- L:smf
    test:R -- L:upf
    smf:B -- T:upf
    smf:R -- L:pcrf
    pcrf:B -- T:pcscf
    upf:R -- L:pcscf
    upf:B -- T:agw
    agw:R -- L:trgw
    pcscf:B -- R:agw
    icscf:R -- L:hss
    scscf:T -- B:hss
    scscf:R -- L:ocs
    pcscf:R -- L:Mw
    icscf:B -- T:Mw
    scscf:L -- R:Mw
    scscf:B -- T:ibcf
    ibcf:L -- R:trgw
```

Why the setup?
- provide entirely software based playground for testing
- delve a bit deeper into the open source components configuration and documenting the process
- make simple and clean solution utilizing compose features like interpolation
- create helm charts for Kubernetes installation


## How to use
As the setup loads and uses kernel module, best to test in VM

    docker compose --profile test up -d

For always up to date commands, check out [CI](.github/workflows/container.yml) configuration

To swap the HSS (and the mongo / subscriber-seed / DRA machinery behind it) for the
[pro2call](../pro2call) Cx emulator and the PCRF for its Gx/Rx emulator — no
provisioning, any IMSI, so load lands on the CSCF chain instead — point `$CORE` at
[stub.yml](stub.yml). `PCRF_GX_PUSH=0` also keeps the per-call bearer work off the SMF.
The UPF there is pro2call's `upf_stub.lua` (PFCP in Lua over its eBPF datapath)
instead of open5gs: GTP-U never leaves the kernel's TC hooks, and it has no metrics
endpoint, so Grafana's UPF panels stay empty.

    CORE=stub.yml docker compose up -d --remove-orphans

The setup is dual-stack: the CSCFs listen on both families, and the UE pool
has an IPv6 half (`UENETv6`) next to the IPv4 one. The test UE asks for an IPv4
PDN unless told otherwise; `ipv6` and `ipv4v6` register, subscribe and call
over the P-CSCF's IPv6 Gm address (`IPSECv6`), IPsec and media included

    PDN_TYPE=ipv6 docker compose --profile test up -d

To observe the packets

    wireshark -i any --display-filter 'gtpv2 or sip or diameter.cmd.code != 280'

To capture instead, with the container and process behind every packet recorded
in the file, and to browse the result without leaving the browser

    docker compose --profile debug up -d pcap webshark
    docker compose stop pcap

webshark carries a Lua plugin that relates SIP to Diameter by subscriber, so one
display filter covers a registration and the Cx exchange behind it

    ims.id == "001010000000001"

and, because the plugin learns each subscriber's IMPI/IMPU binding out of the
registration, the same frames come back under any of that subscriber's names —
`ims.impi == "001010000000001"` and `ims.impu == "359000000001"` alike

and its `Flow` button draws that filtered set as Wireshark's flow graph — the
whole registration as one sequence diagram, UE to HSS. Rows are coloured by the
reference point they are on, Gm and Mw through Cx, Rx, Gx and Ro, with a failure
in red over the top of it. Gm is included even though
IPsec protects it: the ESP keys of every registration are in the capture, so
webshark takes them out of it and reads the protected traffic as the SIP it is.

See [Tracing](doc/trace.md) for what each of those gives you.


## Specifications
- SIP [RFC 3261](https://www.rfc-editor.org/rfc/rfc3261.html)
- SDP [RFC 8866](https://www.rfc-editor.org/rfc/rfc8866.html)
- RTP [RFC 1889](https://www.rfc-editor.org/rfc/rfc1889.html)
- IMS
  - Stage 2 [TS 23.228](https://www.etsi.org/deliver/etsi_ts/123200_123299/123228/18.07.00_60/ts_123228v180700p.pdf)
  - Stage 3 [TS 24.229](https://www.etsi.org/deliver/etsi_ts/124200_124299/124229/18.06.00_60/ts_124229v180600p.pdf)
  - Restoration [TS 23.380](https://www.etsi.org/deliver/etsi_ts/123300_123399/123380/18.02.00_60/ts_123380v180200p.pdf)
  - KPI [TS 32.454](https://www.etsi.org/deliver/etsi_ts/132400_132499/132454/18.00.00_60/ts_132454v180000p.pdf)
- Diameter Cx / SBA N70 [TS 29.562](https://www.etsi.org/deliver/etsi_ts/129500_129599/129562/18.06.00_60/ts_129562v180600p.pdf)
  - [TS 29.228](https://www.etsi.org/deliver/etsi_ts/129200_129299/129228/18.00.00_60/ts_129228v180000p.pdf)
  - [TS 29.229](https://www.etsi.org/deliver/etsi_ts/129200_129299/129229/18.01.00_60/ts_129229v180100p.pdf)
- Diameter Rx [TS 29.214](https://www.etsi.org/deliver/etsi_ts/129200_129299/129214/18.03.00_60/ts_129214v180300p.pdf) / SBA N5 [TS 29.514](https://www.etsi.org/deliver/etsi_ts/129500_129599/129514/18.08.00_60/ts_129514v180800p.pdf)
- Diameter Ro/Rf
  - [RFC 8506](https://www.rfc-editor.org/rfc/rfc8506.html)
  - [TS 32.299](https://www.etsi.org/deliver/etsi_ts/132200_132299/132299/18.00.00_60/ts_132299v180000p.pdf)
- SMS [TS 24.341](https://www.etsi.org/deliver/etsi_ts/124300_124399/124341/18.00.00_60/ts_124341v180000p.pdf)
- Messaging [TS 24.247](https://www.etsi.org/deliver/etsi_ts/124200_124299/124247/18.00.00_60/ts_124247v180000p.pdf)
  - MSRP [RFC 4975](https://www.rfc-editor.org/rfc/rfc4975.html), connection setup [RFC 6135](https://www.rfc-editor.org/rfc/rfc6135.html)
- Emergency [TS 23.167](https://www.etsi.org/deliver/etsi_ts/123100_123199/123167/18.02.00_60/ts_123167v180200p.pdf)


## Flows
- [Registration](doc/registration.md)
- [Session Control](doc/session.md)
- [Transaction](doc/transaction.md)


## Components
- IMS (compose.yml)
  - [x] [CSCF](doc/images.md#kamailio-p-cscfi-cscfs-cscf)
    - [x] Proxy — every session's media anchored on rtpengine as its IMS-AGW, the Rx flows naming the AGW ([TS 23.228 Annex G](images/kamailio/cscf/proxy.cfg)); MSRP sessions pointed at the AGW's MSRP relay, a kamailio beside rtpengine ([cscf/msrp.cfg](images/kamailio/cscf/msrp.cfg)), TCP only, no MSRPS
    - [x] Interrogating
    - [x] Serving
    - [x] Emergency — PSAP chosen from local configuration by service URN and cell, no LRF ([TS 24.229 5.11](images/kamailio/cscf/emergency.cfg))
  - [x] IBCF — entry and exit point on Ici: peer screening, topology hiding, header and body screening, privacy, rtpengine as TrGW, CDRs; no roaming registration, transcoding or STIR/SHAKEN ([TS 24.229 5.10](images/kamailio/cscf/border.cfg))
  - [x] TAS — call barring by number prefix, outgoing and incoming, per subscriber in valkey ([TS 24.611](images/kamailio/as/telephony.cfg))
  - [x] [DB](doc/images.md#ims-db)
  - [x] [rtpengine](doc/images.md#rtpengine)
  - [x] [DNS](doc/images.md#coredns)
    - [x] ENUM — a dialled number translated to a SIP URI, off-range numbers broken out to the IBCF ([session flow](doc/session.md))
- Core Network (core.yml)
  - [x] [DRA](doc/images.md#freediameter-dra)
  - [x] [HSS](doc/images.md#open5gs-hsspcrfpgw)
  - [x] HSS UI
  - [x] [PCRF](doc/images.md#open5gs-hsspcrfpgw)
  - [x] PGW (CUPS)
    - [x] [SMF](doc/images.md#open5gs-hsspcrfpgw)
    - [x] [UPF](doc/images.md#open5gs-hsspcrfpgw)
  - [ ] SMSC
  - [x] MongoDB
- Billing (billing.yml)
  - [x] [OCS](doc/images.md#cgrates-billing)
- Monitoring (monitor.yml)
  - [x] Fluent Bit
  - [x] Loki
  - [x] cAdvisor
  - [x] Prometheus
  - [ ] Alertmanager
  - [x] Grafana
- Capture (monitor.yml, `debug` profile, [doc](doc/trace.md))
  - [x] tcpdump
  - [x] [webshark](https://github.com/lyatanski/webshark)
  - [x] `ims.lua` — SIP and Diameter under one filter
- Testing (compose.yml, `test` profile)
  - [x] [pro2call](doc/images.md#test) — S5/S8 attach, IMS-AKA registration, calls, SMS
