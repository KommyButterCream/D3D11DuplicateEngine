#pragma once

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <stdint.h> // for uint32_t, uint64_t

// 캡처된 프레임의 결과물
struct CaptureFrameResult
{
	ID3D11Texture2D* texture = nullptr;      // 캡처된 텍스처
	DXGI_OUTDUPL_FRAME_INFO frameInfo = {};   // 프레임 갱신 시각 등 DXGI 정보

	// 데스크톱 이미지가 실제로 갱신되었는가(frameInfo.LastPresentTime != 0).
	// false 면 마우스만 움직인 것이고 화면 내용은 직전 프레임과 같다.
	bool desktopUpdated = false;
};

// 캡처 파이프라인의 진행 상태.
enum class CaptureState : uint32_t
{
	Idle = 0,
	Running = 1,
	Faulted = 3, // 기존 호스트 ABI 값을 유지한다. 2는 사용하지 않는다.
};

enum class CaptureEventCode : uint32_t
{
	None = 0,
	AccessLost = 1,
	DeviceRemoved = 5,
	Faulted = 7,
};

// 캡처 스레드에서 호출된다. 블로킹 작업을 하면 안 된다.
using CaptureEventCallback = void(*)(CaptureEventCode code, HRESULT hr, void* userData);

struct CaptureStats
{
	uint64_t capturedFrames = 0;        // 풀/공유 텍스처에 실제로 발행한 프레임
	uint64_t skippedFrames = 0;         // 화면 변화가 없어 발행을 건너뛴 프레임
	uint64_t droppedFrames = 0;         // 소비자가 밀려 버린 프레임
	uint64_t timeoutCount = 0;          // AcquireNextFrame 타임아웃 횟수
	uint64_t accessLostCount = 0;       // duplication 접근 상실 횟수
	uint64_t invalidReleaseCount = 0;   // 잘못된 핸들 반납 횟수(호출자 버그 지표)
	HRESULT lastError = S_OK;
};

// 공유 프레임 풀의 keyed mutex 규약.
//
// 키를 하나만 쓴다. 생산자 키 / 소비자 키를 번갈아 쓰는 방식은 두 쪽이
// 반드시 짝을 맞춰 주고받을 때만 성립하는데, 이 풀은 latest-only 로
// 소비되어 "소비자가 손도 대지 않은 채 버려지는 프레임" 이 정상 경로다.
// 그때 키가 소비자 쪽에 걸린 채 남아 그 슬롯이 영구히 죽는다.
//
// 논리적 소유권은 CaptureFramePoolState의 lease가 관리한다.
// keyed mutex는 서로 다른 device의 GPU 접근을 직렬화한다.
constexpr UINT64 FRAME_POOL_MUTEX_KEY = 0;

// 잡지 못하면 그 프레임을 버린다. INFINITE 는 쓰지 않는다 —
// 이 구조를 도입한 이유 자체가 무기한 대기를 없애는 것이었다.
constexpr DWORD FRAME_POOL_MUTEX_TIMEOUT_MS = 100;
struct CapturedFrameSlot
{
	ID3D11Texture2D* texture = nullptr;
	
	// 초기화된 슬롯은 NT 공유 핸들과 keyed mutex를 보유한다.
	//
	// sharedHandle 은 소비자가 OpenSharedResource1 로 열어 갈 핸들이고,
	// keyedMutex 는 이 텍스처를 건드리는 모든 디바이스가 공유하는 동기화
	// 객체다. 우리 쪽 CopyResource 도 반드시 이걸 잡고 해야 한다 —
	// 한쪽만 지키면 지키지 않는 것과 같다.
	HANDLE sharedHandle = nullptr;
	IDXGIKeyedMutex* keyedMutex = nullptr;
	ID3D11Query* copyDoneQuery = nullptr;
	DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
};

// 복사는 소유권 추가가 아니다. 획득한 lease마다 정확히 한 번 반납한다.
struct CapturedFrameHandle
{
	ID3D11Texture2D* texture = nullptr;
	LONG slotId = -1;
	uint64_t frameId = 0ULL;
	uint64_t generation = 0;
	uint64_t leaseId = 0;
};
