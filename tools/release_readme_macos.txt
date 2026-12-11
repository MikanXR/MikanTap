MikanTap

MikanTap runs on the machine that makes a picture. It reads one Syphon server,
with its transparency, and sends it to a MikanXR editor on another machine. It
can also send a whole Mikan client, such as MikanStudio.

Nothing needs installing. Extract the zip into a folder of its own and open
MikanTap from there. It runs on a Mac with Apple silicon, on macOS 14 or newer.

The first time it connects, macOS may ask whether MikanTap may find devices on
your local network. Allow it: an editor on the same network is reached that
way.

To send a picture:

  1. The person at the editor adds a Remote Shared Texture Source and presses
     Invite. They give you the lobby code it shows.
  2. In MikanTap, type the lobby code, pick your Syphon server, and press
     Connect.
  3. The person at the editor accepts you.

A server is listed as its application's name, then its own name when it has
one, as in "Simple Server: Main".

When the editor keeps its invitation open, the code stays the same from one
session to the next, and MikanTap remembers it: the next time, press Connect.
If the editor is not running yet, the Status panel reads "Waiting for the
editor" and MikanTap keeps trying until it is.

To send a Mikan client:

A Mikan client is an application that renders for a MikanXR camera, such as
MikanStudio or an engine with the Mikan plugin. MikanTap can send a whole
client in place of a Syphon server: its color, depth and shadow, and its
requests to the editor.

  1. The person at the editor adds a Remote Client Texture Source and presses
     Invite. They give you the lobby code it shows.
  2. In MikanTap, type the lobby code, set Send to A Mikan client, and press
     Connect.
  3. The person at the editor accepts you.
  4. Start the Mikan client. It finds MikanTap where it would find an editor,
     the Status panel names it, and its pictures are sent.

MikanTap stands in for the editor on port 8080 of this machine, and only while
it is connected. One client at a time. A MikanXR editor running on this
machine holds that port: --client-port gives MikanTap another, for a client
that can be told one.

Sending a Mikan client needs a MikanXR editor with the Remote Client Texture
Source, which is one newer than v2026.12.08. Editors through v2026.12.08 name
the Remote Shared Texture Source the Remote Spout Texture Source.

The Status panel shows the link, the encoder and the capture. The Picture panel
shows what is sent. Drag a panel's tab out of the window to give it a window of
its own. View, Reset layout puts every panel back.

MikanTap keeps the relay, your name, the last sender, the last lobby code and
the window layout in ~/Library/Application Support/MikanTap.

syphonpattern publishes a Syphon server named MikanTapPattern that carries a
test picture, for trying the link before your own server is ready. Run it from
Terminal, then pick it in MikanTap. It runs until Ctrl+C.

From Terminal, MikanTap.app/Contents/MacOS/MikanTap --version prints the
version, and the same program with --help lists the options for running it
with no window.

The source, and the place to report a problem:
https://github.com/MikanXR/MikanTap

The licenses of MikanTap and of what it carries from others are in LICENSE,
NOTICE.md and the licenses folder.
