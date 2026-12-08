#pragma once

#ifdef BUILD_D3D11_DUPLICATE_ENGINE
#define D3D11_DUPLICATE_ENGINE_API __declspec(dllexport)
#else
#define D3D11_DUPLICATE_ENGINE_API __declspec(dllimport)
#endif

#include <stdint.h> // for uint32_t, uint64_t
#include "CommonTypes.h"
#include <wrl/client.h>

class CaptureFramePoolState;
class D3D11RenderEngine;
class D3D11DuplicateThread;
struct IDXGIOutput1;
struct IDXGIOutputDuplication;

using FrameCallback = void(*)(void* userData);

// alignas(64)에 의한 패딩 경고를 억제한다.
#pragma warning(push)
#pragma warning(disable: 4324)

// 소유 COM 타입은 내보내지 않고 외부 호출 함수만 DLL 경계로 공개한다.
class D3D11DuplicateEngine
{
public:
	D3D11_DUPLICATE_ENGINE_API D3D11DuplicateEngine();
	D3D11_DUPLICATE_ENGINE_API ~D3D11DuplicateEngine();
	D3D11DuplicateEngine(const D3D11DuplicateEngine&) = delete;
	D3D11DuplicateEngine& operator=(const D3D11DuplicateEngine&) = delete;

	// 호스트 소유의 캡처 전용 엔진을 사용하며 Shutdown 완료까지 유지해야 한다.
	// lifecycle과 콜백 등록은 호스트 스레드에서 직렬화한다.
	D3D11_DUPLICATE_ENGINE_API bool Initialize(D3D11RenderEngine& captureEngine, const CaptureConfig& config);
	// 콜백에서 호출하지 않는다. 소비 큐를 배출한 뒤 호출하며 남은 lease 반납을 기다린다.
	D3D11_DUPLICATE_ENGINE_API void Shutdown();

	// 풀은 항상 NT 공유 텍스처로 생성된다.
	// 소비자는 OpenSharedResource1과 keyed mutex 키 0을 사용한다.
	D3D11_DUPLICATE_ENGINE_API uint32_t GetFramePoolCount() const;
	D3D11_DUPLICATE_ENGINE_API HANDLE GetFramePoolSharedHandle(uint32_t slot) const;

	// 캡처 스레드 제어
	D3D11_DUPLICATE_ENGINE_API bool StartThread();
	D3D11_DUPLICATE_ENGINE_API void StopThread();

	// GPU 복사가 완료된 프레임을 발행한 뒤 캡처 스레드에서 호출한다.
	// 알림 자체는 프레임 사용권을 전달하지 않는다. 필요하면 별도로 획득한다.
	// 콜백은 짧게 처리하고, 예외를 밖으로 전달하지 않는다.
	// userData는 캡처 스레드 종료까지 유효해야 한다.
	D3D11_DUPLICATE_ENGINE_API void SetFrameCaptureCallback(FrameCallback funcCallback, void* userData);

	// 접근/장치 상실 시 Faulted로 전환하고 통지한다. 자동 복구하지 않는다.
	D3D11_DUPLICATE_ENGINE_API void SetCaptureEventCallback(CaptureEventCallback funcCallback, void* userData);

	// 획득한 핸들은 텍스처의 수명과 해당 슬롯의 사용권을 함께 유지한다.
	// 여러 소비자는 각각 별도로 핸들을 획득해야 한다.
	// 소비자는 texture를 직접 Release하지 않고 핸들 전체를 반납한다.
	// 비동기 소비자는 소스 텍스처 사용이 끝나는 시점까지 핸들을 보관한다.
	D3D11_DUPLICATE_ENGINE_API CapturedFrameHandle GetLatestFrameHandle();

	D3D11_DUPLICATE_ENGINE_API void ReleaseLatestFrameHandle(CapturedFrameHandle& handle);

	// 초기화 또는 실행 중 기록된 마지막 오류를 조회한다.
	D3D11_DUPLICATE_ENGINE_API HRESULT GetLastCaptureError() const;

	// 초기화 시 지정한 목표 캡처 FPS.
	D3D11_DUPLICATE_ENGINE_API uint64_t GetTargetFps() const;

	// 상태 / 설정 조회
	bool IsInitialized() const { return ::ReadAcquire(&m_initialized) != FALSE; }
	D3D11_DUPLICATE_ENGINE_API CaptureState GetCaptureState() const;
	bool IsFaulted() const { return GetCaptureState() == CaptureState::Faulted; }

	D3D11_DUPLICATE_ENGINE_API bool IsImmediateContextGateEnabled() const;

	// 현재 장치 어댑터의 모니터 수. 초기화 전에는 0을 반환한다.
	D3D11_DUPLICATE_ENGINE_API uint32_t GetOutputCount() const;

	// 해상도 변경은 Shutdown 후 Initialize로 적용한다.
	D3D11_DUPLICATE_ENGINE_API uint32_t GetOutputWidth();
	D3D11_DUPLICATE_ENGINE_API uint32_t GetOutputHeight();

	D3D11_DUPLICATE_ENGINE_API ID3D11Device1* GetD3DDevice();

private:
	friend class D3D11DuplicateThread;

	// 초기화 / 리소스 관리
	HRESULT InitializeDuplication(uint32_t outputIndex);

	bool CreateFrameResources();
	void DestroyFrameResources();

	bool InitializeCaptureFramePool();
	void DestroyCaptureFramePool();

	// 캡처 루프: 캡처 스레드 전용.
	void ProcessCaptureFrame();

	bool AcquireFrame(UINT timeout_ms, CaptureFrameResult& outResult);
	HRESULT ReleaseFrame();

	enum class FramePublishResult
	{
		Published,
		Dropped,
		Cancelled,
		Failed
	};

	// GPU 복사가 완료된 슬롯만 발행한다.
	FramePublishResult CopyCaptureTextureToPool(
		ID3D11Texture2D* capturedTexture,
		const DXGI_OUTDUPL_FRAME_INFO& frameInfo,
		HRESULT& error);
	enum class FrameCopyWaitResult { Completed, Cancelled, TimedOut, Failed };
	FrameCopyWaitResult WaitForFrameSlotCopy(CapturedFrameSlot& frameSlot, HRESULT& error);

	// 상태 / 이벤트 / 오류 기록
	void SetCaptureState(CaptureState state);
	void NotifyEvent(CaptureEventCode code, HRESULT hr);
	void RecordError(HRESULT hr);

	void EnterFaulted(CaptureEventCode code, HRESULT hr);

	// 정지 요청으로 대기가 중단되면 false. 캡처 스레드 전용.
	bool SleepUnlessStopping(uint32_t milliseconds);

private:
	// 초기화 시 설정
	volatile LONG m_initialized = FALSE;

	// lifecycle 호출은 호스트 한 스레드에서 직렬화한다.
	// StopThread 이후에는 Shutdown/Initialize를 거쳐야 다시 시작할 수 있다.
	bool m_started = false;
	CaptureFramePoolState* m_poolState = nullptr;

	// D3D / DXGI 리소스
	// 호스트 소유 엔진을 빌려 사용한다. 여기서 삭제하지 않는다.
	D3D11RenderEngine* m_D3D11Engine = nullptr;

	Microsoft::WRL::ComPtr<IDXGIOutput1> m_dxgiOutput;
	Microsoft::WRL::ComPtr<IDXGIOutputDuplication> m_deskDupl;

	DXGI_OUTDUPL_DESC m_duplDesc = {};
	DXGI_OUTPUT_DESC m_outputDesc = {};

	static constexpr size_t POOL_COUNT = 4;
	CapturedFrameSlot m_framePool[POOL_COUNT];

	uint32_t m_frameWidth = 0;
	uint32_t m_frameHeight = 0;

	// 초기화 시 설정한 목표 FPS.
	alignas(64) volatile LONG64 m_captureFPS = 0;

	// 상태 / 마지막 오류
	alignas(64) volatile LONG m_captureState = static_cast<LONG>(CaptureState::Idle);
	volatile LONG m_lastError = S_OK;

	// 캡처 스레드 전용 상태
	Microsoft::WRL::ComPtr<ID3D11Texture2D> m_capturedTexture;
	bool m_frameAcquired = false;

	// 캡처 스레드 / 콜백
	D3D11DuplicateThread* m_duplicateThread = nullptr;

	FrameCallback m_frameCallback = nullptr;
	void* m_userData = nullptr;

	CaptureEventCallback m_eventCallback = nullptr;
	void* m_eventUserData = nullptr;
};

#pragma warning(pop)
