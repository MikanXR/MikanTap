MikanTap

MikanTap runs on the machine that makes a picture. It reads one Spout2 sender,
with its transparency, and sends it to a MikanXR editor on another machine.

Nothing needs installing. Extract the zip into a folder of its own and run
MikanTap.exe from there. Windows may warn the first time that the program is
from an unknown publisher, since it is not signed: choose More info, then Run
anyway.

To send a picture:

  1. The person at the editor adds a Remote Spout Texture Source and presses
     Invite. They give you the lobby code it shows.
  2. In MikanTap, type the lobby code, pick your Spout sender, and press
     Connect.
  3. The person at the editor accepts you.

When the editor keeps its invitation open, the code stays the same from one
session to the next, and MikanTap remembers it: the next time, press Connect.
If the editor is not running yet, the Status panel reads "Waiting for the
editor" and MikanTap keeps trying until it is.

The Status panel shows the link, the encoder and the capture. The Picture panel
shows what is sent. Drag a panel's tab out of the window to give it a window of
its own. View, Reset layout puts every panel back.

MikanTap keeps the relay, your name, the last sender, the last lobby code and
the window layout in %APPDATA%\MikanTap.

spoutpattern.exe publishes a Spout sender named MikanTapPattern that carries a
test picture, for trying the link before your own sender is ready. Run it, then
pick MikanTapPattern in MikanTap. It runs until Ctrl+C.

MikanTap.exe --version prints the version. MikanTap.exe --help lists the
options for running it with no window.

The source, and the place to report a problem:
https://github.com/MikanXR/MikanTap

The licenses of MikanTap and of what it carries from others are in LICENSE,
NOTICE.md and the licenses folder.
