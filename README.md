# MikanTap

MikanTap carries a picture with alpha from one machine to a MikanXR editor on another, as an H.264 video stream over a peer connection. The sending end is the tap and the receiving end is the editor, and the two find each other through a lobby on a relay.

This repository holds the libraries that do that, their tests, and two tools for measuring and exercising them. It builds on Windows with Visual Studio 2022.

## Layout

- `transport/`: the link library, `mikantap_transport`. A `SenderLink` and a `ReceiverLink` over a relay lobby, carrying H.264 access units one way and messages both ways. Start with `TapLink.h` and `Signaling.h`.
- `codec/`: the picture library, `mikantap_codec`. The H.264 encoders and the decoder are behind `VideoCodec.h`. `TapVideo.h` has `TapSender` and `TapReceiver`, which send and receive RGBA pictures over a link.
- `testpicture/`: the RGBA test picture that the tools send and the tests check.
- `tests/`: the tests, one executable for each group, run by CTest.
- `tools/taptest/`: measures a link between two machines, and the encoders with no network.
- `tools/spoutpattern/`: publishes a Spout sender that carries the test picture.
- `tools/get_ice_servers.py`: writes a file of short-lived ICE servers for `taptest`.
- `cmake/`: how the build finds libdatachannel.
- `deps/`: the downloaded dependencies. Not in git.

## Setup

Run `SetupDeps_x64.bat` once in a fresh checkout. It downloads these into `deps/`:

- libdatachannel v0.25.0, the prebuilt Windows x64 package
- `nvEncodeAPI.h` from nv-codec-headers n13.0.19.0, for the NVIDIA encoder
- the Spout SDK 2.007h source, for `spoutpattern`

It needs `curl` and `tar`, which Windows 10 and 11 carry.

## Build

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

A project that only wants the two libraries turns the tools and the tests off. That build needs libdatachannel alone. Without `nvEncodeAPI.h` the NVIDIA encoder builds to a stub that reports itself missing.

```
cmake -S . -B build-libs -G "Visual Studio 17 2022" -A x64 -DMIKANTAP_BUILD_TOOLS=OFF -DMIKANTAP_BUILD_TESTS=OFF
cmake --build build-libs --config Release
```

A project that takes this one in with `add_subdirectory` gets the two libraries, `mikantap_transport` and `mikantap_codec`, with the tools and the tests off unless it turns them on. Set `MIKANTAP_LIBDATACHANNEL_DIR` to the `lib/cmake/LibDataChannel` folder of a libdatachannel package to use that package in place of the one under `deps/`, and a project that already has the `LibDataChannel::LibDataChannel` target keeps its own. Set `MIKANTAP_NVENC_INCLUDE_DIR` to the folder that holds `nvEncodeAPI.h` to use a header from somewhere other than `deps/nvenc`.

## Tests

```
ctest --test-dir build -C Release --output-on-failure
```

The tests use no network beyond the machine's own addresses. `test_tap_video` runs the Microsoft software H.264 encoder and decoder, which Windows 10 and 11 carry.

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

MikanTap is under the license in `LICENSE`. `spoutpattern` compiles in source from the Spout SDK, which is under the BSD 2-Clause license in `deps/Spout2-2.007h/LICENSE`.
