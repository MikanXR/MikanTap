# MikanTap

MikanTap carries a picture with alpha from one machine to a MikanXR editor on another, as an H.264 video stream over a peer connection. It can also carry a whole Mikan client: its color, depth and shadow as video, and its requests to the editor beside them. The sending end is the tap and the receiving end is the editor, and the two find each other through a lobby on a relay.

This repository holds the libraries that do that, the MikanTap app that a person runs on the sending machine, their tests, and two tools for measuring and exercising them. It builds on Windows with Visual Studio 2022, on Linux with GCC, and on macOS with Apple's clang. Most of this page is written for Windows. [Linux](#linux) and [macOS](#macos) say what differs there.

## Layout

- `transport/`: the link library, `mikantap_transport`. A `SenderLink` and a `ReceiverLink` over a relay lobby, carrying H.264 access units one way and messages both ways. Start with `TapLink.h` and `Signaling.h`.
- `codec/`: the picture library, `mikantap_codec`. The H.264 encoders and the decoder are behind `VideoCodec.h`. `TapVideo.h` has `TapSender` and `TapReceiver`, which send and receive RGBA pictures over a link, or a client's color, depth and shadow, and the two atlas layouts they travel in. `GpuAtlas.h` builds either atlas on the graphics card from textures, to the same bytes `Atlas.cpp` builds in memory, with Direct3D 11 on Windows, OpenGL on Linux and Metal on macOS.
- `app/`: the MikanTap app. It reads a sender, which is a Spout2 sender on Windows, a PipeWire video node on Linux and a Syphon server on macOS, and sends its pictures to an editor, or stands in for the editor so that a Mikan client on the same machine can be sent.
- `testpicture/`: the RGBA test picture that the tools send and the tests check.
- `tests/`: the tests, one executable for each group, run by CTest.
- `tools/taptest/`: measures a link between two machines, and the encoders with no network.
- `tools/spoutpattern/`: publishes a Spout sender that carries the test picture. Windows only.
- `tools/pwpattern/`: publishes a PipeWire video node that carries the test picture, or the three nodes of a Mikan client. Linux only.
- `tools/syphonpattern/`: publishes a Syphon server that carries the test picture, or the three servers of a Mikan client. macOS only.
- `tools/clientbench/`: keeps a Mikan client's color, depth and shadow senders on disk, and measures depth through candidate atlas layouts, an encoder and the decoder. Windows only.
- `tools/get_ice_servers.py`: writes a file of short-lived ICE servers for `taptest`.
- `branding/generic/`: the icon the app builds with, a plain juice carton, as `icon.svg` and the `icon.ico` made from it.
- `cmake/`: how the build finds libdatachannel and Syphon, and builds the parts of the Spout SDK it uses.
- `thirdparty/`: Dear ImGui, the nlohmann JSON header, the cpp-httplib header and the font the app's window is drawn in. They are in git.
- `deps/`: the downloaded dependencies. Not in git.
- `tools/package.py`: assembles the release zip from a built tree, on Windows and on macOS.

## Getting MikanTap

A release is a zip on the [releases page](https://github.com/MikanXR/MikanTap/releases), `MikanTap_<version>_Win64.zip`. Extract it into a folder of its own and run `MikanTap.exe`. Nothing needs installing. The zip also holds `spoutpattern.exe`, a test sender, and the licenses of what it carries.

For a Mac with Apple silicon on macOS 14 or newer the zip is `MikanTap_<version>_MacArm64.zip`. Extract it and open `MikanTap`. It is signed, and checked by Apple's notary service. The zip also holds `syphonpattern`, a test sender.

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

### The profiler

`-DMIKANTAP_TRACY=ON -DMIKANTAP_TRACY_DIR=<folder>` builds the [Tracy](https://github.com/wolfpld/tracy) profiler client in, with zones on the capture, the frame, the encoder and the send. The folder is a Tracy 0.15 source tree, which is not part of this repository. A project that takes this one in and already has a `TracyClient` target has that one used. The client listens on port 8288 of the machine it runs on and no other address, and collects nothing until a viewer connects. From another machine, forward the port: `ssh -N -L 8288:127.0.0.1:8288 <user>@<machine>`. A build without the option holds no Tracy code.

### The app icon

The app's icon is compiled into `MikanTap.exe` from `icon.ico` in a branding folder. The configure prints the folder it chose as `Branding:`, and it chooses the first of these:

- `-DMIKANTAP_BRANDING_DIR=<folder>` when it is passed
- `branding/official/mikantap` when that folder holds `icon.ico`
- `branding/generic` otherwise

`branding/official` is a checkout of the private `MikanXR/MikanBranding` repository, and git ignores it. The MikanTap icon there is trademark art and is not part of this repository, so a clone without access builds with the generic icon.

## Linux

MikanTap builds on Linux with GCC and CMake. A Linux tap speaks the same wire as a Windows one, so it sends to an editor on Windows with no change at the editor. There is no Linux release yet, so it is built from source, and the editor's end of the link is still Windows only.

### Packages and build

These are the packages on Ubuntu 24.04 and Linux Mint 22:

```
sudo apt install build-essential cmake ninja-build pkg-config git curl libssl-dev libavcodec-dev libavutil-dev libpipewire-0.3-dev libgl-dev libegl-dev libopengl-dev libsdl2-dev
```

```
sh SetupDeps.sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

- `SetupDeps.sh` downloads one file, `nvEncodeAPI.h` from nv-codec-headers n13.0.19.0, into `deps/nvenc`. Without it the NVIDIA encoder builds to a stub.
- There is no prebuilt libdatachannel for Linux. CMake fetches the v0.25.0 source with git when it configures and builds it into the programs, so no library is copied beside them.
- The H.264 encoders and the decoder come from the system's libavcodec, which is FFmpeg under the LGPL. MikanTap links it and does not carry it.
- Without `libsdl2-dev` the app is built with no window and runs with `--headless`. Without `libpipewire-0.3-dev` the app, `pwpattern` and the capture test are left out, and the libraries still build.
- A test whose hardware or service the machine lacks says so and passes: the NVIDIA and VAAPI encoders, and the capture test where no PipeWire daemon answers. The atlas pass is tested on every graphics card the machine has and on Mesa's software rasterizer.

### What differs from Windows

- **The sender is a PipeWire video node.** `MikanTap --list-senders` prints the nodes running now, and `--sender` takes a node's name. A node is read as RGBA or BGRA of 8 bits. `--mode picture` is the neutral name for sending one sender, and `--mode spout` still means the same.
- **A Mikan client** on Linux publishes its color, depth and shadow as three PipeWire nodes, and MikanTap reads those where it reads three Spout senders on Windows. Each buffer carries the frame index it was published under, so the three that are sent together are the three the client published together. A client that publishes 16 bit float color is not read.
- **The encoders** are `nvenc`, NVIDIA's own interface as on Windows, `vaapi`, which is `h264_vaapi` through libavcodec for AMD and Intel cards, and `soft`, which is x264 through libavcodec. MikanTap picks the first of those the machine has a card for. `taptest --encoder` takes the same three names.
- **The frame is built on the graphics card** as on Windows, through an OpenGL context that has no window. A sender's buffer that arrives as a DMA-BUF is read on the card, and one that arrives as plain memory is loaded into a texture. The NVIDIA encoder reads the frame as a texture. The VAAPI encoder gets it copied into its surface on the card. Where a driver refuses any of that, MikanTap goes through memory and the status line says which path is live. `--cpu-atlas` picks the path through memory.
- **The window** is drawn with SDL2 and OpenGL under X11, which includes XWayland. It is drawn at a scale of 1 unless `MIKANTAP_SCALE` gives another, such as `MIKANTAP_SCALE=1.5`. It has no icon yet.
- **The settings** are in `$XDG_CONFIG_HOME/MikanTap`, or `~/.config/MikanTap` where that is not set.
- `spoutpattern` and `clientbench` are for Windows, and there is no Linux release.

### pwpattern

`pwpattern` is the Linux counterpart of `spoutpattern`. It publishes the same test picture as a PipeWire video node:

```
build/tools/pwpattern/pwpattern --name MikanTapPattern --size 1280x720 --fps 60
build/app/MikanTap --headless --capture-check --sender MikanTapPattern --seconds 5
```

`--bgra` publishes the bytes of a pixel as blue, green, red, alpha. `--client` publishes `<name>_color`, `<name>_depth` and `<name>_shadow` as a Mikan client does, with depth and shadow at half size.

### What has been run on Linux

Two machines have run it, each with the editor on a Windows PC and the public relay between them:

- a laptop on Linux Mint 22.3 with an NVIDIA GTX 1060 on driver 580 and an Intel HD 630
- a Steam Machine on SteamOS 3.8.16 with an AMD Navi 33 card, inside an Ubuntu 24.04 container, on Mesa 25.2.8

On both:

- The tests pass, 15 of 15. The atlas built on the card is the atlas built in memory, with no code value different, on the GTX 1060, on the AMD card and on Mesa's software rasterizer.
- One sender's picture and a Mikan client were both sent to the editor, headless, with the frame built in memory and with it built on the card, and no frame arrived unshowable.
- A client's frames arrived as DMA-BUFs and were read on the card, on the NVIDIA driver and on Mesa's AMD driver.
- The encoder took the frame as a texture: the NVIDIA encoder on the laptop, and the VAAPI encoder at a constant bitrate on the AMD card. On the AMD card a change of bitrate while the encoder ran settled within 3 frames.

A Mikan client's 1920x1440 picture travels in a 1920x2160 frame. These are the middle times for that frame, from the client publishing it to the tap having sent it:

| | Frame built on the card | Frame built in memory |
|---|---|---|
| GTX 1060, NVIDIA encoder | 14.7 ms, of which encoding 11.5 | 37.5 ms, of which encoding 13.8 |
| AMD Navi 33, VAAPI encoder | 22.5 ms, of which encoding 19.7 | 43.6 ms, of which encoding 23.7 |
| AMD Navi 33, VAAPI encoder, card held at its high performance level | 7.2 ms, of which encoding 6.3 | not measured |

On the AMD card as it comes, the frame takes longer than the 16.7 ms a 60 a second client allows. The time is the card's own: the tap waits on the encode job, and the driver runs the encoder at its lowest clocks under this load. The copy of the frame into the encoder's surface is 1.1 ms of it. With the card held at its high performance level the same frame encodes in 6.3 ms. That is a setting of the whole machine that needs root, and `docs/steam-machine.md` has it. The tap cannot change it. It reads the card's video clock every 2 seconds while it encodes and says when the clock is under half of the highest the card lists, after the encoder's name: `the card holds its clock low at 769 of 2934 MHz`.

Only on the laptop:

- The VAAPI encoder ran on the Intel card in the encoder test alone, at constant quality, which is the one rate mode that card's driver offers.
- The window sent one sender's picture, disconnected, connected again and closed.

Not run anywhere yet:

- the window on a display that is not X11, a Mikan client sent from the window, and the window on SteamOS
- SteamOS's game mode. The Steam Machine was in desktop mode.

`docs/steam-machine.md` has the steps of the Steam Machine run and what it printed.

## macOS

MikanTap builds on a Mac with Apple silicon, for macOS 14 or newer, with the compiler of Xcode's command line tools, CMake and Ninja. A Mac tap speaks the same wire as a Windows one, so it sends to an editor on Windows with no change at the editor.

### Build

```
sh SetupDeps_macOS.sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

- `SetupDeps_macOS.sh` builds two static libraries into `deps/`: OpenSSL 3.5.4 and Syphon, at the commit the MikanXR editor is built with. A build links no library of Homebrew's, since one built there is built for the macOS it was built on.
- CMake fetches the libdatachannel v0.25.0 source with git when it configures and builds it into the programs, against that OpenSSL. So the programs link only frameworks of the system, and nothing is copied beside them.
- The relay's certificate is checked against the roots in `/etc/ssl/cert.pem`, which macOS carries.
- The app is a bundle, `build/app/MikanTap.app`. Its program is `build/app/MikanTap.app/Contents/MacOS/MikanTap`, which takes `--headless` and the other options.
- A test whose hardware the machine lacks says so and passes.

### What differs from Windows

- **The sender is a Syphon server.** `MikanTap --list-senders` prints the servers running now, each as its application's name, then its own name when it has one: `Simple Server: Main`. `--sender` takes that, or the server's own name where one server has it. Where two read the same, the one listed last is taken. A Syphon server carries no frame index, as a Spout sender carries none.
- **A Mikan client** on macOS publishes its color, depth and shadow as three Syphon servers, and MikanTap reads those where it reads three Spout senders on Windows, each time the client says it has published.
- **The encoders** are `vt`, VideoToolbox on the graphics card, and `vt-soft`, VideoToolbox's software encoder. The decoder is VideoToolbox's. With the `lowdelay` rate mode `vt` uses the card's low latency rate control, which may leave a frame out to hold the bitrate. Frames are numbered as they are sent, so the editor sees no gap where one was left out.
- **The frame is built on the graphics card** with Metal, into the two planes of the pixel buffer the encoder reads, so nothing is copied between the two. `--cpu-atlas` picks the path through memory.
- **The window** is drawn with AppKit and Metal.
- **The settings** are in `~/Library/Application Support/MikanTap`.
- **macOS asks** the first time whether MikanTap may find devices on the local network, which is how an editor on the same network is reached.
- `spoutpattern`, `pwpattern` and `clientbench` are not built.

### syphonpattern

`syphonpattern` is the macOS counterpart of `spoutpattern`. It publishes the same test picture as a Syphon server:

```
build/tools/syphonpattern/syphonpattern --name MikanTapPattern --size 1280x720 --fps 60
build/app/MikanTap.app/Contents/MacOS/MikanTap --headless --capture-check --sender MikanTapPattern --seconds 5
```

`--client` publishes `<name>_color`, `<name>_depth` and `<name>_shadow` as a Mikan client does, with depth and shadow at half size. Both programs have to run in the same login session: a server started at the desktop is not seen from an ssh session.

### What has been run on macOS

One machine has run it, a Mac with an M3 Max, with the editor on a Windows PC and the public relay between them:

- The tests pass, 16 of 16. The atlas built on the card is the atlas built in memory, with no code value different.
- One sender's picture was sent to the editor, headless, with the frame built in memory and with it built on the card, and no frame arrived unshowable.

## Tests

```
ctest --test-dir build -C Release --output-on-failure
```

The tests use no network beyond the machine's own addresses. `test_tap_video` runs the Microsoft software H.264 encoder and decoder, which Windows 10 and 11 carry. On Linux it runs x264 and FFmpeg's decoder through libavcodec, and on macOS VideoToolbox's software encoder and its decoder.

## Releasing

The version is the `VERSION` of the `project()` call in `CMakeLists.txt`. `MikanTap.exe --version` prints it, the window shows it in its menu bar, and the file's properties carry it.

To cut a release, set the version, commit, and push a tag `v<version>`. The Release workflow then:

- refuses a tag that does not match the version
- builds with the official icon from the private `MikanXR/MikanBranding` repository, read through the `MIKAN_BRANDING_DEPLOY_KEY` secret, and refuses a tagged release without it
- runs the tests
- on macOS, signs the app and `syphonpattern` with the Developer ID certificate and has Apple's notary service check them, and refuses a tagged release without the secrets for either
- assembles a zip on each of Windows and macOS with `tools/package.py`
- extracts each zip and runs both of its programs from it
- drafts a GitHub release with the two zips attached

The macOS job reads five secrets, which the head of `.github/workflows/release.yml` lists. Without them it signs ad hoc, which runs on the machine that built it and nowhere else.

The draft is published by hand, after its notes and its zips have been read. A manual run of the workflow is a dry run: it does everything but the tag check and the draft, and leaves the zips as workflow artifacts.

```
gh workflow run release.yml
```

The same zip is made by hand from a built tree:

```
python tools/package.py --build-dir build
```

On Windows it writes `dist/MikanTap_<version>_Win64.zip`. The zip is an allowlist: the two programs, `datachannel.dll`, the three VC++ runtime DLLs they import, `LICENSE`, `NOTICE.md`, a `README.txt` and the license texts. The Windows release is not code signed, so Windows warns about it the first time it is run.

On macOS it writes `dist/MikanTap_<version>_MacArm64.zip`, with `MikanTap.app` and `syphonpattern` as the build left them and the same texts. `tools/macos_sign_bundle.sh` signs the two, ad hoc unless `MIKANTAP_CODESIGN_IDENTITY` names an identity, and `tools/macos_notarize.sh` has the notary service check them. Both run before the zip is made.

## The MikanTap app

MikanTap runs on the machine that makes the picture. It reads one Spout2 sender with alpha and sends it to a MikanXR editor on another machine. There the picture is the texture of a Remote Shared Texture Source, which a color node in a compositor graph shows like any Spout source. Editors through `v2026.12.08` name it Remote Spout Texture Source.

```
build\app\Release\MikanTap.exe
```

1. In the editor, add a Remote Shared Texture Source from the Sources folder and press Invite in its panel. It shows a lobby code.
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
- Dear ImGui 1.92.9, in `thirdparty/imgui`, is under the MIT license in `thirdparty/imgui/LICENSE.txt`. The copy holds its core, its Win32 and Direct3D 11 backends for Windows, its SDL2 and OpenGL 3 backends for Linux, and its AppKit and Metal backends for macOS.
- JSON for Modern C++ 3.11.3 by Niels Lohmann, in `thirdparty/nlohmann_json`, is under the MIT license in `thirdparty/nlohmann_json/LICENSE.MIT`.
- cpp-httplib 0.70.0 by Yuji Hirose, in `thirdparty/cpp-httplib`, is under the MIT license in `thirdparty/cpp-httplib/LICENSE`. The app serves a Mikan client's model geometry with it.
- Mochiy Pop One by the Mochiypop Project Authors, in `thirdparty/fonts/MochiyPopOne`, is under the SIL Open Font License 1.1 in `thirdparty/fonts/MochiyPopOne/OFL.txt`. The app's executable holds a copy of the font.
- A Linux build links libraries of the system and carries none of them: FFmpeg's libavcodec and libavutil under the LGPL 2.1 or later, PipeWire under the MIT license, SDL2 under the zlib license, and the system's OpenGL and EGL libraries. It builds libdatachannel v0.25.0 from source into the programs, under the Mozilla Public License 2.0, with the libjuice, libSRTP and usrsctp that come with that source, and links the system's OpenSSL.
- A macOS build compiles in Syphon, which is under the BSD 2-Clause license in `deps/syphon/LICENSE.txt`, and builds libdatachannel from source as a Linux build does, against OpenSSL 3.5.4 under the Apache License 2.0 in `deps/openssl/LICENSE.txt`.
