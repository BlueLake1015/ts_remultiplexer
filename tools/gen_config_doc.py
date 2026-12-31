#!/usr/bin/env python3
"""Writes docs/CONFIGURATION.md from the description that the engine gives of its own
configuration (GET /api/schema) and the texts below. Fails when a field has no text.
Usage: gen_config_doc.py schema.json > docs/CONFIGURATION.md"""
import json, sys

T = {
'input': {
 'id': 'Identifier; given automatically when empty', 'name': 'Name shown to people', 'enabled': 'Off: nothing is received', 'sources': 'The primary source and up to three backups, in order of preference',
 'standby': '`hot`: all sources are received all the time; `cold`: backups connect when they are needed', 'loss_ms': 'So long without a packet counts as a loss', 'switch_on_errors': 'Also leave a source with an active error of the first priority of TR 101 290',
 'revert': 'Return to a preferred source when it is good again', 'revert_s': 'How long it has to be good before', 'buffer_packets': 'Size of the ring from which outputs read; rounded up to a power of two', 'descramble': 'Keys with which services are opened'},
'input.sources': {
 'url': 'See [Addresses](#addresses)', 'type': 'Needed only when the address does not tell', 'interface': 'Name or address of the network interface for multicast', 'transport': 'RTSP: `auto` tries TCP, then UDP', 'listen': 'RTMP: wait for a publisher on the RTMP port of the engine',
 'verify_tls': 'Refuse certificates that are not trusted', 'jitter_ms': 'RTP: how long to wait for a packet that is late', 'max_bandwidth': 'HLS, MPEG-DASH: take the best variant up to this bit rate; 0: the best', 'user_agent': 'HTTP', 'headers': 'HTTP: more header lines, one a line'},
'input.descramble': {
 'program': 'Service number; 0: all services', 'mode': 'See [Scrambling](#scrambling)', 'even_key': 'Key for packets with control bits `10`', 'odd_key': 'Key for `11`; empty: the same', 'injected_id': 'BISS 2 mode E', 'iv': 'AES-CBC; empty: zero', 'residue': 'AES-CBC: how the end of a payload was treated'},
'output': {
 'id': 'Identifier; given automatically when empty', 'name': 'Name shown to people', 'enabled': 'Off: nothing is sent', 'mode': '`remux`: a new stream from services; `passthrough`: a whole input as it is', 'input': 'Passthrough: the input', 'drop_pids': 'Passthrough: PIDs that are left out',
 'tsid': 'transport_stream_id', 'onid': 'original_network_id', 'network_id': 'network_id of the NIT', 'network_name': 'For the NIT', 'nit_descriptors': 'Descriptors of this stream in the NIT, in hexadecimal digits, for example a delivery system descriptor',
 'rate_mode': '`cbr`: filled up with null packets; `vbr`: no stuffing', 'bitrate': 'bit/s with packets of 188 bytes. CBR: the rate; VBR: the peak, 0 for none', 'delay_ms': 'Time from input to output. It takes up the jitter of the network and has to be longer than the distance of the PCRs',
 'pcr_restamp': 'Write the PCR anew for the place where it is sent', 'pcr_interval_ms': 'Insert a PCR when the input gives none for so long; 0: never', 'services': 'Services of the stream', 'pids': 'Single PIDs beside the services', 'inject': 'Tables of your own',
 'spool_directory': 'Directory with tables that are sent in turn, see [Spooling](#spooling)', 'psi': 'Tables of the stream', 'destinations': 'Where the stream goes; up to 16'},
'output.services': {
 'enabled': 'Off: the service is left out', 'input': 'Identifier of the input', 'program': 'Service number in the input; 0: the first one. An input with a single service is taken whatever its number is', 'sid': 'New service number; 0: as in the input', 'name': 'New name; empty: as in the input', 'provider': 'New provider name',
 'service_type': 'service_type of the SDT; 0: as in the input', 'pmt_pid': '0: automatic', 'lcn': 'Logical channel number in the NIT; 0: none', 'streams': 'Exceptions for single streams', 'other_streams': 'Take streams that are not named in `streams`',
 'epg': 'Events from the EIT of the `input`, or from a guide `channel`', 'epg_channel': 'Identifier of the guide channel (XMLTV)', 'ca': 'CA descriptors, ECMs and EMMs of the input: `auto` keeps them unless the service is descrambled or scrambled here', 'scrambling': 'See [Scrambling](#scrambling)'},
'output.services.streams': {'pid': 'PID in the input', 'enabled': 'Off: the stream is left out', 'out': 'PIDs in the output; several make copies; empty: automatic'},
'output.services.scrambling': {
 'mode': 'See [Scrambling](#scrambling)', 'even_key': 'Hexadecimal digits', 'odd_key': 'With it the two keys take turns', 'injected_id': 'BISS 2 mode E', 'iv': 'AES-CBC; empty: zero', 'residue': 'AES-CBC: `clear` leaves an incomplete block as it is, `cts` uses residual block termination', 'crypto_period_s': 'How long a key is used when there are two', 'scramble': 'Which streams'},
'output.pids': {'input': 'Identifier of the input', 'pid': 'PID in the input', 'out': 'PIDs in the output; several make copies'},
'output.inject': {'enabled': '', 'name': 'For people', 'pid': 'PID', 'interval_ms': 'Repetition', 'data': 'One or more complete sections in hexadecimal digits; a wrong CRC is corrected', 'file': 'A file with sections, instead of `data`'},
'output.psi': {
 'pat_ms': 'Repetition of the PAT', 'pmt_ms': 'Repetition of the PMTs', 'sdt': 'Made anew, passed from `si_input`, or left out', 'sdt_ms': 'Repetition', 'nit': 'As `sdt`', 'nit_ms': 'Repetition', 'eit': 'As `sdt`', 'eit_pf_ms': 'Repetition of present and following', 'eit_schedule_ms': 'Repetition of the schedule', 'eit_schedule_days': '0: no schedule',
 'tdt': 'As `sdt`; made anew from the clock of the machine', 'tdt_ms': 'Repetition', 'bat': '`pass` repeats the BAT of `si_input`', 'si_input': 'Input of tables that pass; empty: that of the first service', 'tot_country': 'Three letters, for example `DEU`; with it a TOT is sent', 'tot_offset_min': 'Offset from UTC in the TOT'},
'output.destinations': {
 'enabled': '', 'url': 'See [Addresses](#addresses)', 'type': 'Needed only when the address does not tell', 'interface': 'Name or address of the network interface', 'ttl': 'Time to live of multicast', 'dscp': 'Differentiated services code point', 'source_port': '0: any', 'loopback': 'Multicast also reaches programs on this machine',
 'packet_size': '188 or 204 bytes', 'reed_solomon': 'With 204 bytes: RS(204,188) parity by EN 300 421; off: 0xFF', 'packets_per_datagram': 'Transport packets per UDP datagram', 'listen': 'RTSP, RTMP: serve viewers instead of publishing to a server', 'verify_tls': 'Refuse certificates that are not trusted',
 'directory': 'HLS, MPEG-DASH: also write the files here', 'segment_ms': 'Length of a segment; cut at the next key frame', 'segments': 'Segments in the playlist', 'program': 'RTMP, HLS, MPEG-DASH: the service that is sent; 0: the first one'},
'system': {
 'name': 'Name of the machine, shown to people', 'web_bind': 'Address of the administration', 'web_port': '', 'web_certificate': 'PEM file; with it the administration uses HTTPS', 'web_private_key': 'PEM file', 'media_bind': 'Address of the servers for viewers and publishers', 'media_port': 'HLS and MPEG-DASH', 'rtsp_port': '', 'rtmp_port': '',
 'log_level': '', 'workers': 'Threads for outputs; 0: half the processors, at most 16. After a restart', 'csa3_module': 'Shared library with DVB-CSA3, see `cipher_module.h`', 'xmltv': 'Guides that are loaded regularly'},
'system.xmltv': {'url': 'http, https, or a path', 'refresh_hours': ''},
}
HEAD = {'input': 'Inputs', 'output': 'Outputs', 'system': 'System'}
used = set()


def table(path, fields):
    print('\n%s %s\n' % ('##' if '.' not in path else '###', HEAD.get(path, '`%s`' % path.replace('.', '[].').replace('psi', 'psi'))))
    print('| Field | Type | Default | Meaning |\n|---|---|---|---|')
    for f in fields:
        text = T[path][f['name']]
        used.add((path, f['name']))
        t, d = f['type'], f.get('default', '')
        if t == 'integer':
            t = '%d to %d' % (f['min'], f['max'])
        elif t == 'enum':
            t = ', '.join('`%s`' % v for v in f['values'])
        elif t == 'integers':
            t = 'list of PIDs'
        elif t in ('array', 'object'):
            t = 'list' if t == 'array' else 'object'
        print('| `%s` | %s | %s | %s |' % (f['name'], t, '' if d == '' else '`%s`' % json.dumps(d).strip('"'), text))
    for f in fields:
        if 'fields' in f:
            table(path + '.' + f['name'], f['fields'])


s = json.load(open(sys.argv[1]))
print('''# Configuration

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
two seconds.''')
for k in ('input', 'output', 'system'):
    table(k, s[k])
left = [(p, f) for p in T for f in T[p] if (p, f) not in used]
if left:
    sys.exit('texts without a field: %s' % left)
