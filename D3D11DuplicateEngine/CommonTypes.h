#pragma once

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <stdint.h> // for uint32_t, uint64_t
#include <cstdint> // for std::uint32_t, std::uint64_t
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

// 실행 중 변경하지 않는다. 설정 변경은 종료 후 재초기화로 적용한다.
struct CaptureConfig
{
	std::uint32_t outputIndex = 0;
	std::uint64_t targetFps = 60;
};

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

// nullptr 을 빈 값으로 사용하는 NT 공유 HANDLE 의 소유 타입
// 복사 금지, 소멸할 때 보유한 Handle 을 자동으로 닫는다.
using SharedTextureHandle = Microsoft::WRL::Wrappers::HandleT<Microsoft::WRL::Wrappers::HandleTraits::HANDLENullTraits>;

struct CapturedFrameSlot
{
	SharedTextureHandle sharedHandle;

	Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
	Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyedMutex;
	Microsoft::WRL::ComPtr<ID3D11Query> copyDoneQuery;

	DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
};

// 구조체 복사는 사용권 추가가 아니다.
// 획득한 핸들마다 정확히 한 번 반납하며, 반납 후 texture를 사용하지 않는다.
struct CapturedFrameHandle
{
	ID3D11Texture2D* texture = nullptr;
	LONG slotId = -1;
	uint64_t frameId = 0ULL;
	uint64_t generation = 0;
	uint64_t leaseId = 0;
};
