@echo off
setlocal

:: Downloads the dependencies into deps\ and nothing else. It needs curl and tar,
:: which Windows 10 and 11 carry. A dependency that is already there is left as
:: it is, so running this again downloads nothing. Delete a dependency's folder
:: to have it fetched again.
::
::   deps\libdatachannel\libdatachannel-v0.25.0-windows-x64\   the prebuilt MSVC package
::   deps\nvenc\nvEncodeAPI.h                                  NVIDIA's encoder API header
::   deps\Spout2-2.007h\SPOUTSDK\                              the Spout SDK's source

set LIBDATACHANNEL_TAG=v0.25.0
set LIBDATACHANNEL_NAME=libdatachannel-%LIBDATACHANNEL_TAG%-windows-x64
set NVCODEC_HEADERS_TAG=n13.0.19.0
set SPOUT_TAG=2.007h

pushd "%~dp0"

IF NOT EXIST deps mkdir deps
pushd deps

:: libdatachannel, with its TLS library inside the DLL
IF EXIST libdatachannel\%LIBDATACHANNEL_NAME%\lib\cmake\LibDataChannel (
  echo %LIBDATACHANNEL_NAME% is already in deps\libdatachannel, skipping
  goto nvenc
)

echo Downloading %LIBDATACHANNEL_NAME%...
curl -f -L https://github.com/paullouisageneau/libdatachannel/releases/download/%LIBDATACHANNEL_TAG%/%LIBDATACHANNEL_NAME%.zip --output %LIBDATACHANNEL_NAME%.zip
IF %ERRORLEVEL% NEQ 0 (
  echo Error downloading %LIBDATACHANNEL_NAME%.zip
  goto failure
)

IF EXIST libdatachannel (
  echo Removing the old deps\libdatachannel...
  rmdir /s /q libdatachannel
)
mkdir libdatachannel\%LIBDATACHANNEL_NAME%

:: The build looks for lib\cmake\LibDataChannel one folder below deps\libdatachannel.
:: An archive with its files at the top level unpacks straight into the package
:: folder. One that wraps them in a folder of its own is unpacked a level up,
:: so the wrapper becomes the package folder.
echo Unpacking %LIBDATACHANNEL_NAME%.zip...
tar -xf %LIBDATACHANNEL_NAME%.zip -C libdatachannel\%LIBDATACHANNEL_NAME%
IF %ERRORLEVEL% NEQ 0 (
  echo Error unpacking %LIBDATACHANNEL_NAME%.zip
  goto failure
)
IF NOT EXIST libdatachannel\%LIBDATACHANNEL_NAME%\lib\cmake\LibDataChannel (
  rmdir /s /q libdatachannel\%LIBDATACHANNEL_NAME%
  tar -xf %LIBDATACHANNEL_NAME%.zip -C libdatachannel
  IF ERRORLEVEL 1 (
    echo Error unpacking %LIBDATACHANNEL_NAME%.zip
    goto failure
  )
)
IF NOT EXIST libdatachannel\%LIBDATACHANNEL_NAME%\lib\cmake\LibDataChannel (
  echo %LIBDATACHANNEL_NAME%.zip did not unpack to libdatachannel\%LIBDATACHANNEL_NAME%\lib\cmake\LibDataChannel
  goto failure
)
del %LIBDATACHANNEL_NAME%.zip

:nvenc
:: The one header of the nv-codec-headers project the NVIDIA encoder needs.
:: Without it the encoder builds to a stub.
IF EXIST nvenc\nvEncodeAPI.h (
  echo nvEncodeAPI.h is already in deps\nvenc, skipping
  goto spout
)

echo Downloading nvEncodeAPI.h %NVCODEC_HEADERS_TAG%...
IF NOT EXIST nvenc mkdir nvenc
curl -f -L https://raw.githubusercontent.com/FFmpeg/nv-codec-headers/%NVCODEC_HEADERS_TAG%/include/ffnvcodec/nvEncodeAPI.h --output nvenc\nvEncodeAPI.h
IF %ERRORLEVEL% NEQ 0 (
  echo Error downloading nvEncodeAPI.h
  goto failure
)

:spout
:: The Spout SDK's source and its license, out of the release's source archive.
:: Only the spoutpattern tool uses it.
IF EXIST Spout2-%SPOUT_TAG%\SPOUTSDK\SpoutDirectX\SpoutDX\SpoutDX.cpp (
  echo The Spout SDK %SPOUT_TAG% is already in deps\Spout2-%SPOUT_TAG%, skipping
  goto done
)

echo Downloading Spout2 %SPOUT_TAG%...
curl -f -L https://github.com/leadedge/Spout2/archive/refs/tags/%SPOUT_TAG%.zip --output Spout2-%SPOUT_TAG%.zip
IF %ERRORLEVEL% NEQ 0 (
  echo Error downloading Spout2-%SPOUT_TAG%.zip
  goto failure
)

IF EXIST Spout2-%SPOUT_TAG% (
  echo Removing the old deps\Spout2-%SPOUT_TAG%...
  rmdir /s /q Spout2-%SPOUT_TAG%
)

echo Unpacking Spout2-%SPOUT_TAG%.zip...
tar -xf Spout2-%SPOUT_TAG%.zip Spout2-%SPOUT_TAG%/SPOUTSDK Spout2-%SPOUT_TAG%/LICENSE
IF %ERRORLEVEL% NEQ 0 (
  echo Error unpacking Spout2-%SPOUT_TAG%.zip
  goto failure
)
IF NOT EXIST Spout2-%SPOUT_TAG%\SPOUTSDK\SpoutDirectX\SpoutDX\SpoutDX.cpp (
  echo Spout2-%SPOUT_TAG%.zip did not unpack to Spout2-%SPOUT_TAG%\SPOUTSDK
  goto failure
)
del Spout2-%SPOUT_TAG%.zip

:done
:: Exit back out of the deps folder and the repo
popd
popd

echo The dependencies are in deps\. Configure with: cmake -S . -B build -G "Visual Studio 17 2022" -A x64
EXIT /B 0

:failure
popd
popd
pause
EXIT /B 1
