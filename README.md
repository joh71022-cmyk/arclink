# ArcLink

Play PC VR games on a Meta Quest over Wi-Fi. This is an early version: the latest changes have not been tested on a headset.

## Install the headset app
Download `ArcLink-Quest.apk` from the Releases page and sideload it (Developer Mode must be on).

## Run the PC side (Windows)
1. Install Node.js, then run `npm install`.
2. Build the native parts with `runtime\build.bat` (needs Visual Studio C++ tools).
3. Run `node server.js`.

SteamVR-only games also need [OpenComposite](https://gitlab.com/znixian/OpenOVR) in `runtime\OpenComposite`. It is not included here.
The headset microphone needs [VB-CABLE](https://vb-audio.com/Cable/).

## Mods
The default catalog is https://github.com/joh71022-cmyk/arclink-mods . `mods-catalog.sample.json` shows the format.
