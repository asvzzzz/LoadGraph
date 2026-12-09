# LoadGraph

Real-time system resource monitor tailored for visual oversight of local LLM workloads. Windows 7 SP1/8.1/10/11 + Linux (Ubuntu 22.04 / Linux Mint). One graph per metric, single window, no tabs, no scrollbar.

[Версия на русском языке](README_rus.md)

**Version:** 1.0.2

## Download

Pre-built binaries are attached to every [GitHub release](https://github.com/asvzzzz/LoadGraph/releases): a Windows x64 zip holding the GUI and the console build (no installation required) and a `.deb` for Debian/Ubuntu. GitHub is the only distribution point: extract the archive and run `LoadGraphGUI.exe` - the console build is `LoadGraphTTY.exe`. The binary is self-contained: the C runtime is linked statically, so *no* "Visual C++ Redistributable" has to be installed and nothing is copied next to the executable. Place a WinRing0-compatible `.sys` file next to the executable for CPU temperature and fan RPM monitoring (see [Driver](#driver)).

> **Windows 7 note:** the x64 build runs on Windows 7 SP1 and later. Windows 7 RTM (no service pack) is not supported, and the console version (`LoadGraphTTY`) relies on ANSI escape sequences that the Windows 7 console does not understand - use the GUI there.

## Why this exists

Standard GPU monitoring tools fall short when you need to watch multiple cards at once — exactly the situation when running local LLMs:

| Tool | Problem |
|---|---|
| **Windows Task Manager** | Shows only the first GPU. The second card shows incorrect GPU Load value.|
| **NVIDIA App** | Separate tab per GPU. You have to switch views to see the other card. Simultaneous multi-GPU view is impossible. |
| **nvidia-smi** | Console text. Fine for scripts, useless for visual monitoring of LLM inference. |
| **HWInfo / MSI Afterburner** | Heavy utilities full of noise. Afterburner overlay covers your LLM window. |

LoadGraph solves this: **all metrics for all GPUs are visible at once in a single window**, alongside CPU and RAM. Full picture, no switching.

## What it shows

- **Header** — CPU model name on the left, system uptime on the right (the web dashboard uses the same header)
- **CPU Load (%)** — overall processor utilization (`/proc/stat` delta-method on Linux, PDH `\\Processor(_Total)\\% Processor Time` on Windows)
- **RAM Usage (GB)** — used memory with adaptive Y-axis
- **GPU Load (%)** — per-GPU utilization (one section per detected NVIDIA or AMD GPU, titled with the card name; each section contains Load, VRAM, Temperature, Fan, Freq, Mem Freq and Power graphs). NVIDIA titles carry the CUDA device index in parentheses - `(CUDA0)`, `(CUDA1)` - the same numbering LM Studio / llama.cpp shows; it is read from the CUDA driver (nvcuda.dll / libcuda.so.1, shipped with the graphics driver, no toolkit needed) because the CUDA enumeration order is not the PCI order
- **VRAM (GB)** — video memory used on each card
- **Temperature (°C)** — GPU temperature; CPU temperature on Windows via MSR (IA32_THERM_STATUS 0x19C, per-family Tjmax: 84 for Haswell-E/EP, 85 for Broadwell-EP, 100 for Skylake and newer); red alarm line above 80°C
- **Fan (RPM / %)** — GPU and CPU fan in RPM; the GPU fan falls back to percent only when the driver reports no tachometer value (NVIDIA drivers older than NVML 12.4 / R550). The chart scale is the fan maximum reported by the card, otherwise a shared 0..3000 RPM range
- **GPU Freq / Mem Freq (MHz)** — current core and VRAM clock of each card (NVIDIA: NVML; AMD: ADL2 Overdrive6 on Windows, hwmon `freq1_input`/`freq2_input` on Linux; Intel: `gt_cur_freq_mhz` on Linux). The chart scale is the card's maximum clock when the driver reports one - NVIDIA via `nvmlDeviceGetMaxClockInfo` on both platforms, Intel core via `gt_max_freq_mhz` on Linux - so an idle flatline sits near the bottom and a boost spike is read against the full range of the silicon; where no maximum exists (AMD, Intel VRAM, the NVAPI fallback) the chart auto-scales to the observed data
- **GPU Power (W)** — per-card power draw (NVIDIA: NVML `nvmlDeviceGetPowerUsage`; AMD: ADL2 Overdrive6 on Windows, hwmon `power1_average` on Linux)
- **CPU Power (W)** — real RAPL counter on Linux, or LHM/OpenHardwareMonitor WMI sensor on Windows, or idle-floor estimate as last fallback
- **CPU Freq (MHz)** — effective CPU frequency. Windows: the PDH counter `Processor Information\% Processor Performance` - the percentage of the nominal clock, the same source Task Manager's speed readout comes from - multiplied by the nominal clock from WMI; no kernel driver and no elevation. Linux: the average of the per-core `cpu MHz` lines of `/proc/cpuinfo`. Inside a WSL2 guest the hypervisor presents a constant value there, so the chart is flat; where the counter does not exist the field stays N/A
- **Total Power (W)** — CPU + all GPUs summed; fixed 0..1000 W scale with 5 ticks
- **Uptime** — system boot time displayed as `YY:MM:DD HH:MI:SS` or `<N> s` for fresh boots
- **LLM section** — one line per detected local inference server (model, context fill, slots, tokens/s, GPU, VRAM) plus two strips: **Tokens/s** (summed over all servers) and **LLM GPU %** (the busiest adapter those servers' processes use, and never below the GPU percentage any row shows). See [Local LLM Monitor](#local-llm-monitor)

## Local LLM Monitor

LoadGraph finds the inference servers running on this machine and shows what *they* report about themselves: which model is loaded, how full the context window is, how many parallel slots are busy, tokens/s for generation and for prompt processing, and the GPU/VRAM their process tree charges.

Everything is read with **read-only HTTP `GET` requests to `127.0.0.1`**. Nothing is sent to a remote host, no inference or management endpoint is ever called (no `POST`, no model load/unload, no config write), and the answer bodies are capped at 256 KiB. The collector runs in its own thread with a `300 ms` connect and `400 ms` I/O timeout per request, so a hung server cannot stall the UI.

### What is detected

| Vendor | Recognized by | What it yields |
|---|---|---|
| llama.cpp (`llama-server`) | `GET /props` containing `model_path` / `default_generation_settings` | model, `n_ctx`, total slots, slots busy (`GET /slots`), throughput (`GET /metrics`, needs the server started with `--metrics`) |
| Unsloth Studio | the same llama.cpp surface, tagged `"build_info":"unsloth-studio/<version>"` | as above; the row keeps the vendor name |
| Ollama | `GET /api/ps` containing `"models"` | loaded models and their context only - Ollama publishes no throughput |
| LM Studio | `GET /api/v1/models` (0.3.x, `loaded_instances`), older builds `GET /api/v0/models` (`"state":"loaded"`) | loaded model, `context_length`, `config.parallel` as the slot total; no throughput |
| Strata | `GET /v1/models` containing `"owned_by":"strata"`, live data from `GET /api/monitor` | model, context window (the monitor's `maxTokens` when the host loaded the model itself, otherwise the model's own `context_length` - the monitor starts that field at a built-in 32768 and keeps it for an engine it did not start), `outputTps` / `promptTps`, engine phase |

A port classified on an earlier sweep is probed at **its own vendor endpoint first**. That is not cosmetic: several products log every unknown path as an error in their own output (LM Studio answers any path with HTTP 200 plus `[ERROR] Unexpected endpoint or method`), and a full chain every 3 s would bury their logs. The hint is dropped as soon as the vendor stops recognizing itself on that endpoint, so a replaced server is reclassified on the next sweep.

Cadence, per port: the full probe chain runs every **3 s** for a server that answers and every **30 s** for a silent one; a **1 s** pass refreshes only the throughput; the listening process (and its descendants) is resolved every **5 s** on Windows and **60 s** on Linux; the auto-discovered port list is re-enumerated every **10 s** and vendor keys re-read every **30 s**. One sweep touches at most 32 ports.

### Reading a server line

The GUI statistics line, the console frame and the web card print the same fields in the same order, separated by ` | `:

```
strata @47831 | Qwen3.8-Flash-Next IQ3_S | ctx 176k/512k | gen 61.3, avg 8.2 t/s | prompt 54 t/s | GPU 12% | VRAM 40.7 GB
unsloth @8888 | Qwen2.5-Coder-3B-GGUF | ctx 8k | slots 0/4 | gen 20.0, avg 33.3 t/s | prompt idle | GPU 0% | VRAM 2.4 GB
lmstudio @1234 | model unloaded | tps not exposed | GPU 0% | VRAM 1.8 GB
```

| Field | Meaning |
|---|---|
| `kind @port` | vendor and the loopback port it answers on |
| model name | the loaded model; `model unloaded` when the vendor publishes loaded-model counts and says "none" (its engine is stopped - the UI port keeps answering) |
| `+N more` | how many additional models the server has loaded |
| `ctx used/total` | context fill / window size, in tokens with **1k = 1024** (`524288` prints as `512k`); the bare size when the server does not report the fill |
| `slots busy/total` | parallel slots (`llama.cpp` `-np`, LM Studio `config.parallel`); `?/N` when the total is known but the busy count is not published |
| `gen`, `avg` | generated tokens/s right now, and the mean of the readings in which this server actually generated **over the last 5 minutes of its generation** (the window is counted in generating samples, so it slides forward through the run and an idle period leaves it untouched). `avg` appears from the second sample of that window on. `gen measuring` while a request runs and no rate has been measured yet |
| `prompt` | prompt-processing tokens/s; `prompt idle` is a *measured* idle, not a missing value |
| `GPU`, `VRAM` | utilization and charged video memory of the server's process tree (see [Attribution](#attribution)) |

`N/A` (internally `-1`) means "this server does not publish that value", `0` means "published, and the value is zero". Nothing is ever estimated to fill a gap - a server without a throughput API simply has no `gen` field.

### Throughput: what the servers really publish

- **llama.cpp / Unsloth Studio** - `/metrics` is served only when the server was started with `--metrics`. Its gauges `llamacpp:predicted_tokens_seconds` and `prompt_tokens_seconds` (the vendor's "Average throughput" label) are per-completion averages and read `0` *while a request is running*: the numbers move only as a completion closes. The monitor therefore derives the throughput of its own poll window from the cumulative counters, which is the engine's own measurement, not an extrapolation:

  ```
  gen    = d(llamacpp:tokens_predicted_total)      / d(llamacpp:tokens_predicted_seconds_total)
  prompt = d(llamacpp:prompt_tokens_total)         / d(llamacpp:prompt_seconds_total)
  ```

  The denominator is measured generation time, so idle gaps do not drag the value down. The last measurement is held for 10 s (otherwise it would flash in a single one-second window), counters going backwards (a restarted server) reset the baseline, and the live `requests_processing` gauge marks the row as generating.
- **Strata** - `GET /api/monitor` publishes `outputTps` / `promptTps` for the engine the host supervises. For an engine started outside that host the fill is taken from the newest `requests[]` entry instead, and a finished entry keeps its numbers for 10 s. While such a request is running its entry carries no numbers at all (measured over the whole 16 s of a live generation: `state:"queued"`, `tokensIn`/`tokensOut`/`tps` null, `durationMs:0`, `phase` still `idle`), so `gen` shows the newest closed request's rate - the row says `measuring`, because there is no live counter to read - and `ctx used` is filled from the newest entry that does have numbers, which is what the host's own screen keeps showing too. The vendor's `tps` is decode-only: a 1800-token completion in 21.8 s wall time is published as 94 t/s, while tokens/wall-time is 82 t/s (prefill is outside its denominator). A host that serves the same API on two listeners (a UI proxy and the raw API port) produces one row, not two: rows sharing the vendor and the listening pid are collapsed.
- **Ollama / LM Studio** - no throughput endpoint exists; the rate stays `N/A` and the GPU column is the activity signal instead.

### Attribution

GPU utilization and VRAM per server are attributed to the **process tree of the listening socket owner** (an HTTP front process rarely loads the model itself: LM Studio spawns `llama-server`, Strata serves through `node.exe` and runs a separate engine), plus engine processes found by image path when they are started outside that tree.

- **Windows** - the WDDM performance counters Task Manager itself uses (`\GPU Engine(*)\Utilization Percentage`, `\GPU Process Memory(*)\Local Usage`), so attribution covers anything routed through the graphics kernel (D3D, Vulkan, CUDA on WDDM) even where NVML reports no per-process data. Utilization is kept per adapter and reported as the busiest engine of the busiest adapter, so a process never exceeds the 0..100 scale of the GPU charts.
- **Linux** - NVML process lists give the charged VRAM; the driver publishes no per-process utilization there, so `GPU` stays `N/A` rather than an estimate.

These numbers describe what the OS charges to the server's processes. A model resident in VRAM is attributed even when idle; a utilization figure is a lower bound for engine work that the driver accounts elsewhere.

### Configuration

```jsonc
{
  "llm_enabled": true,
  "llm_ports": "1234,8888",
  "llm_api_key": "8888:sk-unsloth-xxxx,1234:sk-lm-yyyy",
  "llm_auto": true
}
```

- **`llm_enabled`** (default `true`) - master switch for the whole monitor. Like `llm_auto`, it is read when the collector is created, so changing it needs an application restart. The three **View** menu items (**LLM Statistics**, **LLM Tokens/s**, **LLM GPU %**) only hide parts of the section - they do not stop the probing. With nothing answering on the probed ports the section is empty anyway.
- **`llm_ports`** - comma-separated ports to probe. The list is **additive**: it does not replace the built-in defaults `1234` (LM Studio), `8080/8081/9931` (llama.cpp), `11434` (Ollama), `5000/8000` (vLLM / text-generation-webui style). Manual entries are accepted until the probe list reaches 16 ports; auto-discovered listeners may grow it up to 32. Servers that pick a random port per run are covered by `llm_auto` rather than by editing this key.
- **`llm_api_key`** - the Bearer token for servers that demand one, sent only to `127.0.0.1`. Two forms: a single global token, or **port-scoped** `PORT:KEY` entries separated by commas. Port-scoped entries win on their own port and are the right choice when several protected vendors run at once: a global key would be presented to every server, and vendors that log rejected tokens fill their own output with it. Stored in plaintext like `http_pass` - protect the config file with user/profile permissions.
- **`llm_auto`** (default `true`) - two independent things. (1) *Ports*: every loopback `LISTEN` socket becomes a probe candidate (the port LoadGraph's own dashboard listens on is skipped), which is how a server on a dynamic port is found. (2) *Keys*: when no key is configured for a port, the token is read from the vendor's own state file - for Strata the public serving key from `~/.strata/data/state.json` (`apiKey`), mapped onto the ports whose listener runs from that vendor's install tree. Per-instance private keys are never read. If that file is missing or empty (measured on one machine: Strata left it at 0 bytes after a run, so its key existed only in the config of the client talking to it), the token is taken from a local OpenAI-compatible client config instead - `~/.config/opencode/opencode.json` or `.jsonc`, where every `baseURL` that names a probed loopback port is paired with the nearest `apiKey` in that file. The vendor's own file always wins, only the key value is read, and a `{env:NAME}` placeholder is not treated as a key. Unsloth Studio keeps its key hashed inside a locked SQLite, so it has to be supplied manually as `8888:sk-...`; its identity is still recognized without a key through the marker file `~/.unsloth/studio/studio-<port>-<pid>.pid`. An auth wall on a keyless port is retried immediately after the listener is identified, so a server on a fresh port appears within seconds rather than after the 30 s key cadence; a port that no key source can unlock is reported once in the log instead of staying invisible without explanation. Such a port is also not probed hard: the classification chain runs for two cycles, after which the port receives a single `GET /v1/models` every 30 s (the dead-port interval) instead of five requests every 5 s - vendors log refused requests, and LM Studio's llama.cpp backend, which listens on its own dynamic port and accepts nothing but `/health` without a key of its own, wrote about 60 `unauthorized: Invalid API Key` lines per minute into its own log otherwise. Any answer other than 401 (a different server on the port, a key that became known, a listener that stopped) brings the full chain back on the next cycle.

### Web dashboard, JSON and history

The web card mirrors the GUI line cell by cell, and adds two strips with their own labels: `Tokens/s 61.3 avg 7.9` and `LLM GPU 52%`. The average shown there (and in each row) counts only the samples in which the server generated: a mean over idle readings would answer "what share of the run was spent generating" and would decay as 1/seconds while nothing runs. Both averages look back over the last 5 minutes **of generation**: the per-server one is computed in the monitor and shipped to every surface as `avg_tok_s` / `avg_samples` (so the GUI, the TTY and the dashboard cannot show three different numbers), and the strip label keeps its own window of 300 generating samples (5 minutes at the 1 s tick). The window only takes generating samples, so a pause changes nothing in it and the number simply stays where the last run left it. Neither number is the mean of every model that was ever loaded in the run.

`GET /api/metrics` carries one object per server in the `llm` array:

```jsonc
{"kind":"strata","port":47831,"model":"Qwen3.8-Flash-Next IQ3_S","model_count":1,
 "gen_tok_s":61.3,"avg_tok_s":58.1,"avg_samples":42,"prompt_tok_s":54.0,
 "ctx":524288,"ctx_used":180224,
 "slots_busy":-1,"slots_total":-1,"generating":false,
 "pid":52480,"gpu_percent":12.4,"vram_bytes":43724005376,"proc":"...node.exe",
 "gpu_ad":{"luid_0x..._phys_0":12.4}}
```

Numeric fields use `-1` for N/A; `gpu_ad` (Windows only) holds the per-adapter utilization so the dashboard can merge several servers onto one card without exceeding 100 %. `avg_tok_s` and `avg_samples` are the monitor's mean of this server's generating readings over the last five minutes of its generation, and how many readings that window holds; the viewers print `avg` from the second reading on and keep the value through an idle period. The `loadgraph.jsonl` history written by both builds repeats the same block once per 5 s snapshot under `llm` with the short names `kind, port, model, models, gen, prompt, ctx, ctx_used, slots_busy, slots_total, pid, gpu, vram, proc` (the instantaneous `generating` flag is not part of the history).

## Screenshots

### Windows

![Windows](img/lgwin.png)

### Linux / WSL2

Works on native Linux and inside WSL2 thanks to the GPU-PV bridge (NVML exposed at `/usr/lib/wsl/lib/libnvidia-ml.so.1`). NVAPI is Windows-only; Linux uses NVML exclusively. AMD cards on Linux are read directly from the `amdgpu` driver — sysfs (`gpu_busy_percent`, `mem_info_vram_*`) and hwmon (`temp1_input`, `power1_average`, `fan1_input`, `freq1_input`) — without any external tools or ROCm libraries.

![Linux](img/lglin.png)

### Web Dashboard (HTTP Server)

Enable with `"http_enabled": true` in `loadgraph.cfg` or toggle at runtime via **File -> HTTP server (port N)** (`Ctrl+H`) in the GUI — the choice is saved to `loadgraph.cfg`:

- **`GET /`** — responsive HTML dashboard with live charts, mirrors the GUI layout. No dependencies — pure vanilla JS + Canvas.
- **`GET /api/metrics`** — JSON endpoint exposing all current metrics (CPU load/temp/power, RAM, per-GPU stats, storage, and the `llm` array of detected local inference servers - see [Local LLM Monitor](#local-llm-monitor)).
- **`GET /favicon.ico`** — embedded favicon.

All endpoints are protected with **HTTP Basic auth**. Login and password live in `loadgraph.cfg` as `"http_user": "load"` and `"http_pass": "graph"` (defaults `load` / `graph`). The browser prompts for credentials on the first visit; set `"http_auth": false` (or `"http_user": ""`) to serve the dashboard without a login. Credentials are captured when the server starts, so after editing them restart the server (`Ctrl+H` toggle or app restart). The password is stored in plaintext in the config file - protect it with user/profile permissions.

By default the server listens on **every interface** (`0.0.0.0`), so the dashboard is also reachable from other machines on the network, where the plain HTTP login can be probed. Narrow it with `"http_bind"`: `"localhost"` (or `"loopback"`) binds `127.0.0.1` on this machine only, `"all"` binds every interface (the default), a concrete address such as `"192.168.50.240"` binds one of them. The actual mode is printed at startup: `HTTP: dashboard on http://0.0.0.0:9115 (all interfaces)`.

A request whose `Host` header names a DNS domain (dotted name) instead of an IP address or `localhost` is answered with `403`. That blocks DNS rebinding, where a remote page points its own domain at your `127.0.0.1` and reads `/api/metrics` as same origin. IP literals, `localhost` and single-label network names (`nas-box`) are allowed. If you serve the dashboard under your own domain, list it in `"http_hosts"` (comma separated, case-insensitive, e.g. `"monitor.example.com"`); a single `"*"` accepts any `Host` (not recommended). Every response carries `X-Content-Type-Options: nosniff`, `Cache-Control: no-store`, `X-Frame-Options: DENY`, `Referrer-Policy: no-referrer` and a `Content-Security-Policy` that lets the page run only its own inline scripts/styles and talk to its own origin.

**Invalid requests only** are recorded in a separate access log `loadgraph_http.log` (same per-user directory): connections that sent no request bytes (port scanners), `401` auth failures and `404` unknown paths. The file is created lazily on the first logged event and is never truncated - app restarts append to it. Each line carries the client `IP:port`, method, path, status code and the raw request text on one line (control bytes escaped, length-capped, the `Authorization` header masked as `***`). Valid responses - including the dashboard's per-second `/api/metrics` polls - are never logged, so in normal use the file is not even created. The log is rate limited to 25 lines per second (skipped events are marked with `=== N more events suppressed in the previous second ===`) and capped at 1 MiB on disk - past that the file is restarted with the marker `=== log exceeded 1024 KiB: older entries discarded ===`, so flooding the port cannot fill the disk. Disable it with `"http_log": false`.

Works on both Windows and Linux. The dashboard auto-refreshes every second via polling.

![Web Dashboard](img/loadgraph_http.png)

## Console Application (LoadGraphTTY)

A terminal-only monitoring tool — zero wxWidgets dependency, runs in any UTF-8-capable terminal.

```
LoadGraphTTY [-port N]
  -port N   Start built-in HTTP server on port N (serves the web dashboard)
  -h        Show help
```

Features:

- **HTop-like layout** — CPU Load and RAM Usage with horizontal progress bars (width scales with the console, 20..60 cells)
- **Per-GPU metrics** — Load, Temperature (color-coded: green/yellow/red), VRAM, Fan, Power
- **Colored output** — reads colors from `loadgraph.cfg`; Windows uses WinAPI console colors, Linux uses ANSI escape sequences
- **UTF-8 progress bars** — `█` block characters for the filled part, plain spaces for the empty part, on both platforms
- **Optional HTTP server** — pass `-port 9115` to serve the web dashboard alongside the TTY display
- **LLM server blocks** — one block per detected local inference server: a `Gen` progress bar with `gen, avg t/s` (or `measuring` / the reason for N/A), then `Prompt`, `Ctx`, `Slots`, `Model` and a `GPU` bar with charged VRAM. The bar scales to the fastest rate seen in the run, so a 5 tok/s and a 200 tok/s model both read sensibly. See [Local LLM Monitor](#local-llm-monitor)
- **File logging** — writes `loadgraph.jsonl` snapshots to the config directory when `"log_file": true` in config (one snapshot every 5 s; the file is appended rather than rewritten, and is rotated to `loadgraph.jsonl.1` once it passes 64 MiB, roughly three days of snapshots, so "was it faster before?" stays answerable across restarts); the same writer runs in the GUI build too. In the GPU objects `load` is `-1` when the driver does not report the utilization, and the descriptive `type` field is then `unknown` instead of `idle` - an unmeasured card is never booked as an idle one. Each GPU object also carries `clk` and `memclk` - the current core and VRAM clock in MHz, `-1` when no driver reports them. Without the clock, a card that is waiting for the bus or for another GPU looks exactly like a card that is idle: same low power, same low utilization, and only the frequency shows which of the two it is

### Screenshots

#### Linux / WSL2

![LoadGraphTTY Linux](img/lgttylin.png)

#### Windows

![LoadGraphTTY Windows](img/lgttywin.png)

## Requirements

### Windows

- Visual Studio 2022 (MSVC) — required on Windows (SEH extensions and MSVC-style compiler flags are used; MinGW is not supported)
- wxWidgets 3.2 static build linked against the static CRT (`C:/wxWidgets`, built into `build_static_mt`, see [Building](#building)). Override with: `-DWX_WIN_BUILD_DIR=<lib dir>` and `-DWX_CONFIG_PATH=<root>`
- NVIDIA driver (for NVIDIA GPU metrics; CPU/RAM work without a GPU)
- AMD GPU metrics need the AMD display driver installed (Adrenalin or legacy Catalyst) — `atiadlxx.dll` / `atiadlxy.dll` is loaded dynamically, no extra setup. If ADL cannot enumerate the adapter, a DXGI fallback still reports the model name and VRAM (see [Known limitations](#known-limitations))
- Intel GPU metrics need the Intel display driver installed: it ships the IGCL user-mode library (`ControlLib.dll`), which is loaded dynamically like NVAPI/ADL. No SDK and no elevation; the telemetry part of IGCL runs on the Level Zero runtime that the same driver installs (see [Known limitations](#known-limitations))
- **CPU temperature** (and the opt-in Super I/O fan probe) requires one of:
  - A WinRing0-compatible kernel driver (`.sys`) placed next to the executable — not included, see [Driver](#driver) below
  - Or direct `rdmsr` access (works on some systems where HVCI / Memory Integrity is off and the CPU does not block user-mode MSR reads)

### Linux

- gcc 13+ or clang
- wxWidgets 3.2: `sudo apt install libwxgtk3.2-dev` (or set `$WX_CONFIG`, or point `$WXSTATIC_ROOT` at your own static build — see [Building](#building))
- NVIDIA driver + `libnvidia-ml` for GPU metrics (`nvidia-smi` must work)
- WSL2: GPU-PV bridge exposes NVML automatically, no extra setup needed
- AMD GPU: `amdgpu` driver must expose the card in `/sys/class/drm` (native Linux with the card visible; plain WSL2 does not expose AMD cards unless GPU partitioning/passthrough is configured). Model names of cards bound to the legacy `radeon` driver are read from the distro `pci.ids` database (`/usr/share/misc/pci.ids` from `pciutils`, or `/usr/share/hwdata/pci.ids` from `hwdata`)

- Intel GPU metrics on Linux read the `i915`/`xe` driver through sysfs/hwmon, the driver PMU and the DRM memory-region query, no vendor library. Which of those exist depends on the kernel *and* on whether the card is discrete or integrated: `i915_hwmon.c` returns immediately for an iGPU (`if (!IS_DGFX(i915)) return;`), so an integrated Intel GPU has no temperature, fan, power limit or energy counter in sysfs at all (measured on an Alder Lake UHD 730 with kernel 6.8: `hwmon devices=0`); for a discrete Arc the hwmon files appeared over time (`power1_max`/`energy1_input` in 6.2, `fan1_input` in 6.12, `temp1_input` in 6.14). The GPU clock of an iGPU comes from `gt_cur_freq_mhz`, which is there. Intel utilization exists only in the driver PMU, which the kernel restricts with `perf_event_paranoid` (4 by default on Ubuntu 24.04 / Mint 22; even at 2 a CPU-wide counter is refused to an unprivileged process): **LoadGraph never asks for elevated rights, so in a normal run the Intel utilization is reported as N/A** while the other Intel metrics still work; a deployment that wants the number has to grant `CAP_PERFMON` to the process outside the application, which is entirely optional. When the counters are reachable, both drivers are covered - i915 through its `<engine>-busy` nanosecond counters, xe through the `engine-active-ticks` / `engine-total-ticks` pair of one engine (that PMU only exists from kernel v6.15). VRAM needs read access to the card's `/dev/dri/renderDN` node, and the xe usage number is only accounted for a `CAP_PERFMON` client. Plain WSL2 has no Intel GPU at all (see [Known limitations](#known-limitations))

## Driver

CPU temperature on Windows is read from IA32_THERM_STATUS (MSR 0x19C), and the opt-in Super I/O fan tachometer is read through the same driver's port I/O. Both require a kernel-mode driver because user-mode `rdmsr` and direct port access are blocked by default on modern systems.

### Shipping the driver

**The driver itself is intentionally not shipped with this project.** Drivers of the WinRing0 kind (`WinRing0x64.sys`, `inpoutx64.sys`, `hwinterfacex64.sys`) are flagged as malware / riskware ("vulnerable driver") by many antivirus products, so no `.sys` file is included in this repository or in the downloadable archive, and antivirus detections of these files are a known blanket reaction to that driver class rather than a sign of anything malicious in LoadGraph. A legitimate copy can be taken from RealTemp and similar hardware-monitoring utilities: RealTemp, HWiNFO, Open Hardware Monitor and LibreHardwareMonitor all ship a WinRing0-compatible driver. If one of them is already installed, LoadGraph reuses its running service and no file is needed at all.

Otherwise place a WinRing0-compatible `.sys` file next to the executable before distribution. Supported names (checked in order):

```
hwinterfacex64.sys
inpoutx64.sys
WinRing0x64.sys
```

The app will also detect any of three already-registered well-known services and reuse them without needing the `.sys` file: `WinRing0_1_2_0` (RealTemp / LibreHardwareMonitor), `hwinterfacex64`, or `inpoutx64`.

### Installing the driver via UAC

When no backend is available but a `.sys` file is present, LoadGraph shows a one-time prompt:

> "Install kernel driver for CPU temperature monitoring?"

Accepting the prompt elevates the process via `ShellExecute(runas)`, runs the built-in helper (`--install-driver`), which registers and starts the service — leaving it installed. With the current `SERVICE_DEMAND_START` type the service survives within the current session without further UAC prompts, but the first launch after a reboot will require elevation again. Set the service to `AUTO_START` if you want it to load automatically at boot. Declining or cancelling falls back gracefully to WMI / N/A for temperature.

> **Note:** WinRing0 is on Microsoft's Vulnerable Driver Blocklist. Windows Defender may delete the `.sys` file automatically. If this happens, add an exclusion for the LoadGraph executable directory in Windows Security → Virus & threat protection → Manage settings → Exclusions. This is the same workaround used by RealTemp and HWiNFO communities.

### Direct rdmsr fallback

On systems where HVCI / Memory Integrity is disabled and the CPU does not block user-mode MSR access, LoadGraph falls back to `__readmsr()` without any driver. Temperature will show correctly even in this case. If the intrinsic raises an exception (privilege violation), the app silently falls back to WMI.

## Building

### Windows (MSVC)

LoadGraph links the C runtime statically (`/MT`), so **every** static library it links
must be built with the static CRT as well - including wxWidgets. Mixing `/MT` objects
with `/MD`-built libraries would embed a second CRT in the process (two heaps, two
locale states) and would re-introduce the `VCRUNTIME140.dll` dependency. Build the wx
libraries once like this:

```powershell
cmake -S C:\wxWidgets -B C:\wxWidgets\build_static_mt -G "Visual Studio 17 2022" -A x64 `
      -DBUILD_SHARED_LIBS=OFF -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded
cmake --build C:\wxWidgets\build_static_mt --config Release `
      --target wxbase wxcore wxpng wxjpeg wxtiff wxzlib wxregex
```

Then build the application:

```powershell
cd build
cmake .. -G "Visual Studio 17 2022" -A x64
cmake --build . --config Release
.\bin\Release\LoadGraphGUI.exe
```

`CMakeLists.txt` picks the libraries up from `C:\wxWidgets\build_static_mt\lib\vc_x64_lib`
(`-DWX_WIN_BUILD_DIR=<dir>` and `-DWX_CONFIG_PATH=<root>` override that) and stops with a
message telling you to run the commands above if they are missing. Only `Release` is
supported for the GUI: a `Debug` build needs the debug wx libraries
(`wxmsw32ud_core.lib` etc.), which the commands above do not produce.

The Windows targets pin `_WIN32_WINNT=0x0601` and link with `/SUBSYSTEM:WINDOWS,6.01` /
`/SUBSYSTEM:CONSOLE,6.01`, so the SDK headers reject any API newer than Windows 7 and the
PE header declares Windows 7 as the minimum OS.

### Linux

```bash
mkdir -p build_linux && cd build_linux
cmake ..
make -j$(nproc)
./bin/LoadGraphGUI
```

Override wx-config path:

```bash
WX_CONFIG=/opt/wx/3.2/bin/wx-config cmake ..
```

Use a self-built static wxWidgets instead (this is what the WSL2 setup does, because
the Ubuntu `libwxgtk3.0-1` package is built without `wxUSE_GRAPHICS_CONTEXT` and
`graph_panel.cpp` cannot compile against it). `WXSTATIC_ROOT` is read from the
environment and must point at a directory holding `include/`, `include/gtk3-unicode-static-3.2/`
and the `libwx_*-3.2.a` archives:

```bash
WXSTATIC_ROOT=$HOME/wxstatic cmake ..
```

`WXSTATIC_ROOT` wins over `wx-config`, and setting it clears any stale
`WX_CONFIG_EXECUTABLE` entry left in the CMake cache — without that, re-running
`cmake` after a `CMakeLists.txt` edit would silently switch the build back to the
system wx headers.

### Debian/Ubuntu package

The `debian/` directory packages the Linux build with debhelper 13 and
`dpkg-buildpackage`. Build dependencies are the ones named in
`debian/control`, all of them verified on Ubuntu 24.04 (noble):

```bash
sudo apt install debhelper cmake g++ make libwxgtk3.2-dev
dpkg-buildpackage -us -uc -b           # -> ../loadgraph_<version>_amd64.deb
sudo apt install ../loadgraph_*_amd64.deb
```

`dpkg-buildpackage -us -uc -b` builds the binary package only, which is what a
git clone supports. A source package (`-S`) additionally needs an
`loadgraph_1.0.2.orig.tar.gz` next to the tree, built from the same upstream
content without `debian/`; `dpkg-source` refuses to invent one.

The package installs what the CMake install rules install:
```
/usr/bin/LoadGraphGUI      the wxWidgets window
/usr/bin/LoadGraphTTY      the console dashboard
/usr/bin/loadgraph         -> LoadGraphGUI  (Debian Policy 10.4: lower-case names)
/usr/bin/loadgraph-tty     -> LoadGraphTTY
/usr/share/applications/loadgraph.desktop    the menu entry
/usr/share/icons/hicolor/256x256/apps/loadgraph.png
/usr/share/man/man1/loadgraph.1.gz, loadgraph-tty.1.gz
```

`src/loadgraph.png` is not separate artwork: it is the PNG payload already
embedded inside `src/loadgraph.ico`, extracted unchanged.

The `Depends` line is computed by `dpkg-shlibdeps` from the libraries the
binaries really link. Measured on noble:

```
libc6 (>= 2.38), libgcc-s1 (>= 3.3.1), libstdc++6 (>= 13.1),
libwxbase3.2-1t64 (>= 3.2.4+dfsg), libwxgtk3.2-1t64 (>= 3.2.4+dfsg)
```

No GPU vendor package appears in it and none is pulled in: NVML, ADL, IGCL and
libcuda are loaded with `dlopen()` at run time, which `objdump -p` confirms -
`libnvidia-ml` is not in the `NEEDED` list of either binary. The same package
therefore installs on an Intel-only or AMD-only machine; the metrics of the
vendors that are absent simply stay `N/A`.

`debian/rules` passes `-DCMAKE_BUILD_TYPE=Release` explicitly: the project sets
no default build type and debhelper leaves the variable empty, while the
`< 1%` CPU overhead of the 1000 ms poll interval is a property of the Release
build.

Verified on Linux Mint 22 (Ubuntu 24.04 noble base, amd64, kernel 6.8): the
build, `lintian` with no findings on the binary package and no errors on the
source package, `sudo apt install ./loadgraph_*.deb` with the
dependencies resolved from the archive, and both installed binaries running.

## Configuration

All settings are stored in a single `loadgraph.cfg` JSON file, in the same per-user directory on both platforms (created on the first run):

- **Windows**: `%USERPROFILE%\.config\loadgraph\loadgraph.cfg`
- **Linux**: `$XDG_CONFIG_HOME/loadgraph/loadgraph.cfg` (defaults to `~/.config/loadgraph/loadgraph.cfg`)

The file is plain JSON in UTF-8. A leading byte order mark is skipped (and mentioned in the log) rather than treated as a parse error: an editor that saves "UTF-8 with BOM", which several Windows editors do by default, used to make an otherwise valid file unreadable, and the application then ran on built-in defaults - no HTTP server, no fan probe, no colors - having lost every setting at once. What the application writes is strict JSON - no trailing comma and no comments - so `jq`, `python -m json.tool` and editor schema checks accept the file it saves; its own reader also tolerates a trailing comma in a hand-edited file.

`loadgraph.log` (GUI), `loadgraph_tty.log` (console build) and `loadgraph.jsonl` (written by both the GUI and the console build when `"log_file": true`) are written to that same directory — nothing is placed next to the executable. The two text logs are separate files because the logger recreates the file it opens, and the GUI and the console build may run at the same time. Everything the GPU monitors report about a driver - device detection, what the kernel really exposes (`Intel diag:` blocks), permission denials - goes only to the text log, so the console build has one too. The two text logs are recreated on every start: the previous run's contents are discarded. The `loadgraph.jsonl` history is not - it is appended across runs and rotated to `loadgraph.jsonl.1` past 64 MiB, so a restart never erases the measurements a comparison needs. When the HTTP server runs with `"http_log": true`, `loadgraph_http.log` (access log: client IPs, invalid request texts) is written there too.

```jsonc
{
  "http_port": 9115,
  "http_enabled": false,
  "http_bind": "all",
  "http_hosts": "",
  "http_user": "load",
  "http_pass": "graph",
  "http_auth": true,
  "http_log": true,
  // Local LLM monitor - see [Local LLM Monitor](#local-llm-monitor)
  "llm_enabled": true,
  "llm_ports": "",
  "llm_api_key": "",
  "llm_auto": true,
  "log_file": false,
  "superio_fan": false,
  "superio_fan_channel": 0,
  "superio_warn_ok": false,
  // Window position and size — (0,0,0,0 = let OS decide)
  "window_x": 100,
  "window_y": 100,
  "window_w": 640,
  "window_h": 720,
  "colors": {
    "cpu_load": "76B900", "cpu_temp": "00bcd4", "cpu_power": "ffc107",
    "cpu_freq": "e040fb",
    "ram": "AEB4E1", "gpu_load": "e91e63", "gpu_temp": "00bcd4",
    "gpu_vram": "AEB4E1", "gpu_fan": "3154E1", "gpu_freq": "ab47bc",
    "gpu_memfreq": "009688", "gpu_power": "ffc107",
    "total_power": "ff5722", "llm": "03a9f4"
  },
  "backgrounds": {
    "page": "1a1a2e", "section": "16213e", "chart": "0f3460"
  },
  // View menu visibility state (persisted across sessions)
  "view_menu": { "cpu_load": true, "ram": true, "gpu_temp": false,
                 "llm_text": true, "llm": true, "llm_gpu": true, ... }
}
```

`http_bind` picks the interface the dashboard listens on: `"all"` (default) binds every
interface, `"localhost"` / `"loopback"` binds `127.0.0.1` only, a concrete value such as
`"192.168.50.240"` binds that address. It is read when the server starts, so change it with
the **File -> HTTP server** toggle or an app restart; the effective address is printed on the
console at startup.

`http_hosts` lists the domain names the `Host` header guard additionally accepts, comma
separated and case-insensitive (e.g. `"jxjxj.ru"`). Without it, requests carrying a dotted
domain name get `403 Invalid Host header`. Read when the server starts.

`superio_fan` (Windows only) turns on the direct Super I/O tachometer read described in
the limitations section; the same switch is available at runtime under **View -> CPU Fan
via Super I/O**, which also persists the value. `superio_warn_ok` records that the one-time
warning about direct port access has been confirmed, so the dialog is never repeated. On
Linux the CPU fan always comes from `/sys/class/hwmon` and neither key has any effect.

`superio_fan_channel` (Windows only) pins which tachometer of the monitor chip drives the
CPU fan row: `0` (default) takes the first channel that reports a running fan and keeps it
locked while the probe runs; `1..7` forces `FAN1..FAN7` (registers `0x4C0..0x4CE`). With
AIO / water cooling the radiator fans are often driven by their own controller and their
tachs never reach the board, so the automatically picked channel is then a pump or chassis
tach. The `loadgraph.log` transition lines (`Super I/O fanN: X -> Y RPM`) name every
channel that reacts while you touch a fan or load the CPU - run `tools/identify_fans.ps1`
(it starts the GUI and streams those lines with timestamps for a few minutes), unplug one
connector at a time, see which fanN drops, then pin it here.

The `llm_*` keys configure the local inference server monitor in full detail in
[Local LLM Monitor](#local-llm-monitor); the short version: `llm_enabled` switches
the section off entirely, `llm_ports` **adds** ports to the built-in default list
(it does not replace it), `llm_api_key` holds the Bearer token(s) a server demands
as `PORT:KEY` pairs or one global value, and `llm_auto` enables discovery of every
loopback listener plus reading a key either from that vendor's own state file or,
when the vendor keeps none readable, from the local client config that addresses
the port.
Port-scoped entries are strongly preferred when more than one protected server
runs: a global token is offered to every listener, and vendors log rejected
tokens. Like `http_pass`, tokens are stored in plaintext - protect the config
directory with user/profile permissions. Requests carry the token only over
`127.0.0.1`, never to a remote address.

The three LLM rows of the View menu persist under the keys `llm_text`
(the statistics line), `llm` (Tokens/s strip) and `llm_gpu` (LLM GPU strip); the
`llm` entry of `colors` sets their shared color.

## Architecture

```
src/
  main.cpp                  # entry point, platform guards, SIGSEGV handler (Linux),
                            # --install-driver elevated helper mode, crash.log placement
  app_signals.{h,cpp}       # POSIX shutdown-request bridge: the signal handler only records
                            #   SIGINT/SIGTERM/SIGHUP, the GUI thread turns it into a normal
                            #   window close so the regular cleanup path runs
  console_app.cpp           # LoadGraphTTY - htop-like terminal UI + optional HTTP server
  main_frame.{h,cpp}        # window: header + proportionally stretched graph rows, View menu
                            #   toggles, the LLM statistics line and the two LLM strips, window
                            #   height kept in step with the content
  graph_panel.{h,cpp}       # custom wxPanel, rendering via wxGraphicsContext; the header
                            #   readout can carry a dim extra value (the LLM Tokens/s average)
  platform.h                # PLATFORM_WINDOWS / PLATFORM_LINUX, ReadFileToString, mkdir -p helper
  icon.rc, loadgraph.ico, ico_favicon.h  # application icon and the embedded dashboard favicon

src/lib_config/
  app_config.{h,cpp}        # AppConfig struct + JSON parser/emitter for loadgraph.cfg
  color_utils.{h,cpp}       # hex color helpers shared by the UI and the console

src/lib_sensors/
  metrics_collector.{h,cpp} # base class: poll thread, 1000 ms interval, condition_variable stop
  cpu_monitor.{h,cpp}       # Windows - PDH load, WMI thermal probe, MSR driver init,
                            #           LHM/WMI power sensor, Super I/O (NCT679x) fan probe
  cpu_monitor_linux.cpp     # Linux - /proc/stat (delta-method), /sys/class/thermal,
                            #           RAPL power, hwmon CPU fan
  ram_monitor.{h,cpp}       # Windows - GlobalMemoryStatusEx
  ram_monitor_linux.cpp     # Linux - /proc/meminfo
  gpu_monitor.{h,cpp}       # Windows - NVML primary + NVAPI fallback (GetDynamicPstates)
  gpu_monitor_linux.cpp     # Linux - dlopen libnvidia-ml.so.1 (real symbol names)
  gpu_proc_monitor.{h,cpp}  # per-process GPU attribution: PDH "GPU Engine" /
                            #           "GPU Process Memory" on Windows, NVML process
                            #           lists on Linux
  llm_monitor.{h,cpp}       # the local LLM server monitor: loopback probe chain, vendor
                            #   classification, Prometheus counter windows, auth key and
                            #   auto-port discovery, per-server GPU/VRAM attribution
  metrics_api.{h,cpp}       # the bridge every viewer reads: snapshot structs (LlmData and
                            #   friends) copied out under the collector's mutex
  storage_monitor.{h,cpp}   # disk inventory (name and interface only) plus an estimated
                            #   power draw per device class, used for the Total Power sum
                            #   and emitted as the "storage" array of /api/metrics; it
                            #   opens no disk handle and sends no IOCTL, so a disk the
                            #   power plan has parked stays parked
  msr_sensor.{h,cpp}        # MSR temperature reader: Tjmax decode, EnsureDriver prompt
  power_table.{h,cpp}       # static TDP table for Intel/AMD CPUs and NVIDIA GPUs (substring)
  amd_monitor.{h,cpp}       # AMD GPU - ADL2 (dynamic atiadlxx.dll) + DXGI VRAM on Windows,
                            #           amdgpu sysfs/hwmon on Linux
  intel_monitor.{h,cpp}     # Intel GPU - IGCL (dynamic ControlLib.dll) + DXGI VRAM on
                            #           Windows, i915/xe hwmon + driver PMU + DRM memory
                            #           query on Linux
  igcl_min.h                # hand-written IGCL declarations (ABI pinned by asserts)
  drm_min.h                 # hand-written i915/xe DRM query declarations (ABI pinned by asserts)
  ring0_msr.{h,cpp}         # WinRing0 DLL / kernel driver back-end, UAC elevation helpers,
                            #           byte port I/O

src/lib_http/
  http_server.{h,cpp}       # cross-platform HTTP server, Basic auth, Host guard, access log
  dashboard_html.{h,cpp}    # the dashboard page: layout, CSS and the vanilla-JS updater

src/lib_logger/
  logger.{h,cpp}            # loadgraph.log (GUI) / loadgraph_tty.log (console) in the
                            #           config directory, recreated on each start
  jsonl_log.{h,cpp}         # loadgraph.jsonl 5 s metric snapshots (GUI and TTY)

src/lib_theme/
  theme.{h,cpp}             # Windows - Registry AppsUseLightTheme, dark palette cache
  theme_linux.cpp           # Linux - GTK_THEME, XDG_CURRENT_DESKTOP, gsettings 30 s cache
  console_colors.{h,cpp}    # LoadGraphTTY palette from the config colors
```

### Key design decisions

- **MetricsCollector** uses a `condition_variable` for stop — thread exits in milliseconds, not seconds.
- **SEH protection** around `rdmsr` and WMI calls prevents crashes on systems where these APIs misbehave.
- **Single config file**: window position/size, view menu state, colors, HTTP settings — all in one `loadgraph.cfg`. No separate files.
- **Driver lifecycle**: `Open()` tries DLL first, then kernel device, then known service, then registers from `.sys`. `Close()` does *not* stop or delete services — the driver stays installed across runs (the DEMAND_START service survives without requiring reinstall; the driver itself is loaded on first use).
- **UAC elevation** is one-shot: the helper process installs/starts the service and exits; subsequent non-elevated launches reuse the running service.
- **GPU TDP table** matches by substring with longer patterns first (e.g. `"RTX A4000"` before `"A40"`) to avoid shadowing.
- **LlmMonitor derives from MetricsCollector** but keeps its own per-port TTLs: the full probe chain runs every 3 s, while a 1 s pass refreshes only the throughput of already classified servers. Rows are published as soon as their port answers, so a server shows up in ~5 s instead of waiting for a full sweep.
- **Sticky vendor classification** - a port already identified is probed at its own endpoint only. Foreign probes are not free: LM Studio (and others) log every unknown path as an error in the user's own output, and a rejected token is logged too.
- **No number is ever invented** - `-1` means the server does not publish the value, `0` means it published zero, `?` means the total is known while the busy side is not. Throughput is a ratio of the engine's own counters, never an extrapolation over wall time.
- **Bounded work per sweep** - per-request timeouts (300 ms connect / 400 ms I/O), 256 KiB body cap, at most 32 ports, keys and port lists refreshed on their own cadence, so the monitor stays far below 1 % CPU while polling once a second.

## Known limitations

- **AMD GPU (Windows)** — metrics come from ADL2 (`atiadlxx.dll` / `atiadlxy.dll`, loaded dynamically): load and clocks from `ADL2_Overdrive6_CurrentStatus_Get` with `ADL2_Overdrive5_CurrentActivity_Get` as fallback, temperature (OD6 then OD5), fan (percent plus RPM, the RPM value taking precedence in the UI, with `ADL2_Overdrive5_FanSpeedInfo_Get` also supplying the card's `iMaxRPM` chart scale) and VRAM size (`ADL2_Adapter_MemoryInfo2_Get`); VRAM usage always comes from DXGI `IDXGIAdapter3::QueryVideoMemoryInfo`, which is also the only VRAM source when ADL exposes no memory info. Power comes from `ADL2_Overdrive6_CurrentPower_Get` and stays N/A on drivers that do not implement it - typical for legacy Catalyst and pre-GCN cards. ADL exposes no power-limit value in watts, so the AMD power limit is always N/A on Windows. One physical card is listed once even though ADL reports a separate record per display output (an 8-output R9 280 yields 8 records with the same PCI bus/device/function). When ADL cannot enumerate the adapter at all, a DXGI fallback (`IDXGIAdapter3::QueryVideoMemoryInfo`) still shows the model name and VRAM, everything else N/A. The startup log makes a missing card unambiguous: `DIAG OS display ...` lists what the OS sees (`EnumDisplayDevicesA`), `DIAG ADL[...]` every ADL record with vendor id, PCI address and the `iPresent`/`iExist` flags, and the `AMD: ...` lines state how many physical adapters were recognized and which source is in use.
- **AMD GPU (Linux/WSL2)** - read from `amdgpu` sysfs/hwmon (`gpu_busy_percent`, `mem_info_vram_*`, `temp1_input`, `power1_average`, `power1_cap`, `fan1_input`, `pwm1`, `freq1_input`). Requires the card to be visible to Linux: WSL2 needs GPU partitioning/passthrough, plain WSL2 exposes only the NVIDIA vGPU bridge. Cards bound to the legacy `radeon` driver (TeraScale, GCN1) only get what `radeon_pm.c` registers in hwmon: temperature (`temp1_*`), fan PWM (`pwm1_*`) and GPU clock (`freq1_input`, already in Hz); fan RPM, VRAM, power and utilization are not exported by that driver at all and stay N/A. There the model name is resolved from the distro `pci.ids` database, because `product_name`/`pretty_name` are amdgpu-specific. SI cards (e.g. Tahiti / R9 280) can be switched to `amdgpu` with the kernel parameters `radeon.si_support=0 amdgpu.si_support=1` (SI firmware required), which unlocks load, VRAM and power without any code change. The startup log prints an `AMD diag:` block with the driver name, PCI IDs and every sensor file that is actually present.
- **Intel GPU (Windows)** - metrics come from IGCL, the Intel Graphics Control Library (`ControlLib.dll`), which Intel installs with the graphics driver; it is loaded dynamically from System32 exactly like `nvapi64.dll`, so a machine without an Intel driver simply logs that the library is missing. Utilization is the delta of `ctlEngineGetActivity` (`activeTime`/`timestamp`, both microseconds) taken as the maximum over the engine groups, because GT/RENDER/MEDIA overlap and a sum would exceed 100 %. Temperature is `ctlTemperatureGetState` (the `CTL_TEMP_SENSORS_GPU` sensor, the global maximum as a fallback), fan RPM and percent are two `ctlFanGetState` requests, the power limit is `ctlPowerGetProperties.maxLimit` (milliwatts) and the watts are the delta of `ctlPowerGetEnergyCounter` (microjoules over microseconds). IGCL has no memory-usage counter, so the model name, the VRAM size and the VRAM usage come from DXGI (`IDXGIAdapter3::QueryVideoMemoryInfo`, the same query the AMD path uses); DXGI reports no PCI address, so the IGCL adapter and the DXGI adapter are paired by their ordinal among Intel adapters, or by the PCI device ID when the counts differ. Telemetry runs on Level Zero (`ctlInit` with `CTL_INIT_FLAG_USE_LEVEL_ZERO`): if the driver package did not install that runtime, `ctlInit` fails and no Intel row appears. Memory clock from IGCL is the effective rate multiplied by 8 and is divided back. Known driver holes, from Intel's own IGCL tracker and handled as N/A rather than as a zero: some Arc models report no GPU temperature (issue 150), Arc B580 returns 0 for the VRAM and total-card energy counters (issue 138). An integrated adapter gets `(iGPU)` in its title, and because it has no dedicated memory the VRAM panel is omitted. `Intel: IGCL initialized ...` plus one `DIAG Intel: adapter ...` line per adapter (sensor group counts, PCI device id, limit) are written at startup. The startup log also carries an ABI self-check: `Intel ABI: IGCL <maj>.<min>, adapter '...' driverVersion=0x..., local sizes ...` states what the local declarations assume, and every probe that disagrees is reported as `Intel ABI: <call> wrote past our N byte structure ...` (the driver's layout is newer than `igcl_min.h`) or `Intel ABI: <call> rejected Size=N, returned <name> (0x...)`. Silence from the ABI block means the driver accepted our structures and never wrote past them.
- **Intel GPU (Linux)** - read from the `i915`/`xe` DRM drivers, no vendor library: hwmon under `/sys/class/drm/cardN/device/hwmon/hwmonN` for the temperature, the fan and the power limit, the watts as the delta of the `energy1_input` counter (neither driver has an instantaneous power file), the utilization from the driver PMU and the VRAM from the driver's DRM query ioctl. What is actually available depends on the kernel *and* on whether the card is a discrete one, which is worth checking before blaming the app: `i915_hwmon.c` starts with `if (!IS_DGFX(i915)) return;`, so an integrated Intel GPU registers no hwmon device at all (measured on an Alder Lake-S UHD 730, kernel 6.8.0-151: `hwmon devices=0`, and therefore no temperature, fan, power limit or watts - the clock still comes from `gt_cur_freq_mhz`); for a discrete Arc the hwmon attributes appeared over time - `power1_max`/`energy1_input` from 6.2, `fan1_input` from 6.12, `temp1_input` from 6.14 - so Ubuntu 22.04 with its GA 5.15 kernel exposes nothing for an Arc card, while the 6.8 HWE kernel gives power draw and the limit. Utilization needs `CAP_PERFMON`: the PMU is opened with `perf_event_open(pid = -1, cpu = <PMU cpu>)` and the load is the busiest engine. The PMU directory name is not predictable, which is why both spellings are probed - an integrated GPU registers it as plain `i915` while only a discrete one gets `i915_<bdf>` (`i915_pmu.c`: `if (!is_igp(i915)) pmu->name = kasprintf("i915_%s", ...)`, from v6.16 `if (IS_DGFX(...))`), and the counter must be created on the CPU the PMU is registered on, read from its `cpumask` attribute (`i915_pmu_event_init`: "only allow running on one cpu at a time", `-EINVAL` for any other CPU). For i915 the counters are the `<engine>-busy` events (nanoseconds, normalized by the enabled time of the same read). For xe they are the pair `engine-active-ticks` / `engine-total-ticks` of one engine - a PMU that only exists from kernel v6.15: both are counted against the same GT reference clock, so the ratio of their deltas is the utilization and the clock value never enters the calculation, which is what makes the xe PMU usable without knowing the reference frequency. The xe event files carry only the event id, so the `gt`, `engine_class` and `engine_instance` bits of the perf config are taken from the PMU `format/` directory, and which engines exist is probed: the driver rejects an unknown engine in its `event_init` callback, so a successful open is the evidence that the engine is real. `perf_event_paranoid` matters: it is 4 by default on Ubuntu 24.04 / Linux Mint 22, and even at the usual desktop value 2 a CPU-wide counter is refused to an unprivileged process, so the counters require `CAP_PERFMON` in the process. LoadGraph does not request it, never calls sudo and installs nothing - in an unprivileged run the Intel utilization is reported as N/A while the name, the core clock and the VRAM query still work. A deployment that wants the number has to grant the capability outside the application (a systemd unit with `AmbientCapabilities=CAP_PERFMON`, or `setcap` on the binary); it is optional and never assumed. A denied or refused counter is logged once with the errno and the paranoid value, and the utilization stays N/A (`-1`) - it is never shown as an idle 0 %. Verified on real hardware (Alder Lake-S UHD 730, kernel 6.8.0-151, i915, `CAP_PERFMON` via `setcap`): 4 engine counters open on `cpu 0` from the PMU `cpumask`, and the utilization matches the kernel's own reading of the same counter - `perf stat -a -e i915/rcs0-busy/` gave 2 270 374 678 ns over a 10.0016 s window (22.7 %), LoadGraph reported 22.3 % and 23.2 % in the same window. Neither driver publishes the VRAM size or usage in sysfs, so it comes from `DRM_IOCTL_I915_QUERY` with `DRM_I915_QUERY_MEMORY_REGIONS` (i915) and `DRM_IOCTL_XE_DEVICE_QUERY` with `DRM_XE_DEVICE_QUERY_MEM_REGIONS` (xe), issued on the card's `/dev/dri/renderDN` node - found through `/dev/dri/by-path/pci-<bdf>-render`, or by matching the sysfs device of the render node to the card. Only device-local (VRAM) regions are counted, so an iGPU keeps the VRAM panel hidden instead of showing system RAM; the kernel documents the xe `used` field as reliable only for a client with `CAP_PERFMON` or `CAP_SYS_ADMIN`, so a zero there is treated as "usage unknown" and not as an empty card. The structures are declared by hand in `drm_min.h` (the xe uapi header does not exist at all on older distributions); their layout is pinned by static asserts which also compare against the installed kernel header when the system has one. Model names come from the distro `pci.ids` database. WSL2 has no Intel GPU to monitor: `/sys/class/drm/card0` there is a synthetic paravirtual adapter on the `faux` driver, with no i915/xe module, no hwmon device and `/dev/dri/*` owned by root, which the startup log states explicitly. On the first poll of every Intel card the monitor also writes an `Intel diag:` block: driver name and PCI ids, the contents of the PCI device directory, every hwmon attribute with its value, the `gt_*` attributes of the DRM card node, the DRM node with the outcome of the memory query, and the PMU directory with its `type` number, the event names with their encodings, the `format/` bit fields and how many counters actually opened. A report from a machine nobody has tested therefore shows exactly what that kernel exports, without rebuilding the app.
- **GPU fan speed** — RPM is shown wherever the driver publishes a tachometer value: NVIDIA via NVML `nvmlDeviceGetFanSpeedRPM` (NVML 12.4, i.e. driver branch R550 and newer; older drivers do not export the symbol, so the chart falls back to the percent of `nvmlDeviceGetFanSpeed`), AMD via ADL `iFanSpeedRPM` on Windows and hwmon `fan1_input` on Linux. A stopped fan (0 RPM) keeps the chart instead of turning into N/A. No NVIDIA API reports an RPM ceiling: NVAPI has no fan/cooler interface at all (only `NvAPI_GPU_GetTachReading` for the current value), and `nvmlDeviceGetMinMaxFanSpeed` bounds the PWM setting in percent, not the shaft speed. Only AMD publishes a real maximum (`ADLFanSpeedInfo.iMaxRPM`), and the chart scale uses it rounded up to 500 RPM; everything else is drawn on the shared 0..3000 RPM scale, which is an assumed scale, not a hardware rating. The same applies to CPU fans: the Super I/O `fanM_max` sysfs attribute and the NCT679x limit registers are stall/alarm thresholds, not rated fan speed, so the CPU fan is only ever shown in RPM. In the JSON log the `fan` field of the CPU object and of every GPU object is RPM (`-1` = no sensor); the GPU percentage is not stored there, so files written by older builds contain percent for GPUs.
- **Local LLM servers (llama.cpp / Unsloth Studio)** - tokens/s are available only when the server was started with `--metrics`; without it `/metrics` is a 404 and the rates stay N/A. Even with it, the vendor's own throughput gauges (`llamacpp:predicted_tokens_seconds`, `prompt_tokens_seconds`) are per-completion averages that read 0 *during* a request: the numbers move when the completion closes. LoadGraph measures its poll window from the cumulative counters instead and holds the last measurement for 10 s, so a displayed rate can be up to 10 s old, and a burst shorter than the poll window is still reported rather than lost.
- **Local LLM servers (Strata)** - `outputTps` / `promptTps` come from the host's `/api/monitor` and exist only for an engine that this host started and supervises. For an engine launched elsewhere the host reports `engine.running=false` / `metricsSource=none`, and the rate honestly stays N/A. The context window of such an engine is taken from Strata's own launch records (`--max-context` in its `procs/<pid>.json`); the context *fill* falls back to the newest served request (`tokensIn + tokensOut`, capped at the window size), so it can lag the engine's internal state by one request.
- **Local LLM servers (Ollama, LM Studio)** - neither publishes a throughput API, so their `gen` / `prompt` fields are N/A by design; the GPU and VRAM columns are the activity signal for them. LM Studio names its slot total (`config.parallel`) but never says how many slots are busy, hence the `?/4` shape.
- **Local LLM servers - GPU attribution** - utilization and VRAM are what the OS charges to the server's process tree. On Windows that is the WDDM per-process accounting Task Manager uses: the busiest engine of the busiest adapter, so a process is never above 100 % but the figure is a lower bound for work the driver books elsewhere (a model loaded and idle still holds its VRAM). On Linux NVML gives the charged VRAM only, so per-process utilization is N/A there.
- **Local LLM servers - average** - the `avg` next to a rate is the mean of the readings in which the server generated, weighted by how long each value stayed on screen (a reading is held for 10 s), over the last five minutes **of that server's generation**: the window holds up to 300 generating samples (one per metrics tick) and slides forward one sample at a time, it is not a set of fixed 5 minute periods. Idle samples never enter the window and never expire from it, so through a pause of any length the row keeps the last working average instead of losing it or decaying. The number is not tokens/second averaged over the whole session either - that is what made a row read `gen 92.1, avg 62.9` for hours, 62.9 being the mean of every generation the program had ever seen. The exact per-token mean for llama.cpp servers (`d tokens / d measured seconds` over the run) stays a separate quantity and is not shown here.
- **Local LLM servers - endpoint shapes** - classification relies on endpoint shapes verified on live servers; none of these endpoints is a stable documented API. A vendor update that changes them makes a row degrade to N/A fields (or drop out until it is reclassified), never to a guess. An Unsloth Studio token cannot be discovered (it is hashed inside a locked SQLite) and must be set as `8888:sk-...`; its presence on a port is still recognized through the launcher's marker file.
- **Local LLM servers - scope** - only `127.0.0.1` listeners are probed, so a server running on another machine is out of scope by design.
- **Intel GPU** — not supported.
- **macOS** — not a target platform.
- **CPU temperature on Linux** — reads `/sys/class/thermal/thermal_zone0/temp`; many desktop boards expose no thermal zone, so N/A is common.
- **CPU fan (Windows)** — the Fan chart appears only when a sensor reports RPM; until then the RAM chart keeps the full width of its row. The CPU rows mirror the GPU section: Load + Temp, then RAM + Fan (RAM in the VRAM slot), then Power across the full width. Sources: the WMI thermal sensor probe, and, when the probe is switched on (`"superio_fan": true` in the config or **View -> CPU Fan via Super I/O**, which asks for confirmation the first time), a direct read of the Super I/O hardware monitor through WinRing0 port I/O. The chip is identified on the LPC config ports (0x2E / 0x4E), its hardware monitor logical device (0x0B) publishes the I/O window in config registers 0x60/0x61, that window is addressed at `base + 5` (index) and `base + 6` (data) with the bank selector at index 0x4E, and the tachometer registers at `0x4C0`, `0x4C2`, `0x4C4`, `0x4C6`, `0x4C8`, `0x4CA` and `0x4CE` (the `NCT6779_REG_FAN` map of the Linux nct6775 driver, which all decoded parts share) are 16-bit words whose **high byte sits at the even address** - the same order the driver's word-sized read assembles. Every decoded part is one that driver assigns `fan_from_reg_rpm`, i.e. the register already holds revolutions per minute and is used as it is; `0x0000` means no tach pulses and `0xFFFF` an unimplemented channel. A window is accepted only when it answers with the Nuvoton vendor ID `0x5CA3` at `0x804F` / `0x004F`, which is what proves the firmware really decoded the monitor block; the config device ID (registers 0x20/0x21, masked with `0xFFF8`) only names the chip. Decoded parts: NCT6779D, NCT6791D, NCT6792D, NCT6793D, NCT6795D, NCT6796D/DR, NCT6797D, NCT6799D. Recognized but deliberately not decoded, because their tachometers live elsewhere: NCT6683D/6686D/6687D (EC page interface instead of the banked window), NCT6771F and NCT6776F (their registers hold a tachometer period that has to be divided into a clock - `fan_from_reg16` and `fan_from_reg13` in that driver, with a programmable fan divisor for the first), NCT610XD (different window) and NCT6701D (different register read order). The excluded parts are matched on the exact id/revision pair, the family only on the masked value, so an NCT6701D (0xD8/0x06) is never taken for an NCT6799D (0xD8/0x02). Only the config register that locks the monitor I/O space is written, no fan control or limit register is touched. Turning the probe off at runtime drops the value back to N/A instead of freezing the last reading; turning it on makes the collector identify the chip again. If the firmware keeps the monitor block undecoded the log names every window that was probed and the value stays N/A. A reading counts as a measurement only while the counter stays inside the bounds above: the `0x1FFF` sentinel, a count implying over 15000 RPM and one implying under 200 RPM are all tach-pulse dropouts, not a slow fan. Such a sample never reaches the chart - the last accepted speed is held for three samples (a fan that really stopped is still shown, three seconds later), and the value published is the median of the last three usable samples, because one period measurement of a spinning impeller can double or halve while the impeller itself cannot. Measured on a NCT6793D board over 90 one-second samples of the published stream: the relative standard deviation went from 0.53 with dips to 0 RPM (a saturated counter published as "165 RPM") to 0.09 inside 1448..2205 RPM, with no dip.
- **CPU fan (Linux)** — always on, no warning: the tachometers of the motherboard monitor chip are published by its kernel driver (`nct6775`, `it87`, `f71882fg`, `w83627hf`, `smsc47m1`, ...) as `/sys/class/hwmon/hwmonN/fanM_input`, already decoded into RPM, so LoadGraph only reads sysfs and never touches ports or needs root. The channel is picked once: a `fanM_label` naming the CPU connector wins (CPUFAN, CPU_FAN, CPU OPT), otherwise the first channel of a board monitor driver, otherwise the first channel that reports a running fan; graphics-card and NVMe hwmon devices are skipped so that the CPU row never repeats the GPU fan. A channel reading 0 is treated as "nothing connected". When the driver module is loaded later, the scan is retried every 30 s, and the startup log names the device and channel that was chosen (`CPU fan tachometer found: hwmon nct6779 channel 1 label cpufan`). Laptops whose fan is attached to an EC rather than to a Super I/O chip expose no hwmon tachometer, so the value stays N/A there.
- **HVCI / Memory Integrity** — if enabled in Windows Security, user-mode `rdmsr` is blocked and a kernel driver is required.
- **CPU Freq** — a whole-package effective frequency, not a per-core one: Windows multiplies the nominal clock from WMI by the `% Processor Performance` counter averaged over all cores (the same reading Task Manager's speed indicator comes from), Linux averages the per-core `cpu MHz` lines. Virtualization flattens it: a WSL2 guest is handed a constant value by the hypervisor, and a VM without a published P-state model can freeze the counter, so a perfectly flat line there is the environment's answer, not a stall. Where no source exists (ARM Linux without `cpu MHz`, a counter that never comes up) the field stays N/A.
- **WinRing0 blocklist** — Microsoft actively blocks WinRing0 drivers on Windows 11 22H2+. Defender may delete the `.sys` file; add an exclusion for the LoadGraph directory if needed.
- **Virtualized systems (Hyper-V / VM)** — CPU temperature typically shows N/A. Standard WMI thermal classes (`MSAcpi_ThermalZoneTemperature`) are inaccessible from guest OS user mode, and `rdmsr` is blocked by the hypervisor. NVIDIA App works around this by running its backend (`nvcontainer.exe`) as LOCALSYSTEM, which has different WMI permissions — replicating this pattern requires elevation.

## License

MIT
