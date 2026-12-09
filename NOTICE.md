# Notices

MikanTap is under the MIT license in `LICENSE`.

A MikanTap release carries code and a font from others, each under its own license. The texts are in the `licenses` folder of the release zip.

- **libdatachannel** v0.25.0 by Paul-Louis Ageneau, as `datachannel.dll`, is under the Mozilla Public License 2.0 in `licenses/libdatachannel/LICENSE`. Its source is at https://github.com/paullouisageneau/libdatachannel. The DLL holds these libraries, each under the license beside it:
	- OpenSSL, `licenses/libdatachannel/OpenSSL.txt`
	- libjuice, `licenses/libdatachannel/libjuice.txt`
	- libSRTP, `licenses/libdatachannel/libsrtp.txt`
	- usrsctp, `licenses/libdatachannel/usrsctp.txt`
- **Spout2** 2.007h by Lynn Jarvis, compiled into `MikanTap.exe` and `spoutpattern.exe`, is under the BSD 2-Clause license in `licenses/Spout2/LICENSE`.
- **Dear ImGui** 1.92.9 by Omar Cornut, compiled into `MikanTap.exe`, is under the MIT license in `licenses/imgui/LICENSE.txt`.
- **JSON for Modern C++** 3.11.3 by Niels Lohmann, compiled into `MikanTap.exe`, is under the MIT license in `licenses/nlohmann_json/LICENSE.MIT`.
- **cpp-httplib** 0.70.0 by Yuji Hirose, compiled into `MikanTap.exe`, is under the MIT license in `licenses/cpp-httplib/LICENSE`.
- **Mochiy Pop One** by the Mochiypop Project Authors, the font `MikanTap.exe` holds a copy of, is under the SIL Open Font License 1.1 in `licenses/MochiyPopOne/OFL.txt`.
- **The NVIDIA Video Codec SDK header** `nvEncodeAPI.h`, compiled against by `MikanTap.exe`, is under the MIT license in `licenses/nvenc/LICENSE.txt`.
- **The Microsoft Visual C++ runtime**, as `msvcp140.dll`, `vcruntime140.dll` and `vcruntime140_1.dll`, is redistributed under the Visual Studio license terms.

There is no Linux release. A build on Linux compiles in the same Dear ImGui, JSON for Modern C++, cpp-httplib, font and NVIDIA header, and libdatachannel from its source. It links these from the system and carries none of them:

- **FFmpeg**'s libavcodec and libavutil, under the GNU Lesser General Public License 2.1 or later, for the H.264 encoders and the decoder
- **PipeWire**, under the MIT license
- **SDL2**, under the zlib license
- **OpenSSL**, and the system's OpenGL and EGL libraries
