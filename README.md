# CoreDump Dumper

## Payload Name

`coredump-dump.elf`

## Description

CoreDump Dumper is a PS5 payload that watches the console's coredump staging
directory and preserves crash dumps before the system deletes them.

When a title crashes, the console creates
`/devlog/system/sce_coredumps.0/<TitleID>_<Timestamp>/` and removes it again as
soon as the dump has been generated or uploaded. The window can be only a
couple of seconds, which makes a manual FTP copy unreliable.

CoreDump Dumper polls for new crash directories, pins every file with an open
descriptor, and copies the contents to persistent storage. Open descriptors
keep the data reachable even when the console unlinks the source directory
while a large dump is still being copied.

## Features

- Detects new crash dumps and saves them before the console deletes them.
- Preserves all available crash files, including the dump, screenshot, video,
  and metadata.
- Includes the kernel log from 60 seconds before the crash up to 3 seconds
  after the crash folder disappears, written to `_klog.txt`.
- Writes `_manifest.txt` with the saved file list, sizes, and copy status.
- Copies complete files only and does not leave temporary duplicates behind.
- Keeps copying from already-opened files even if the console deletes the
  source folder during a large dump.
- Runs unattended in the background and requires no interaction.
- Includes an ampr-emu-ng debug tab (9090 pages, trace, crash capture and one-click log download).
- Records the ampr-emu-ng debug build's counters for a whole game run, with markers and a
  per-interval chart (port 9090 must answer).

## Usage

Build and deploy with a payload loader, or use the deploy target:

```sh
PS5_HOST=192.168.1.50 PS5_PORT=9021 \
PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk make deploy
```

The payload runs until stopped. Its PID is written to
`/data/ps5-coredump-dumper/dumper.log`; it appears in Payload Manager as
`coredump-dump.elf`.

Only one instance runs at a time. Launching the payload again asks the previous
instance to exit, kills it if it does not within 5 seconds, and takes over.

No interaction is required after startup. The dumper reports readiness with a
debug toast and a log entry.

### Rest mode

The payload keeps running through rest mode. It closes `/dev/klog`, the watch
directory and the web port when the console starts to suspend, opens them again
after waking, and shows a "service restored" toast once the network is back.
The web port is also reopened whenever the console gets a new IP address.
`dumper.log` records each step in lines starting with `power:`, `network:` and
`web:`.

## Web UI

The payload serves a small web UI and JSON API on port 19090:

```text
http://<console-ip>:19090
```

It lists saved coredumps and their files, downloads a whole dump as a `.tar`
or individual files, deletes dumps, and shows `dumper.log`, `_klog.txt` and
`_manifest.txt`.

The UI lives in `web/` (Svelte 5, Tailwind CSS 4, DaisyUI 5) and is embedded in
the ELF, so no extra files are needed on the console. Building the payload
therefore needs Node.js and npm once; `make ui` rebuilds only the frontend.

For development run `npm run dev` inside `web/`. Vite listens on port 19090 and
proxies `/api` to `PS5_URL` (default `http://ps5:19090`).

API endpoints:

```text
GET    /api/dumps                 list coredumps and their files
GET    /api/dumps/<name>          download the dump as a tar archive
GET    /api/dumps/<name>/<file>   download one file
DELETE /api/dumps/<name>          delete the dump
POST   /api/launch/<TitleID>      start an installed game
POST   /api/close/<TitleID>       stop the running game
GET    /api/running               title id of the running game, or null
GET    /api/runs                  list ampr-emu-ng run recordings
GET    /api/runs/<name>           download a run as a tar archive
GET    /api/runs/<name>/<file>    download one run file
DELETE /api/runs/<name>           delete a run
POST   /api/runs/start            start recording now
POST   /api/runs/stop             stop the active run
POST   /api/runs/marker?text=...  add a marker to the active run
DELETE /api/runs/<name>/markers?index=N  delete one marker
GET    /api/logs                  list available logs
GET    /api/log?name=<path>       read a log
```

The API has no authentication, so only expose it on a trusted local network.
`POST /api/launch/<TitleID>` returns 409 while a game is already running.

### Ampr-emu-ng debug

The **Ampr-emu-ng - Debug** tab reads the debug build's diagnostics:

- proxies the `9090` pages (`/metrics`, `/fsfail`, `/modules`, `/threads`,
  `/queues`, `/set`);
- reads `/data/ampr_emu_trace.txt` and `/data/ampr_emu_tune.txt`;
- downloads all of them as one `ampr-emu-ng-logs.zip`;
- can trigger `/crash` on a frozen game so the system coredump is captured by
  this payload.

The `9090` pages need the debug `libSceAmpr-debug.sprx` and a running game. The
trace is still useful when a game crashes on start.

Debug endpoints:

```text
GET  /api/debug/status
GET  /api/debug/ampr?page=metrics|fsfail|modules|threads|queues|set
GET  /api/debug/trace
GET  /api/debug/tune
GET  /api/debug/logs.zip
POST /api/debug/crash
```

### Ampr-emu-ng runs

The **Ampr-emu-ng - Runs** tab records `/metrics` while the debug build
(`libSceAmpr-debug.sprx`) answers on port 9090. A run is started by hand (the
button or `POST /api/runs/start`), samples every 2 s, and can be stopped by
hand or ends when the game exits. Each run is stored under
`/data/ps5-coredump-dumper/runs/<TitleID>_<Timestamp>/` with one
`samples/<n>_<Timestamp>/metrics.txt` per sample, `markers.json`, `run.json`,
and the latest `/fsfail`, `/queues`, `/threads` and `/modules` (written into the
sample folder they were captured with). Add a marker while a run is active:

```text
POST /api/runs/marker?text=loading%20area
```

## Coredump Storage

Completed crashes are stored under:

```text
/data/ps5-coredump-dumper/coredumps/<TitleID>_<Timestamp>/
```

Example of a complete dump directory:

```text
/data/ps5-coredump-dumper/coredumps/PPSA00000_1794577085/
├── prosperocore-1794577085-0x00000068-eboot.bin.prosperodmp
├── prosperocore-1794577085-0x00000068-eboot.bin.prosperodmpmanifest
├── prosperocore-1794577085-0x00000068-eboot.bin-crash-screenshot.jpg
├── prosperocore-1794577085-0x00000068-eboot.bin-crash-video.webm
├── prosperocore-1794577085-0x00000068-eboot.bin-crash-video.json
├── prosperocore-report.prosperostate
├── coredump_info.json
├── _manifest.txt
└── _klog.txt
```

Each directory contains the copied crash evidence and two generated files:

- `_manifest.txt` — source path, file list, byte counts, and status for every
  tracked file.
- `_klog.txt` — kernel log covering 60 seconds before to 3 seconds after the
  crash directory disappeared.
- `_ampr_trace.txt` — a copy of `/data/ampr_emu_trace.txt` when the debug
  ampr-emu-ng build was in use.

## Build

Requirements:

- POSIX build host
- PS5 Payload SDK at `PS5_PAYLOAD_SDK`
- `llvm-config` on `PATH` for the SDK toolchain wrapper
- Node.js and npm for the bundled web UI

```sh
PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk make
```

The version is read from `VERSION` and embedded in the payload. Builds are
written to `dist/coredump-dumper-v<VERSION>.elf`, for example
`dist/coredump-dumper-v2.1.0.elf`.

Other targets:

```sh
make version     # print the current version
make ui          # rebuild and embed the web UI
make deploy      # build and upload to PS5_HOST:PS5_PORT
make host-test   # host-side smoke tests with kernel stubs
make format      # apply .clang-format
make clean
```

Tagging a release as `v<VERSION>` builds and publishes the payload through
GitHub Actions.

## License

MIT. See [`LICENSE`](LICENSE).
