# D3D11DuplicateEngine

[English](README.md) · **한국어**

![C++20](https://img.shields.io/badge/C%2B%2B20-00599C?style=flat-square&logo=cplusplus&logoColor=white)
![Direct3D 11](https://img.shields.io/badge/Direct3D%2011-107C41?style=flat-square)
![DXGI](https://img.shields.io/badge/DXGI-107C41?style=flat-square)
![Desktop Duplication](https://img.shields.io/badge/Desktop%20Duplication-107C41?style=flat-square)
[![MIT License](https://img.shields.io/badge/License-MIT-238636?style=flat-square)](LICENSE.txt)

D3D11DuplicateEngine은 DXGI Desktop Duplication API로 Windows 디스플레이를 캡처합니다. 미리보기나 인코딩에 사용할 수 있도록 프레임을 Direct3D 11 공유 텍스처로 제공합니다.

## 주요 기능과 API

| API | 역할 |
|---|---|
| [D3D11DuplicateEngine](D3D11DuplicateEngine/D3D11DuplicateEngine.h) | 캡처를 설정하고 캡처 스레드를 실행하며 새 프레임 알림을 받습니다. |
| [CommonTypes](D3D11DuplicateEngine/CommonTypes.h) | 캡처 옵션을 설정하고 상태 변경과 오류를 처리합니다. |
| [FrameLease](D3D11DuplicateEngine/FrameLease.h) | 소비자가 텍스처를 읽는 동안 프레임 슬롯을 유지합니다. |

## 요구 사항

- Windows 10 또는 11 x64 및 Windows SDK
- Visual Studio 2026의 **C++를 사용한 데스크톱 개발** 워크로드, C++20 및 MSVC v145
- 렌더링 또는 캡처 시 Direct3D 11을 지원하는 그래픽 장치
- 별도 외부 SDK 설치나 사용자 환경변수 설정은 필요하지 않습니다.

## 빌드

이름이 `Module`인 폴더 아래에 `D3D11DuplicateEngine`과 다음 의존 저장소를 나란히 배치하세요. [Core](https://github.com/KommyButterCream/Core) · [D3D11Engine](https://github.com/KommyButterCream/D3D11Engine)

```text
Module/
├─ Core/
├─ D3D11Engine/
└─ D3D11DuplicateEngine/
```

저장소 루트에서 **VS 2026용 개발자 PowerShell**을 열어 [D3D11DuplicateEngine.sln](D3D11DuplicateEngine.sln)을 빌드합니다.

```powershell
msbuild D3D11DuplicateEngine.sln /p:Configuration=Release /p:Platform=x64 /p:PreferredToolArchitecture=x64
```

**빌드 결과** · `x64/Release/D3D11DuplicateEngine.dll`

디버그 빌드는 명령과 출력 경로에서 `Release`를 `Debug`로 바꾸세요.

## 사용 방법

출력 폴더의 `D3D11DuplicateEngine.lib`를 링크하고 `D3D11DuplicateEngine.dll`을 앱 실행 파일 옆에 배치합니다.

1. D3D11 장치와 `CaptureConfig`를 `Initialize`에 전달합니다. 즉시 컨텍스트를 여러 곳에서 사용하면 동일한 게이트를 공유하세요.
2. 프레임 콜백을 설정하고 `StartThread`를 호출합니다. 알림만으로는 프레임 사용권이 생기지 않으므로 `AcquireLatestFrame`으로 사용권을 얻습니다.
3. 콜백 밖에서 `StopThread`를 호출하고 소비 큐를 비운 뒤 사용권을 모두 반납하고 `Shutdown`을 호출합니다. 다시 시작하려면 재초기화합니다.

## 관련 프로젝트

[HoloLink](https://github.com/KommyButterCream/HoloLink) · [ServerSession.cpp](https://github.com/KommyButterCream/HoloLink/blob/main/src/HoloLink.Runtime/ServerSession.cpp)

HoloLink가 미리보기와 인코딩용 프레임 사용권을 각각 획득하는 예입니다.

## 라이선스

[MIT](LICENSE.txt) · Copyright (c) 2026 RYLYNN
