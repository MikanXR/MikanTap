# Running MikanTap on a Steam Machine

This is the list of steps for the first run of MikanTap on a Steam Machine, which is the first run on an AMD graphics card and the first on SteamOS. None of it has been run yet. Each step says what to look for and what to write down, because the point of the run is to learn what the AMD encoder and driver do.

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
sudo apt install build-essential cmake ninja-build pkg-config git curl libssl-dev libavcodec-dev libavutil-dev libpipewire-0.3-dev libgl-dev libegl-dev libopengl-dev libsdl2-dev mesa-va-drivers vainfo
```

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
- `test_encoders` runs `vaapi` four ways: `cbr` and `cqp`, each with frames from memory and with frames as textures. On the Intel laptop only `cqp` opened, so `cbr` on AMD is new ground. For each, write down whether it opened, the line that describes it, and the worst mean difference. The description ends with `frames as textures` when the frame was copied into the encoder's surface on the card, and with `frames as textures read back` when the driver refused that and the frame went through memory.
- `test_pipewire_capture` says whether a PipeWire daemon answered from inside the container. If it says none did, the capture cannot work from the container and that is the thing to report.

## 4. Measure the encoder alone

```
build/tools/taptest/taptest bench --encoder vaapi --size 1920x1080 --atlas --paced --seconds 10
build/tools/taptest/taptest bench --encoder vaapi --size 3840x2160 --atlas --paced --seconds 10
build/tools/taptest/taptest bench --encoder vaapi --size 3840x2160 --atlas --paced --seconds 20 --bitrate-steps 8000,10:2000
build/tools/taptest/taptest bench --encoder soft --size 3840x2160 --atlas --paced --seconds 10
```

3840x2160 is the frame a Mikan client's 1920 pixel wide picture travels in. Keep each table. The third line changes the bitrate while the encoder runs, which no VAAPI driver has been asked to do by this code yet. The last line is the software encoder on the same machine, for scale.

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

Keep the two CSV files and a status line from each run. Each row of a CSV is one frame sent: `publish_us` is when the client published it, `sent_us` is when the tap had sent it, and `encode_ms` is the encoder's share. On the laptop's GTX 1060, at the client's full picture size, the middle frame took 14.7 ms from publish to sent with the frame built on the card and 37.5 ms with it built in memory. Those two numbers are what the AMD run is to be set beside.

## What to bring back

- the `vainfo` output
- what the three tests printed
- the four bench tables
- a status line from each of the four sends, and the two CSV files
- anything that failed, with the text it printed

## What may go wrong, and what it means

- **The `vaapi` encoder does not open at `cbr`.** Mesa's AMD driver may want another rate mode. `test_encoders` shows whether `cqp` opens. A tap that can only encode at constant quality cannot follow the link, so this would need work before AMD is usable.
- **`frames as textures read back`.** The driver refused to hand its surface out as a DMA-BUF that can be drawn into, or refused the write. The tap still works, with one copy of the frame through memory, and the bench numbers say what that costs.
- **The client's frames do not arrive on the card.** The tap asks the client for DMA-BUFs with the formats and modifiers its own card lists, and falls back to plain memory when an import fails. The status line says which. On Mesa this path has not been run at all.
- **No PipeWire from inside the container.** Then build in the container and run the tap outside it, where the same libraries have to be present, or find what the container is missing. Report which.
- **The window.** `build/app/MikanTap` with no arguments opens it. It needs an X11 display, which the desktop mode has. It is not part of the measurement.
