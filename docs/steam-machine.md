# Running MikanTap on a Steam Machine

This is the list of steps for running MikanTap on a Steam Machine, which is how it is run on an AMD graphics card and on SteamOS. Each step says what to look for and what to write down. The steps were run once, on 2026-12-09, and [what the first run found](#what-the-first-run-found) is at the end.

One thing the numbers will and will not show. On Linux the AMD encoder is reached through Mesa's VAAPI driver. On Windows it is reached through AMF and Media Foundation, as the `mf-amd` encoder. So the numbers describe the AMD encoder hardware and the Linux tap, and not the Windows `mf-amd` path.

## What is needed

- The Steam Machine in desktop mode, with a keyboard or an ssh session. Start the tap from a terminal on its desktop. A tap started over ssh still finds PipeWire as long as the desktop session is logged in.
- A Windows PC with the MikanXR editor, on any network. The two meet through `wss://relay.mikanxr.org`.
- A checkout of MikanTap that has the Linux port, and for the client run a Linux build of MikanXR's `MikanClientTestCPP`.

SteamOS keeps its system read only, so the build happens in a container. SteamOS 3.5 and later carry `distrobox`.

## 1. Make the container

```
distrobox create --name mikantap --image ubuntu:24.04
distrobox enter mikantap
```

The first command downloads the Ubuntu image. The container shares the home folder, the graphics devices and the desktop session's PipeWire socket with the system outside it.

Inside the container:

```
sudo apt update
sudo apt install build-essential cmake ninja-build pkg-config git curl libssl-dev libavcodec-dev libavutil-dev libpipewire-0.3-dev libgl-dev libegl-dev libopengl-dev libsdl2-dev mesa-va-drivers vainfo pipewire
```

`pipewire` is there for the file `client.conf`, which PipeWire's library reads before it will talk to the desktop's daemon. No second daemon is started.

## 2. Check the encoder before building anything

```
vainfo
```

Write down the driver line and whether the list has `VAProfileH264High` with `VAEntrypointEncSlice`. That pair is the H.264 encoder MikanTap uses.

- If the list has H.264 only with `VAEntrypointVLD`, the container's Mesa was built without the H.264 encoder and the `vaapi` encoder will not open. Write that down and stop here: the fix is a container whose Mesa has it, and that is a decision to make before going on.
- If `vainfo` finds no driver, try `vainfo --display drm --device /dev/dri/renderD128`. MikanTap opens the render node itself and needs no display.

## 3. Build and test

```
cd ~/MikanTap
sh SetupDeps.sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

`SetupDeps.sh` downloads one header for the NVIDIA encoder, which this machine does not use. The configure downloads the libdatachannel source.

Then run three tests by hand and keep what they print:

```
build/tests/test_gpu_atlas
build/tests/test_encoders
build/tests/test_pipewire_capture
```

- `test_gpu_atlas` names each graphics card it draws on. The AMD card should be there with no differences from the atlas built in memory.
- `test_encoders` runs `vaapi` four ways: `cbr` and `cqp`, each with frames from memory and with frames as textures. On the Intel laptop only `cqp` opened. On the AMD card all four did. For each, write down whether it opened, the line that describes it, and the worst mean difference. The description ends with `frames as textures` when the frame was copied into the encoder's surface on the card, and with `frames as textures read back` when the driver refused that and the frame went through memory.
- `test_pipewire_capture` says whether a PipeWire daemon answered from inside the container. If it says none did, the capture cannot work from the container and that is the thing to report.

## 4. Measure the encoder alone

```
build/tools/taptest/taptest bench --encoder vaapi --size 1920x1080 --atlas --paced --seconds 10
build/tools/taptest/taptest bench --encoder vaapi --size 1920x2160 --atlas --paced --seconds 10
build/tools/taptest/taptest bench --encoder vaapi --size 1920x2160 --atlas --paced --seconds 20 --bitrate-steps 8000,10:2000
build/tools/taptest/taptest bench --encoder soft --size 1920x2160 --atlas --paced --seconds 10
```

1920x2160 is the frame a Mikan client's 1920x1440 picture travels in. Keep each table. The third line changes the bitrate while the encoder runs. The last line is the software encoder on the same machine, for scale. The bench feeds the encoder from memory, so it does not show what the path with frames as textures costs. The client run does.

## 5. Send a test picture to the editor

In the editor on the Windows PC, add a Remote Spout Texture Source, press Invite, and read the lobby code. On the Steam Machine, in two terminals inside the container:

```
build/tools/pwpattern/pwpattern
```

```
build/app/MikanTap --list-senders
build/app/MikanTap --headless --code <code> --sender MikanTapPattern --seconds 60
```

Accept the client in the editor. The tap prints a status line each second. Write down one from the middle of the run. The parts that matter:

- `encoder ...` ends with `frames as textures` or `frames as textures read back`
- `atlas on the graphics card`, or the reason it is not
- `capture capturing 1280x720`

The editor should show the moving red rectangle over a transparent background, with a green band across it.

Run it again with `--cpu-atlas` added, for the same picture through memory.

## 6. Send a Mikan client to the editor

In the editor, add a Remote Client Texture Source and press Invite. On the Steam Machine:

```
build/app/MikanTap --headless --code <code> --mode client --frame-log ~/client_gpu.csv --seconds 120
```

Accept the client in the editor, then start the client on the Steam Machine's desktop, from the folder that holds it:

```
LD_LIBRARY_PATH=. ./MikanClientTestCPP -gl -port 8080
```

Let it run a minute after the picture appears. Then run both again with `--cpu-atlas` and `--frame-log ~/client_cpu.csv`.

Keep the two CSV files and a status line from each run. Each row of a CSV is one frame sent: `publish_us` is when the client published it, `sent_us` is when the tap had sent it, and `encode_ms` is the encoder's share. On the laptop's GTX 1060, at the client's full picture size, the middle frame took 14.7 ms from publish to sent with the frame built on the card and 37.5 ms with it built in memory. Those two numbers are what an AMD run is set beside.

## What to bring back

- the `vainfo` output
- what the three tests printed
- the four bench tables
- a status line from each of the four sends, and the two CSV files
- anything that failed, with the text it printed

## What may go wrong, and what it means

- **The `vaapi` encoder does not open at `cbr`.** Mesa's AMD driver may want another rate mode. `test_encoders` shows whether `cqp` opens. A tap that can only encode at constant quality cannot follow the link, so this would need work before AMD is usable.
- **`frames as textures read back`.** The driver refused to hand its surface out as a DMA-BUF that can be drawn into, or refused the write. The tap still works, with one copy of the frame through memory, and the bench numbers say what that costs.
- **The client's frames do not arrive on the card.** The tap asks the client for DMA-BUFs with the formats and modifiers its own card lists, and falls back to plain memory when an import fails. The status line says which. On Mesa it is not yet known which of the two happens.
- **No PipeWire from inside the container.** `can't load config client.conf` means the `pipewire` package is not installed in the container. Anything else is new, and worth reporting as it is printed.
- **The window.** `build/app/MikanTap` with no arguments opens it. It needs an X11 display, which the desktop mode has. It is not part of the measurement.

## What the first run found

The run was on 2026-12-09: SteamOS 3.8.16 in desktop mode, an AMD Navi 33 card, Mesa 25.2.8 with the radeonsi driver inside the Ubuntu 24.04 container, the tap driven over ssh, and the editor on a Windows PC on the same network with the direct path through the public relay.

- **`vainfo`** lists `VAProfileH264High` with `VAEntrypointEncSlice`. Ubuntu's Mesa has the H.264 encoder.
- **Tests:** 15 of 15. `test_gpu_atlas` found no code value different on the AMD card and took 6.25 ms for a 2560x1440 client frame with read back. `test_encoders` opened `vaapi` at `cbr` and at `cqp`, from memory and with frames as textures, with a worst mean difference of 0.70. `test_pipewire_capture` passed with textures once `pipewire` was installed.
- **The encoder alone, fed from memory:**

| Bench | Encode p50 | Encode p99 | Decode p50 |
|---|---|---|---|
| `vaapi` 1920x1080 | 7.11 ms | 7.32 ms | 3.23 ms |
| `vaapi` 1920x2160 | 12.74 ms | 13.46 ms | 6.10 ms |
| `soft` 1920x2160 | 7.59 ms | 8.93 ms | 1.71 ms |
| `vaapi` 3840x2160 | 24.11 ms | 25.07 ms | 10.15 ms |

- **A change of bitrate** from 8000 to 2000 kbps, at 3840x2160, was within 10% after 3 frames. The encoder is opened again for it, which costs a keyframe.
- **The test picture, 1280x720:** 1294 frames at the editor with the frame built on the card and 1291 with it built in memory, none unshowable. Encoding took 5.70 ms and 6.12 ms. On the card the status line read `VAAPI on /dev/dri/renderD128 (constant bitrate), frames as textures` and `atlas on the graphics card`.
- **A Mikan client, 1920x1440 in a 1920x2160 frame, 30 seconds measured after 30 of warm-up:**

| | Frame built on the card | Frame built in memory |
|---|---|---|
| Publish to sent p50 | 22.5 ms | 43.6 ms |
| Publish to sent p95 | 23.3 ms | 66.3 ms |
| Encode p50 | 19.7 ms | 23.7 ms |
| Frame event to picture at the editor p50 | 54.1 ms | 84.8 ms |
| Frame events that got a picture | 99.6% | 90.4% |
| Queue size the editor asked for | 3 | 4 |
| Frames the editor counted as missed | 23 | 1342 |

What it means:

- The Linux tap works on the AMD card, with the frame built on the card and the encoder reading it there. Nothing fell back to memory.
- The AMD encoder is the slow part. With frames as textures it takes 19.7 ms for a client's frame, which is over the 16.7 ms a 60 a second client allows. The test client publishes about 29 a second, so nothing was lost in this run.
- From memory the same encoder takes 12.7 ms for that frame. The 7 ms between is the copy of the frame into the encoder's surface on the card and the wait for it. Drawing the frame straight into the surface would remove that copy, and is the first thing to try.
- The software encoder is faster than the AMD one on this machine at this size, 7.6 ms against 12.7 ms, when both are fed from memory.

What the run did not settle:

- Whether the client's buffers arrived as DMA-BUFs. The client's log for the run on the card did not keep the line that says.
- The window, and SteamOS's game mode. Neither was tried.

The client was not built on the Steam Machine. `MikanClientTestCPP` and the ten libraries it loads were copied from a Linux Mint 22.3 build, which runs in the Ubuntu 24.04 container as it is.
