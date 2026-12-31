# Architecture

```
 engine/      the engine, a C11 library with one public header
   src/base     platform layer (Linux, Windows), JSON, XML, text
   src/ts       packets, sections, TR 101 290, elementary streams
   src/fmt      FLV, fragmented MP4
   src/net      sockets, TLS, HTTP, RTP, RTSP, RTMP
   src/crypto   DVB-CSA2, DVB-CISSA, AES-CBC, BISS, modules
   src/core     inputs, remultiplexer, tables, guide, destinations, control
 service/     tsremuxd: systemd or Windows service
 web/         the web panel, compiled into the engine
 desktop/     the Qt program; runs the engine itself or connects to a service
 third_party/ mbedTLS, for TLS, AES and digests
```

Both user interfaces send the same [requests](API.md). `tsr_request()` carries them out;
the web server only adds sessions.

## The way of a packet

```
 source thread           timeline            probe          descrambler
 UDP RTP RTSP RTMP  -->  time of every  -->  PSI/SI,   -->  BISS, CSA, --+
 HLS DASH HTTP file      packet              TR 101 290     AES          |
 (up to 4 per input)                                                     v
                                                              ring of the input
                                                                | | |
              +-------------------------------------------------+ | |
              v                       (any number of outputs read) v v
 remultiplexer                scrambler            probe        destinations
 PIDs, counters, PCR,   -->   all outputs of  -->  TR 101  -->  UDP RTP RTSP
 tables, stuffing             a worker at once     290          RTMP HLS DASH file
```

**Rings.** One thread writes, any number of outputs read, without locks. A packet that
goes to ten outputs is received once. An output that falls behind loses packets; it
never holds up the input.

**Time.** Every packet in a ring has the time, on the clock of the machine, at which it
belongs into the stream. For UDP and RTP the clock of the sender is recovered: the
network can only delay a packet, so the earliest of 32 PCRs tells where that clock
stands, and the earliest ones of 20 s each, compared over a minute, how fast it runs. Neither
a pause nor lost packets are taken for a frequency. Corrections are made in steps below 500 ns
per PCR. The other programmes of a multiplex follow the clock of the first one; if one has a
clock of its own, that is found in the same way. Sources that deliver in bursts (HLS,
MPEG-DASH, RTMP, RTSP over TCP, files) are played by their PCRs.

**Remultiplexing.** An output has a time line of its own. At a constant bit rate packet
*n* leaves at *n* × 1504 / rate, computed without rounding errors. A packet is due a
fixed delay after its time in the input. The PCR is corrected by the difference between
the place it should have and the place it got. So the PCR stays exact to about one tick
of 27 MHz, whatever the network and the multiplexing do. PTS and DTS need no change.

**Workers.** Outputs are spread over a few threads that run every millisecond. A worker
collects the packets that have to be scrambled from all its outputs; the DVB-CSA
implementation then handles up to 64 packets with different keys side by side.

**PIDs stay.** An output remembers which PID a stream got. A change of the
configuration or of the source does not move it. If a backup has other PIDs, its
streams take the places of the primary's by kind and language.

## Redundancy

Redundancy is internal: it protects against the loss of a source or of a way to the
network, within one engine.

- An input has up to four sources, received at the same time (hot) or connected when
  needed (cold). It changes after a loss, or on errors of the first priority, and
  returns when the preferred source has been good for a while.
- An output has up to 16 destinations, for example the same stream over two interfaces.

Two machines that stand in for each other are not part of this version.

## TR 101 290

Every source and every output is measured: all indicators of the three priorities, with
these limits:

- 2.4 PCR_accuracy_error is judged only while the bit rate is constant.
- 3.3 Buffer_error and 3.9 Empty_buffer_error look at the transport buffers of audio,
  video and PMT. The buffers behind them depend on the profile and level, and are not
  modelled.
- 3.2 SI_repetition_error covers the minimum distance; that sections come often enough
  is checked by the indicator of each table.

Errors of the first two priorities appear as events.

## Scrambling

DVB-CSA2, DVB-CISSA and BISS are implemented from public descriptions. They are tested
against libdvbcsa, the vectors of ETSI TS 103 127, the example of EBU Tech 3292, and
TSDuck. Keys are fixed; with two keys the control bits alternate every crypto period.
There is no interface to a conditional access system (SimulCrypt), and no BISS-CA.

### DVB-CSA3

The specification of DVB-CSA3 is confidential. ETSI gives it to licensees only, so the
algorithm **is not part of this program**, and an output that asks for it is refused.
Everything around it is there: keys, crypto periods, control bits, signalling. A
licensee builds the cipher into a shared library with the interface of
[`cipher_module.h`](../engine/include/tsremux/cipher_module.h) and names it in the
system settings. `tests/integration/test_cipher.c` shows the form of such a module; its
"cipher" protects nothing.

## Security

- The first start makes a random password; there is no default one.
- `config.json` holds the keys and `users.json` the salted password digests
  (PBKDF2-SHA256). Both can be read only by the owner; on Windows also by
  administrators.
- The administration and the media have separate ports, so a firewall can keep them
  apart. Without a certificate the administration uses plain HTTP: set one, or keep the
  port inside a trusted network.
- Viewers of HLS, MPEG-DASH, RTSP and RTMP are not asked for a password. Whoever
  reaches the RTMP port and knows the path of an input can publish to it.
- An administrator can name files as sources and destinations. The systemd unit limits
  what the service can reach to `/var/lib/tsremux`.
- Text from streams reaches the web page only as text. All parsers are tested with
  damaged data under the address sanitizer.
