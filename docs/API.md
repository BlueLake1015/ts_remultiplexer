# Control API

The web panel and the desktop program use this interface; anything they do can be
automated with it. Bodies and answers are JSON. An error has a status from 400 on and
the body `{"error": "..."}`.

## Session

```bash
T=$(curl -s http://host:8080/api/login -d '{"user":"admin","password":"..."}' | jq -r .token)
curl -s -H "Authorization: Bearer $T" http://host:8080/api/status
```

A session ends after 12 hours without a request. After five wrong passwords an address
waits a minute. A user has the role `admin` or `viewer`; a viewer may send only `GET`,
and sees neither keys nor passwords.

| Request | |
|---|---|
| `POST /api/login` | `{user, password}` gives `{token, user, role}` and sets a cookie |
| `POST /api/logout` | |
| `GET /api/me` | |
| `POST /api/password` | `{old, new}`: one's own password |

## State

| Request | |
|---|---|
| `GET /api/status` | Everything at a glance: inputs, outputs, servers, processor |
| `GET /api/events?since=SEQ&limit=N&source=ID` | Events, the oldest first |
| `GET /api/interfaces` | Network interfaces of the machine |
| `GET /api/schema` | Description of all fields with defaults and limits |

## Inputs and outputs

`{kind}` is `inputs` or `outputs`. The objects are described in
[CONFIGURATION.md](CONFIGURATION.md). Changes take effect at once: other channels are not
touched, and an output keeps its PIDs, counters and table versions.

| Request | |
|---|---|
| `GET /api/{kind}` | All of them |
| `POST /api/{kind}` | A new one (201) |
| `GET`, `PUT`, `DELETE /api/{kind}/ID` | One. An input that an output uses is not deleted (409) |
| `PATCH /api/{kind}/ID` | Only the fields given change; lists are replaced as a whole |
| `GET /api/{kind}/ID/status` | Services, PIDs, TR 101 290, sources or destinations |
| `GET /api/{kind}/ID/tables` | PSI and SI in the stream, decoded |
| `POST /api/{kind}/ID/reset` | Error counters to zero |
| `GET /api/inputs/ID/sections?pid=P&table=T` | Extraction: the sections as they were received, one after another |
| `POST /api/inputs/ID/switch` | `{"source": 1}`: change to a source, counted from 0 |

```bash
# an input with a backup, and a multiplex of two services, one of them scrambled
curl -s -H "Authorization: Bearer $T" http://host:8080/api/inputs -d '{
  "id": "sat1", "sources": [{"url": "udp://239.1.1.1:5000"}, {"url": "https://backup.example/index.m3u8"}]}'
curl -s -H "Authorization: Bearer $T" http://host:8080/api/outputs -d '{
  "id": "mux1", "bitrate": 20000000, "tsid": 10, "onid": 20, "network_name": "Example",
  "services": [
    {"input": "sat1", "program": 101, "sid": 1, "name": "One", "lcn": 1},
    {"input": "sat1", "program": 102, "sid": 2, "scrambling": {"mode": "biss1", "even_key": "112233445566"}}],
  "destinations": [{"url": "rtp://239.2.2.2:6000", "interface": "eth1"}]}'
```

## Programme guide

| Request | |
|---|---|
| `GET /api/epg/channels` | Guide channels, and services whose EIT an input brings |
| `GET /api/epg/events?key=KEY&from=T&to=T` | Events; `key` as given by `channels`, times in ISO 8601 |
| `POST /api/epg/import` | The body is an XMLTV file |
| `POST /api/epg/events` | `{channel, start, duration, title, subtitle, description, lang, genre, age}` |
| `DELETE /api/epg/events?channel=C&id=N` | |
| `DELETE /api/epg/channels?channel=C` | |

## System

| Request | |
|---|---|
| `GET`, `PUT`, `PATCH /api/system` | Settings |
| `GET /api/config` | The whole configuration; with `?secrets=1` including the keys |
| `PUT /api/config` | Replaces it. Channels that do not change keep running |
| `GET`, `POST /api/users`; `PUT`, `DELETE /api/users/NAME` | `{name, role, password}` |

## In a program

The same requests work without a network through `engine/include/tsremux/tsremux.h`:

```c
tsr_options o = { .data_dir = "data", .log_stderr = 1 };
char err[256];
tsr_engine *e = tsr_open(&o, err, sizeof err);
int status;
char *json = tsr_request(e, "GET", "/api/status", NULL, NULL, 0, &status, NULL);
tsr_free(json);
tsr_close(e);
```
