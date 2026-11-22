# D3D11DuplicateEngine

## 프로젝트 설명

DXGI Desktop Duplication API를 사용하는 화면 캡처 DLL이다. 데스크톱 프레임을 Direct3D 11 텍스처로 제공하며, 공유 텍스처와 화면 변경 영역 및 포인터 정보를 지원한다.

## 빌드 환경

- Windows 10 또는 11 x64 및 Windows SDK
- Visual Studio 2026의 **C++를 사용한 데스크톱 개발** 워크로드와 MSVC v145
- C++20

## 저장소 배치와 빌드

다음 폴더를 같은 상위 폴더에 배치한다.

```text
Module/
├─ Core/
├─ D3D11Engine/
├─ D3D11EngineInterface/
└─ D3D11DuplicateEngine/
```

Visual Studio 2026에서 `D3D11DuplicateEngine.sln`을 열고 `Debug|x64` 또는 `Release|x64`로 빌드한다. 결과 DLL은 솔루션의 `x64/Debug/` 또는 `x64/Release/`에 생성된다.
