# SwiftCap

SwiftCap records the primary Windows display to H.264 MP4 using Direct3D 11 desktop duplication and Media Foundation.

Download SwiftCap.exe from Releases. Open it, choose video settings, then press F9 to start or stop. Recordings are saved under Videos\SwiftCap. The Cursor switch controls the separate Windows pointer overlay. Microphone and System sound can be enabled independently before recording. SwiftCap uses the default Windows input and output devices and mixes the enabled sources into one stereo AAC track. Both audio switches default to off.

The app offers native resolution, 720p, 1080p, 1440p, and 4K. Output above the source size is upscaled. Available frame rates are limited by the display refresh rate, and encoding performance depends on the GPU and output settings.

## Build

Use an x64 LLVM-MinGW toolchain on Windows.

```powershell
windres SwiftCap.rc -O coff -o SwiftCap.res
clang++ -std=c++17 -O2 -static -s -municode -mwindows -D_WIN32_WINNT=0x0A00 recorder.cpp SwiftCap.res -o SwiftCap.exe -ld3d11 -ldxgi -lmfplat -lmfreadwrite -lmfuuid -lole32 -lgdi32 -lshell32 -lwinmm -ldwmapi -luuid -lgdiplus -lshlwapi -lshlwapi
```
