# D3D11DuplicateEngine

**English** · [한국어](README.ko.md)

![C++20](https://img.shields.io/badge/C%2B%2B20-00599C?style=flat-square&logo=cplusplus&logoColor=white)
![Direct3D 11](https://img.shields.io/badge/Direct3D%2011-107C41?style=flat-square)
![DXGI](https://img.shields.io/badge/DXGI-107C41?style=flat-square)
![Desktop Duplication](https://img.shields.io/badge/Desktop%20Duplication-107C41?style=flat-square)
[![MIT License](https://img.shields.io/badge/License-MIT-238636?style=flat-square)](LICENSE.txt)

D3D11DuplicateEngine captures a Windows display with the DXGI Desktop Duplication API. It publishes frames as shared Direct3D 11 textures for preview or encoding.

## Features and API

| API | Purpose |
|---|---|
| [D3D11DuplicateEngine](D3D11DuplicateEngine/D3D11DuplicateEngine.h) | Configure capture, run the capture thread and receive frame notifications. |
| [CommonTypes](D3D11DuplicateEngine/CommonTypes.h) | Configure capture and handle state changes and errors. |
| [FrameLease](D3D11DuplicateEngine/FrameLease.h) | Keep a frame slot in use while a consumer reads the texture. |

## Requirements

- Windows 10 or 11 x64 and the Windows SDK
- Visual Studio 2026 with **Desktop development with C++**, C++20 and MSVC v145
- A Direct3D 11 capable graphics device for rendering or capture
- No additional third-party SDK or custom environment variable is required.

## Build

Clone the following dependencies alongside `D3D11DuplicateEngine` under a directory named `Module`. [Core](https://github.com/KommyButterCream/Core) · [D3D11Engine](https://github.com/KommyButterCream/D3D11Engine)

```text
Module/
├─ Core/
├─ D3D11Engine/
└─ D3D11DuplicateEngine/
```

From the repository root, build [D3D11DuplicateEngine.sln](D3D11DuplicateEngine.sln) in **Developer PowerShell for VS 2026**.

```powershell
msbuild D3D11DuplicateEngine.sln /p:Configuration=Release /p:Platform=x64 /p:PreferredToolArchitecture=x64
```

**Output** · `x64/Release/D3D11DuplicateEngine.dll`

For a debug build, replace `Release` with `Debug` in the command and output path.

## Integration

Link `D3D11DuplicateEngine.lib` from the output directory and place `D3D11DuplicateEngine.dll` next to the application executable.

1. Call `Initialize` with a D3D11 device and `CaptureConfig`. Share the same context gate with all users of a shared immediate context.
2. Set the frame callback and call `StartThread`. A notification carries no frame ownership. Call `AcquireLatestFrame` to obtain a lease.
3. Call `StopThread` outside the callback, drain consumer queues and release outstanding leases before `Shutdown`. Initialize again before restarting.

## Related project

[HoloLink](https://github.com/KommyButterCream/HoloLink) · [ServerSession.cpp](https://github.com/KommyButterCream/HoloLink/blob/main/src/HoloLink.Runtime/ServerSession.cpp)

See how HoloLink acquires separate frame leases for preview and encoding.

## License

[MIT](LICENSE.txt) · Copyright (c) 2026 RYLYNN
