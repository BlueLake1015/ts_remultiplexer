# Configuration

<!-- Written by tools/gen_config_doc.py; change the texts there. -->

The configuration is a JSON file, `config.json` in the data directory, with the parts
`system`, `inputs` and `outputs`. The web panel, the desktop program and the
[API](API.md) work on the same objects. Fields that are left out have their default;
unknown fields are refused.

## Addresses

| Protocol | Source | Destination |
|---|---|---|
| UDP | `udp://239.1.1.1:5000`, `udp://10.0.0.7@239.1.1.1:5000` (from one sender only), `udp://:5000` (unicast) | `udp://239.1.1.1:5000`, `udp://host:5000` |
| RTP | `rtp://239.1.1.1:5000` | `rtp://239.1.1.1:5000` |
| RTSP | `rtsp://user:password@host/path`; transport stream, or H.264, H.265, AAC, MPEG audio | `rtsp://host/path` publishes; with `listen` viewers use `rtsp://engine:8554/path` |
| RTMP | `rtmp://host/app/stream`; with `listen` publishers send to `rtmp://engine:1935/app/stream`. H.264, HEVC (enhanced RTMP), AAC, MP3 | `rtmp://host/app/stream` publishes; with `listen` viewers use `rtmp://engine:1935/app/stream` |
| HLS | `https://host/index.m3u8`; transport stream or fragmented MP4, separate audio, AES-128 | `hls://name`, served as `http://engine:8081/hls/name/index.m3u8` |
| MPEG-DASH | `https://host/manifest.mpd` with SegmentTemplate | `dash://name`, served as `http://engine:8081/dash/name/manifest.mpd` |
| HTTP | `http://host/stream`, a transport stream without end | |
| File | `file:///path/file.ts`, played in a loop | `file:///path/file.ts`, appended to |

`rtsps`, `rtmps` and `https` use TLS. Packets of 188 and 204 bytes are told apart by themselves.
FFmpeg, and players built on it, read packets of 204 bytes over RTSP without errors only if
`reed_solomon` is off: they take a parity byte of 0x47 for the start of the next packet.

## Scrambling

| `mode` | Algorithm | Key | Signalling |
|---|---|---|---|
| `biss1` | DVB-CSA | 12 digits (or 16 with checksums) | CA system 0x2600 |
| `biss2` | DVB-CISSA | 32 digits | CA system 0x2602, scrambling mode 0x10 |
| `biss2e` | DVB-CISSA | 32 digits, encrypted under `injected_id` | as `biss2` |
| `csa2` | DVB-CSA2 | 16 digits | scrambling mode 0x02 |
| `csa3` | DVB-CSA3, needs a [module](ARCHITECTURE.md#dvb-csa3) | 32 digits | scrambling mode 0x03 |
| `cissa` | DVB-CISSA (AES-128-CBC with the fixed vector of TS 103 127) | 32 digits | scrambling mode 0x10 |
| `aes-cbc` | AES-128 or AES-256 in CBC mode with a vector of your own | 32 or 64 digits | scrambling mode 0x80 (user defined) |

Keys are written, never read: requests return a handle such as `********:1F0A2B3C4D5E`
in their place. Sent back unchanged, it stands for the key. Only the backup
(`GET /api/config?secrets=1`) contains the keys. A service whose key cannot be used is
held back; it never goes out in the clear.

## Spooling

Every file in `spool_directory` holds one or more sections, or transport packets with
sections, and is sent again and again. The name says where and how often:
`0x0fa0_500_name.bin` goes to PID 0x0fa0 every 500 ms. Changes are taken over within
two seconds.

## Inputs

| Field | Type | Default | Meaning |
|---|---|---|---|
| `id` | string |  | Identifier; given automatically when empty |
| `name` | string |  | Name shown to people |
| `enabled` | boolean | `true` | Off: nothing is received |
| `sources` | list |  | The primary source and up to three backups, in order of preference |
| `standby` | `hot`, `cold` | `hot` | `hot`: all sources are received all the time; `cold`: backups connect when they are needed |
| `loss_ms` | 100 to 60000 | `1000` | So long without a packet counts as a loss |
| `switch_on_errors` | boolean | `false` | Also leave a source with an active error of the first priority of TR 101 290 |
| `revert` | boolean | `true` | Return to a preferred source when it is good again |
| `revert_s` | 1 to 3600 | `10` | How long it has to be good before |
| `buffer_packets` | 4096 to 262144 | `16384` | Size of the ring from which outputs read; rounded up to a power of two |
| `descramble` | list |  | Keys with which services are opened |

### `input[].sources`

| Field | Type | Default | Meaning |
|---|---|---|---|
| `url` | string |  | See [Addresses](#addresses) |
| `type` | `auto`, `udp`, `rtp`, `rtsp`, `rtmp`, `hls`, `dash`, `http`, `file` | `auto` | Needed only when the address does not tell |
| `interface` | string |  | Name or address of the network interface for multicast |
| `transport` | `auto`, `tcp`, `udp` | `auto` | RTSP: `auto` tries TCP, then UDP |
| `listen` | boolean | `false` | RTMP: wait for a publisher on the RTMP port of the engine |
| `verify_tls` | boolean | `true` | Refuse certificates that are not trusted |
| `jitter_ms` | 0 to 5000 | `100` | RTP: how long to wait for a packet that is late |
| `max_bandwidth` | 0 to 1000000000 | `0` | HLS, MPEG-DASH: take the best variant up to this bit rate; 0: the best |
| `user_agent` | string |  | HTTP |
| `headers` | string |  | HTTP: more header lines, one a line |

### `input[].descramble`

| Field | Type | Default | Meaning |
|---|---|---|---|
| `program` | 0 to 65535 | `0` | Service number; 0: all services |
| `mode` | `none`, `biss1`, `biss2`, `biss2e`, `csa2`, `csa3`, `cissa`, `aes-cbc` | `none` | See [Scrambling](#scrambling) |
| `even_key` | string |  | Key for packets with control bits `10` |
| `odd_key` | string |  | Key for `11`; empty: the same |
| `injected_id` | string |  | BISS 2 mode E |
| `iv` | string |  | AES-CBC; empty: zero |
| `residue` | `clear`, `cts` | `clear` | AES-CBC: how the end of a payload was treated |

## Outputs

| Field | Type | Default | Meaning |
|---|---|---|---|
| `id` | string |  | Identifier; given automatically when empty |
| `name` | string |  | Name shown to people |
| `enabled` | boolean | `true` | Off: nothing is sent |
| `mode` | `remux`, `passthrough` | `remux` | `remux`: a new stream from services; `passthrough`: a whole input as it is |
| `input` | string |  | Passthrough: the input |
| `drop_pids` | list of PIDs |  | Passthrough: PIDs that are left out |
| `tsid` | 0 to 65535 | `1` | transport_stream_id |
| `onid` | 0 to 65535 | `1` | original_network_id |
| `network_id` | 0 to 65535 | `1` | network_id of the NIT |
| `network_name` | string |  | For the NIT |
| `nit_descriptors` | string |  | Descriptors of this stream in the NIT, in hexadecimal digits, for example a delivery system descriptor |
| `rate_mode` | `cbr`, `vbr` | `cbr` | `cbr`: filled up with null packets; `vbr`: no stuffing |
| `bitrate` | 0 to 1000000000 | `10000000` | bit/s with packets of 188 bytes. CBR: the rate; VBR: the peak, 0 for none |
| `delay_ms` | 50 to 5000 | `300` | Time from input to output. It takes up the jitter of the network and has to be longer than the distance of the PCRs |
| `pcr_restamp` | boolean | `true` | Write the PCR anew for the place where it is sent |
| `pcr_interval_ms` | 0 to 100 | `38` | Insert a PCR when the input gives none for so long; 0: never |
| `services` | list |  | Services of the stream |
| `pids` | list |  | Single PIDs beside the services |
| `inject` | list |  | Tables of your own |
| `spool_directory` | string |  | Directory with tables that are sent in turn, see [Spooling](#spooling) |
| `psi` | object |  | Tables of the stream |
| `destinations` | list |  | Where the stream goes; up to 16 |

### `output[].services`

| Field | Type | Default | Meaning |
|---|---|---|---|
| `enabled` | boolean | `true` | Off: the service is left out |
| `input` | string |  | Identifier of the input |
| `program` | 0 to 65535 | `0` | Service number in the input; 0: the first one. An input with a single service is taken whatever its number is |
| `sid` | 0 to 65535 | `0` | New service number; 0: as in the input |
| `name` | string |  | New name; empty: as in the input |
| `provider` | string |  | New provider name |
| `service_type` | 0 to 255 | `0` | service_type of the SDT; 0: as in the input |
| `pmt_pid` | 0 to 8190 | `0` | 0: automatic |
| `lcn` | 0 to 1023 | `0` | Logical channel number in the NIT; 0: none |
| `streams` | list |  | Exceptions for single streams |
| `other_streams` | boolean | `true` | Take streams that are not named in `streams` |
| `epg` | `input`, `channel`, `off` | `input` | Events from the EIT of the `input`, or from a guide `channel` |
| `epg_channel` | string |  | Identifier of the guide channel (XMLTV) |
| `ca` | `auto`, `pass`, `strip` | `auto` | CA descriptors, ECMs and EMMs of the input: `auto` keeps them unless the service is descrambled or scrambled here |
| `scrambling` | object |  | See [Scrambling](#scrambling) |

### `output[].services[].streams`

| Field | Type | Default | Meaning |
|---|---|---|---|
| `pid` | 0 to 8190 | `0` | PID in the input |
| `enabled` | boolean | `true` | Off: the stream is left out |
| `out` | list of PIDs |  | PIDs in the output; several make copies; empty: automatic |

### `output[].services[].scrambling`

| Field | Type | Default | Meaning |
|---|---|---|---|
| `mode` | `none`, `biss1`, `biss2`, `biss2e`, `csa2`, `csa3`, `cissa`, `aes-cbc` | `none` | See [Scrambling](#scrambling) |
| `even_key` | string |  | Hexadecimal digits |
| `odd_key` | string |  | With it the two keys take turns |
| `injected_id` | string |  | BISS 2 mode E |
| `iv` | string |  | AES-CBC; empty: zero |
| `residue` | `clear`, `cts` | `clear` | AES-CBC: `clear` leaves an incomplete block as it is, `cts` uses residual block termination |
| `crypto_period_s` | 1 to 86400 | `10` | How long a key is used when there are two |
| `scramble` | `all`, `audio_video`, `video`, `audio` | `all` | Which streams |

### `output[].pids`

| Field | Type | Default | Meaning |
|---|---|---|---|
| `input` | string |  | Identifier of the input |
| `pid` | 0 to 8190 | `0` | PID in the input |
| `out` | list of PIDs |  | PIDs in the output; several make copies |

### `output[].inject`

| Field | Type | Default | Meaning |
|---|---|---|---|
| `enabled` | boolean | `true` |  |
| `name` | string |  | For people |
| `pid` | 0 to 8190 | `0` | PID |
| `interval_ms` | 20 to 3600000 | `1000` | Repetition |
| `data` | string |  | One or more complete sections in hexadecimal digits; a wrong CRC is corrected |
| `file` | string |  | A file with sections, instead of `data` |

### `output[].psi`

| Field | Type | Default | Meaning |
|---|---|---|---|
| `pat_ms` | 20 to 500 | `100` | Repetition of the PAT |
| `pmt_ms` | 20 to 500 | `100` | Repetition of the PMTs |
| `sdt` | `regenerate`, `pass`, `off` | `regenerate` | Made anew, passed from `si_input`, or left out |
| `sdt_ms` | 100 to 10000 | `1000` | Repetition |
| `nit` | `regenerate`, `pass`, `off` | `regenerate` | As `sdt` |
| `nit_ms` | 100 to 10000 | `2000` | Repetition |
| `eit` | `regenerate`, `pass`, `off` | `regenerate` | As `sdt` |
| `eit_pf_ms` | 200 to 10000 | `1000` | Repetition of present and following |
| `eit_schedule_ms` | 1000 to 120000 | `10000` | Repetition of the schedule |
| `eit_schedule_days` | 0 to 32 | `7` | 0: no schedule |
| `tdt` | `regenerate`, `pass`, `off` | `regenerate` | As `sdt`; made anew from the clock of the machine |
| `tdt_ms` | 500 to 30000 | `10000` | Repetition |
| `bat` | `regenerate`, `pass`, `off` | `off` | `pass` repeats the BAT of `si_input` |
| `si_input` | string |  | Input of tables that pass; empty: that of the first service |
| `tot_country` | string |  | Three letters, for example `DEU`; with it a TOT is sent |
| `tot_offset_min` | -720 to 840 | `0` | Offset from UTC in the TOT |

### `output[].destinations`

| Field | Type | Default | Meaning |
|---|---|---|---|
| `enabled` | boolean | `true` |  |
| `url` | string |  | See [Addresses](#addresses) |
| `type` | `auto`, `udp`, `rtp`, `rtsp`, `rtmp`, `hls`, `dash`, `file` | `auto` | Needed only when the address does not tell |
| `interface` | string |  | Name or address of the network interface |
| `ttl` | 1 to 255 | `16` | Time to live of multicast |
| `dscp` | 0 to 63 | `0` | Differentiated services code point |
| `source_port` | 0 to 65535 | `0` | 0: any |
| `loopback` | boolean | `true` | Multicast also reaches programs on this machine |
| `packet_size` | 188 to 204 | `188` | 188 or 204 bytes |
| `reed_solomon` | boolean | `true` | With 204 bytes: RS(204,188) parity by EN 300 421; off: 0xFF |
| `packets_per_datagram` | 1 to 7 | `7` | Transport packets per UDP datagram |
| `listen` | boolean | `false` | RTSP, RTMP: serve viewers instead of publishing to a server |
| `verify_tls` | boolean | `true` | Refuse certificates that are not trusted |
| `directory` | string |  | HLS, MPEG-DASH: also write the files here |
| `segment_ms` | 500 to 30000 | `4000` | Length of a segment; cut at the next key frame |
| `segments` | 3 to 100 | `6` | Segments in the playlist |
| `program` | 0 to 65535 | `0` | RTMP, HLS, MPEG-DASH: the service that is sent; 0: the first one |

## System

| Field | Type | Default | Meaning |
|---|---|---|---|
| `name` | string | `tsremux` | Name of the machine, shown to people |
| `web_bind` | string | `0.0.0.0` | Address of the administration |
| `web_port` | 1 to 65535 | `8080` |  |
| `web_certificate` | string |  | PEM file; with it the administration uses HTTPS |
| `web_private_key` | string |  | PEM file |
| `media_bind` | string | `0.0.0.0` | Address of the servers for viewers and publishers |
| `media_port` | 1 to 65535 | `8081` | HLS and MPEG-DASH |
| `rtsp_port` | 1 to 65535 | `8554` |  |
| `rtmp_port` | 1 to 65535 | `1935` |  |
| `log_level` | `error`, `warning`, `info`, `debug` | `info` |  |
| `workers` | 0 to 64 | `0` | Threads for outputs; 0: half the processors, at most 16. After a restart |
| `csa3_module` | string |  | Shared library with DVB-CSA3, see `cipher_module.h` |
| `xmltv` | list |  | Guides that are loaded regularly |

### `system[].xmltv`

| Field | Type | Default | Meaning |
|---|---|---|---|
| `url` | string |  | http, https, or a path |
| `refresh_hours` | 1 to 168 | `12` |  |
