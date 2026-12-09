# MikanTap

MikanTap carries a picture with alpha from one machine to a MikanXR editor on another, as an H.264 video stream over a peer connection. It can also carry a whole Mikan client: its color, depth and shadow as video, and its requests to the editor beside them. The sending end is the tap and the receiving end is the editor, and the two find each other through a lobby on a relay.

This repository holds the libraries that do that, the MikanTap app that a person runs on the sending machine, their tests, and two tools for measuring and exercising them. It builds on Windows with Visual Studio 2022.

## Layout

- `transport/`: the link library, `mikantap_transport`. A `SenderLink` and a `ReceiverLink` over a relay lobby, carrying H.264 access units one way and messages both ways. Start with `TapLink.h` and `Signaling.h`.
- `codec/`: the picture library, `mikantap_codec`. The H.264 encoders and the decoder are behind `VideoCodec.h`. `TapVideo.h` has `TapSender` and `TapReceiver`, which send and receive RGBA pictures over a link, or a client's color, depth and shadow, and the two atlas layouts they travel in. `GpuAtlas.h` builds either atlas on the graphics card from textures, to the same bytes `Atlas.cpp` builds in memory.
- `app/`: the MikanTap app. It reads a Spout2 sender and sends its pictures to an editor, or stands in for the editor so that a Mikan client on the same machine can be sent.
- `testpicture/`: the RGBA test picture that the tools send and the tests check.
- `tests/`: the tests, one executable for each group, run by CTest.
- `tools/taptest/`: measures a link between two machines, and the encoders with no network.
- `tools/spoutpattern/`: publishes a Spout sender that carries the test picture.
- `tools/clientbench/`: keeps a Mikan client's color, depth and shadow senders on disk, and measures depth through candidate atlas layouts, an encoder and the decoder.
- `tools/get_ice_servers.py`: writes a file of short-lived ICE servers for `taptest`.
- `branding/generic/`: the icon the app builds with, a plain juice carton, as `icon.svg` and the `icon.ico` made from it.
- `cmake/`: how the build finds libdatachannel and builds the parts of the Spout SDK it uses.
- `thirdparty/`: Dear ImGui, the nlohmann JSON header, the cpp-httplib header and the font the app's window is drawn in. They are in git.
- `deps/`: the downloaded dependencies. Not in git.
- `tools/package.py`: assembles the release zip from a built tree.

## Getting MikanTap

A release is a zip on the [releases page](https://github.com/MikanXR/MikanTap/releases), `MikanTap_<version>_Win64.zip`. Extract it into a folder of its own and run `MikanTap.exe`. Nothing needs installing. The zip also holds `spoutpattern.exe`, a test sender, and the licenses of what it carries.

The rest of this page is for building it.

## Setup

Run `SetupDeps_x64.bat` once in a fresh checkout. It downloads these into `deps/`:

- libdatachannel v0.25.0, the prebuilt Windows x64 package
- `nvEncodeAPI.h` from nv-codec-headers n13.0.19.0, for the NVIDIA encoder
- the Spout SDK 2.007h source, for `spoutpattern` and the app

It needs `curl` and `tar`, which Windows 10 and 11 carry.

## Build

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

A Debug build links the release C++ runtime, because the prebuilt libdatachannel is a Release build and standard library types cross into it. Debug is still unoptimized and has its symbols. A project that takes this one in with `add_subdirectory` keeps its own runtime, and has to build with the release one to use the prebuilt package.

A project that only wants the two libraries turns the tools, the app and the tests off. That build needs libdatachannel alone. Without `nvEncodeAPI.h` the NVIDIA encoder builds to a stub that reports itself missing.

```
cmake -S . -B build-libs -G "Visual Studio 17 2022" -A x64 -DMIKANTAP_BUILD_TOOLS=OFF -DMIKANTAP_BUILD_TESTS=OFF -DMIKANTAP_BUILD_APP=OFF
cmake --build build-libs --config Release
```

A project that takes this one in with `add_subdirectory` gets the two libraries, `mikantap_transport` and `mikantap_codec`, with the tools, the app and the tests off unless it turns them on. Set `MIKANTAP_LIBDATACHANNEL_DIR` to the `lib/cmake/LibDataChannel` folder of a libdatachannel package to use that package in place of the one under `deps/`, and a project that already has the `LibDataChannel::LibDataChannel` target keeps its own. Set `MIKANTAP_NVENC_INCLUDE_DIR` to the folder that holds `nvEncodeAPI.h` to use a header from somewhere other than `deps/nvenc`.

### The app icon

The app's icon is compiled into `MikanTap.exe` from `icon.ico` in a branding folder. The configure prints the folder it chose as `Branding:`, and it chooses the first of these:

- `-DMIKANTAP_BRANDING_DIR=<folder>` when it is passed
- `branding/official/mikantap` when that folder holds `icon.ico`
- `branding/generic` otherwise

`branding/official` is a checkout of the private `MikanXR/MikanBranding` repository, and git ignores it. The MikanTap icon there is trademark art and is not part of this repository, so a clone without access builds with the generic icon.

## Tests

```
ctest --test-dir build -C Release --output-on-failure
```

The tests use no network beyond the machine's own addresses. `test_tap_video` runs the Microsoft software H.264 encoder and decoder, which Windows 10 and 11 carry.

## Releasing

The version is the `VERSION` of the `project()` call in `CMakeLists.txt`. `MikanTap.exe --version` prints it, the window shows it in its menu bar, and the file's properties carry it.

To cut a release, set the version, commit, and push a tag `v<version>`. The Release workflow then:

- refuses a tag that does not match the version
- builds with the official icon from the private `MikanXR/MikanBranding` repository, read through the `MIKAN_BRANDING_DEPLOY_KEY` secret, and refuses a tagged release without it
- runs the tests
- assembles the zip with `tools/package.py`
- extracts the zip and runs both programs from it
- drafts a GitHub release with the zip attached

The draft is published by hand, after its notes and its zip have been read. A manual run of the workflow is a dry run: it does everything but the tag check and the draft, and leaves the zip as a workflow artifact.

```
gh workflow run release.yml
```

The same zip is made by hand from a built tree:

```
python tools/package.py --build-dir build
```

It writes `dist/MikanTap_<version>_Win64.zip`. The zip is an allowlist: the two programs, `datachannel.dll`, the three VC++ runtime DLLs they import, `LICENSE`, `NOTICE.md`, a `README.txt` and the license texts. A release is not code signed, so Windows warns about it the first time it is run.

## The MikanTap app

MikanTap runs on the machine that makes the picture. It reads one Spout2 sender with alpha and sends it to a MikanXR editor on another machine. There the picture is the texture of a Remote Spout Texture Source, which a color node in a compositor graph shows like any Spout source.

```
build\app\Release\MikanTap.exe
```

1. In the editor, add a Remote Spout Texture Source from the Sources folder and press Invite in its panel. It shows a lobby code.
2. In MikanTap, type the lobby code, pick the Spout sender, and press Connect.
3. Accept the client in the editor when it asks.

A source set to keep its invitation open has a code that stays the same from one session to the next. MikanTap remembers the last code it connected with, so a second time is Connect alone. When the editor is not running yet, the Status panel reads "Waiting for the editor" and MikanTap tries again every five seconds until the editor has opened the invitation. A code no editor holds ends the attempt at once.

The window has three panels:

- **Connection**: the relay, your name, the lobby code, the Spout sender, and Connect
- **Status**: the link, the encoder and the capture as rows of names and values
- **Picture**: a preview of what is sent, over a checkerboard where it is transparent, as large as the panel allows

The Status panel says so plainly when the link is too slow to carry the picture.

A panel docks wherever its tab is dragged, and a tab dragged out of the window becomes a window of its own, which is how the picture goes to another monitor. View, Reset layout puts every panel back. MikanTap keeps the layout in `%APPDATA%\MikanTap\imgui.ini`, and the relay, your name, the last sender, the last lobby code and what it last sent in `%APPDATA%\MikanTap\settings.json`.

The window is drawn at the scale of the primary monitor. A panel pulled onto a monitor of another scale keeps that size.

Sending a Spout sender, MikanTap sends pictures and nothing else. It asks nothing of the editor, so which camera or scene shows the picture is decided at the editor.

### Sending a Mikan client

A Mikan client is an application that renders for a MikanXR camera: MikanStudio, or an engine with the Mikan plugin. Such a client looks for an editor on its own machine. Set **Send** to **A Mikan client** and MikanTap is what it finds: MikanTap listens where an editor would, on port 8080 of this machine alone, and passes what the client says to the editor at the other end and what the editor says back. The client needs no change and no setting.

1. In the editor, add a Remote Client Texture Source and press Invite in its panel.
2. In MikanTap, type the lobby code, set Send to A Mikan client, and press Connect.
3. Accept the client in the editor when it asks.
4. Start the Mikan client. It connects to MikanTap, the Status panel names it, and its pictures are sent.

What crosses:

- the client's color with its alpha, its depth and its shadow, as one video
- its requests, and the editor's replies and events, as they are
- the meshes of model stencils, which the client fetches from the editor over HTTP. MikanTap serves them on a port of this machine and gets each from the editor over the link.

What to know:

- MikanTap listens only while it is connected to the editor, so a client started early finds nothing until then and then connects by itself.
- One client at a time. A second is turned away.
- A MikanXR editor on the same machine holds port 8080, and MikanTap then says so and serves no client. `--client-port` gives it another port, for a client that can be told one.
- The editor decides what a remote client may ask for. It may read the scene it renders into: stages, scenes, anchors, stencils, cameras and lights. It may change nothing.
- A moving camera works when the editor pairs frames. MikanTap tells the editor it can, the editor then sends the client a frame event for each video frame, up to about 30 a second, and MikanTap sends each picture with the frame index the client published it under. The editor holds its video back by its video source's queue size until the picture is in, so that queue has to cover the link's delay. The Remote Client source's panel in the editor shows what it needs.
- Against an editor that does not pair, the client renders on its own clock, and behind a moving camera its picture lags by the link's delay.
- A client's picture is sent when the client publishes it, and again only after 100 ms with none new.
- A client's picture wider than 1920 pixels is fitted to that width before it is sent. Depth and shadow are sent at half the picture's size.
- Depth is carried to about one part in 3500 of the camera's range. A client's shadow is sent as a brightness, so a colored shadow arrives gray.
- MikanTap reads the client's three textures on the graphics card and builds the frame it sends there, so the pictures are not copied to memory on the way. The NVIDIA encoder reads that frame on the card too. Any other encoder gets it through one copy to memory.
- A sender on another graphics adapter than the one MikanTap encodes on cannot be read that way. MikanTap then copies each picture to memory and builds the frame there, which takes several times as long, and the Status panel says so.

The sender is read through a Direct3D 11 device that MikanTap opens for that alone, on whichever graphics card the sender is on.

A sender can be up to 2048 pixels wide. A wider one is read and shown, and not sent.

MikanTap also runs with no window, for a machine reached over ssh. It prints one status line a second.

```
build\app\Release\MikanTap.exe --headless --code <code> --sender <name> [--relay <url>] [--name <display name>] [--seconds <n>] [--force-relay]
build\app\Release\MikanTap.exe --headless --code <code> --mode client [--client-port <n>] [--relay <url>] [--name <display name>] [--seconds <n>] [--force-relay] [--frame-log <csv>]
```

Either takes `--cpu-atlas`, which copies every picture to memory and builds the frame there, as MikanTap does by itself where the graphics card cannot.

- `--mode client` sends the Mikan client that connects, where the default sends the Spout sender `--sender` names.
- `--client-port` is where a Mikan client finds MikanTap. The default is 8080, the editor's own.

- `--relay` is the relay to meet the editor on. The default is `wss://relay.mikanxr.org`.
- `--name` is the name the editor shows. The default is the computer's name.
- `--seconds` ends the run after that many seconds. The default is 0, which runs until Ctrl+C.
- `--frame-log <csv>` writes one row for each frame sent in client mode: the tap's frame index, the frame index the client published, and when it was published and sent. It is for measuring the delay.
- `--force-relay` takes only a path through the relay's TURN servers, for testing them.

It exits with 1 when the link ends or never connects.

`--capture-check` only reads the sender. It prints the frame index that the test picture's blocks spell, which checks the capture and its row order against `spoutpattern`:

```
build\tools\spoutpattern\Release\spoutpattern.exe --name MikanTapPattern --seconds 10
build\app\Release\MikanTap.exe --headless --capture-check --sender MikanTapPattern --seconds 5
```

## taptest

`taptest` measures a link. One end hosts a lobby and receives. The other end joins with the code the host prints, and sends. Both use the relay at `wss://relay.mikanxr.org` unless `--relay-url` says otherwise.

```
build\tools\taptest\Release\taptest.exe host --seconds 20
build\tools\taptest\Release\taptest.exe join <code> --seconds 20
```

The host prints a summary when the run ends. `--drop-percent 1` on the host drops that share of the arriving video packets. `--video real` on both ends sends encoded video in place of synthetic frames, and `--encoder` picks the encoder.

`taptest bench` encodes and decodes on one machine with no network:

```
build\tools\taptest\Release\taptest.exe bench --encoder mf-soft --seconds 10
```

Run `taptest` with no arguments for the full list of options.

## spoutpattern

`spoutpattern` publishes a Spout sender that carries the RGBA test picture. The picture has an opaque moving rectangle, a half-transparent band, and a fully transparent background. A row of 16 black or white blocks in the top-left corner spells the low 16 bits of the frame index, highest bit on the left.

```
build\tools\spoutpattern\Release\spoutpattern.exe --name MikanTapPattern --size 1280x720 --fps 60
```

It runs until Ctrl+C, or for `--seconds <n>`. While it runs, `--verify` opens the named sender, reads one frame back, and prints the frame index and whether alpha is as sent:

```
build\tools\spoutpattern\Release\spoutpattern.exe --verify --name MikanTapPattern
```

## Licenses

MikanTap is under the license in `LICENSE`. The code it carries or compiles in from others is under its own license. `NOTICE.md` is the list a release ships, with libdatachannel and the libraries inside its DLL.

- `spoutpattern` and the app compile in source from the Spout SDK, which is under the BSD 2-Clause license in `deps/Spout2-2.007h/LICENSE`.
- Dear ImGui 1.92.9, in `thirdparty/imgui`, is under the MIT license in `thirdparty/imgui/LICENSE.txt`. The copy holds its core and its Win32 and Direct3D 11 backends.
- JSON for Modern C++ 3.11.3 by Niels Lohmann, in `thirdparty/nlohmann_json`, is under the MIT license in `thirdparty/nlohmann_json/LICENSE.MIT`.
- cpp-httplib 0.70.0 by Yuji Hirose, in `thirdparty/cpp-httplib`, is under the MIT license in `thirdparty/cpp-httplib/LICENSE`. The app serves a Mikan client's model geometry with it.
- Mochiy Pop One by the Mochiypop Project Authors, in `thirdparty/fonts/MochiyPopOne`, is under the SIL Open Font License 1.1 in `thirdparty/fonts/MochiyPopOne/OFL.txt`. The app's executable holds a copy of the font.
