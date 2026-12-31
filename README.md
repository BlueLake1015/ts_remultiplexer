# TS Remultiplexer

Receives up to 128 MPEG-2 transport streams over IP, builds up to 128 new ones from
their services, and monitors both by ETSI TR 101 290. The engine is written in C. It
runs as a service with a web panel, or inside a Qt desktop program, on Linux and Windows.

![The web panel](docs/web-overview.png)

| | |
|---|---|
| **Input, output** | UDP, RTP, RTSP, RTMP, HLS, MPEG-DASH; MPTS and SPTS; packets of 188 and 204 bytes |
| **Routing** | Any service or PID of any input to any output, to several at once |
| **PIDs** | Remapping, filtering, copies |
| **PSI/SI** | Made anew, passed on, extracted, injected, spooled from a directory |
| **Programme guide** | EIT present/following and schedule, from the inputs, XMLTV files or by hand |
| **Clock and rate** | PCR restamping exact to 1 µs; constant or variable bit rate |
| **Scrambling** | DVB-CSA2, DVB-CISSA and AES-CBC, BISS mode 1, BISS 2 modes 1 and E; descrambling with the same keys |
| **Redundancy** | Up to three backup sources per input, hot or cold; up to 16 destinations per output |

> **DVB-CSA3** is prepared but not included: its specification is confidential and given
> only to licensees of ETSI. The cipher is loaded as a [module](docs/ARCHITECTURE.md#dvb-csa3).
> Without one, an output that asks for CSA3 is refused.

## Start

### As a service on Linux

```bash
sudo cmake --install build
sudo sysctl --system
sudo systemctl enable --now tsremuxd
sudo cat /var/lib/tsremux/initial-password.txt
```

The panel is at `http://<machine>:8080/`, user `admin`.

### As a service on Windows

In a console with administrator rights:

```bat
tsremuxd --install
type C:\ProgramData\tsremux\initial-password.txt
```

`tsremuxd --uninstall` removes it. Allow the ports in the Windows firewall if others are to
reach the panel or the streams.

### As a desktop program

Start `tsremux-desktop`. The engine runs in the program and ends with it. **File > Connect
to a service** administers a service on another machine instead.

### Without installing

`tsremuxd --data ./data` runs in the console. `--set-password admin` sets a new password
while the service is stopped. `--help` shows all options.

## Ports

| Port | |
|---|---|
| 8080 | Web panel and [API](docs/API.md) |
| 8081 | HLS and MPEG-DASH, only while an output uses them |
| 8554, 1935 | RTSP and RTMP, only while a channel uses them |

## Build

mbedTLS is included. The desktop program needs Qt 6.4 or later; without Qt it is left out.

**Linux:** `sudo apt install build-essential cmake ninja-build qt6-base-dev`, then

```bash
cmake --preset release
cmake --build --preset release
```

**Windows:** open the solution for your Visual Studio and build it. It needs the workload
"Desktop development with C++", but neither CMake nor an extension for Qt.

| Visual Studio | Solution | Programs |
|---|---|---|
| 2022 | `TsRemultiplexer_vs2022.sln` | `out\vs2022\Release` |
| 2026 | `TsRemultiplexer_vs2026.sln` | `out\vs2026\Release` |

F5 starts the desktop program. If `tsremuxd` is the startup project, it runs in the console
and keeps its data in `data` next to the program.

Qt 6 for MSVC is expected in `C:\Qt\6.8.3\msvc2022_64`. For another place, set the environment
variable `TsrQtDir` or write a file `vs\local.props`, which git ignores:

```xml
<Project>
  <PropertyGroup>
    <TsrQtDir>D:\Qt\6.9.0\msvc2022_64</TsrQtDir>
  </PropertyGroup>
</Project>
```

Without Qt only the project `tsremux-desktop` fails. After adding or removing a source file,
run `python tools/gen_vs_projects.py`; it writes the projects anew.

CMake builds on Windows as well, and makes a directory `dist` that runs on machines without
Visual Studio or Qt. In a developer prompt:

```bat
cmake --preset vs2022
cmake --build --preset vs2022
cmake --install build-vs2022 --config Release --prefix dist
```

For Visual Studio 2026 write `vs2026`; it needs its own CMake 4.2 or later. If Qt is in another
place, add `-DCMAKE_PREFIX_PATH=...` to the first command.

## Tests

```bash
build/bin/tsr_unit                        # units, standard vectors, damaged data
python3 tests/integration/run.py          # 25 tests with real streams; -l lists them
python3 tests/integration/load.py 20 csa2 # 128 inputs, 128 scrambled outputs
python3 tests/integration/loop.py         # every protocol out and in, with the files that run.py has made
```

The integration tests need FFmpeg (6.1 and 9.1 are tested) and [TSDuck](https://tsduck.io) in
the `PATH`; `TSDUCK=/dir/usr` names an unpacked package. They run on Windows as well:

```bat
set TSREMUXD=out\vs2022\Release\tsremuxd.exe
python tests\integration\run.py
```

`tests/ui/ui.mjs` tests the web panel in a browser.

## More

- [Configuration](docs/CONFIGURATION.md): every field, addresses, scrambling, spooling
- [API](docs/API.md): control by HTTP or from C
- [Architecture](docs/ARCHITECTURE.md): how it works, limits, security
