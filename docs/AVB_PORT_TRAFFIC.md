<!-- Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com> -->
<!-- SPDX-License-Identifier: MIT -->
# Other traffic on the AVB port

Keep downloads, file copies and remote logins off the port that carries AVB
streams, on any board whose Ethernet port has one receive queue. The Raspberry
Pi 5 is such a board. A network switch gives stream packets priority on the
wire. Inside the board nothing does: they wait in one queue with everything
else that arrives.

This page says how to tell that it is happening, and how to send a Pi's other
traffic over WiFi.

## What was seen

Two Raspberry Pi 5 bridges listened to the same AM824 stream, at 96 kHz with
packets every 125 us. Files of about 280 KB were sent to one of them.

| The file arrived over | Transfers | With late packets | With a slip |
|---|---|---|---|
| the AVB port | 12 | 3 | 2 |
| WiFi | 32 | 0 | 0 |

The late packets were up to 474 us late. The other bridge had every packet of
the same stream on time, so the talker and the network were not the cause.
Files of the same size that left by the AVB port made nothing late, in 12
transfers over a slower path.

What is not known is where in the kernel the time goes: in the queue behind
the other packets, or in the interrupt thread that empties it, which shares
its CPUs with ordinary work.

## How to tell

A bridge prints a `[lanes]` line each second, and the counts of its timers with
it:

- `late` goes up and the `[stream RX timer]` counts do not: the program read
  the packets when it should, and they were not there yet.
- `late` goes up together with that timer's counts: the program itself was
  held up. That is another problem. See [PTP_WAKE_TIMING.md](PTP_WAKE_TIMING.md).

A second listener of the same stream settles where the delay is. If it has the
packets on time, look at the board that does not.

## Send other traffic over WiFi

NetworkManager prefers a wired port to WiFi for the internet: its default
metrics are 100 and 600, and the lower one wins. These commands turn that
round and keep the wired port as the fallback. Run them on the Pi once its
WiFi works.

    wifi=$(nmcli -g GENERAL.CON-UUID dev show wlan0)
    wired=$(nmcli -g GENERAL.CON-UUID dev show eth0)
    sudo nmcli con modify "$wifi" ipv4.route-metric 50
    sudo nmcli con modify "$wired" ipv6.never-default yes
    sudo nmcli dev reapply wlan0
    sudo nmcli dev reapply eth0

The fourth line matters where the wired network has IPv6 and the WiFi does
not. Without it a program that can use IPv6 goes back to the wired port.

Check where a connection leaves:

    ip route get 1.1.1.1

A connection that was open before the change keeps its old address. Restart a
service that holds one, such as a tunnel.

To go back:

    sudo nmcli con modify "$wifi" ipv4.route-metric -1
    sudo nmcli con modify "$wired" ipv6.never-default no
    sudo nmcli dev reapply wlan0
    sudo nmcli dev reapply eth0

## What stays on the wired port

- The streams, gPTP, MSRP and ATDECC. They name their interface and do not
  look at routes.
- Anything whose address is on the wired network itself, such as a local NTP
  server. That is wanted: its packets are few and small.
- A login or a copy to the Pi's wired address. Use its WiFi address. A
  `.local` name can give either one.
