#pragma once

#ifdef BUILD_D3D11_DUPLICATE_ENGINE
#define D3D11_DUPLICATE_ENGINE_API __declspec(dllexport)
#else
#define D3D11_DUPLICATE_ENGINE_API __declspec(dllimport)
#endif

#include <stdint.h> // for uint32_t, uint64_t
#include "CommonTypes.h"

class CaptureFramePoolState;
class D3D11RenderEngine;
class D3D11DuplicateThread;
struct IDXGIOutput1;
struct IDXGIOutputDuplication;

using FrameCallback = void(*)(void* userData);

// alignas(64)에 의한 패딩 경고를 억제한다.
#pragma warning(push)
#pragma warning(disable: 4324)

class D3D11_DUPLICATE_ENGINE_API D3D11DuplicateEngine
{
public:
	D3D11DuplicateEngine();
	~D3D11DuplicateEngine();
	D3D11DuplicateEngine(const D3D11DuplicateEngine&) = delete;
	D3D11DuplicateEngine& operator=(const D3D11DuplicateEngine&) = delete;

	// lifecycle과 콜백 등록은 호스트 스레드에서 직렬화한다.
	// 콜백에서 StopThread/Shutdown/삭제를 호출하지 않는다.
	// Shutdown은 모든 lease 반납을 기다린다. 먼저 소비자를 중지/배출해야 한다.
	// 외부 엔진은 Shutdown이 끝날 때까지 장치와 gate를 유지해야 한다.
	// 초기화 / 종료
	bool Initialize(D3D11RenderEngine* D3D11Engine = nullptr, uint32_t outputIndex = 0, uint64_t targetFps = 60);
	void Shutdown();

	// 풀은 항상 NT 공유 텍스처로 생성된다.
	// 소비자는 OpenSharedResource1과 keyed mutex 키 0을 사용한다.
	uint32_t GetFramePoolCount() const;
	HANDLE GetFramePoolSharedHandle(uint32_t slot) const;

	// 캡처 스레드 제어
	bool StartThread();
	void StopThread();

	// 프레임 발행 직후 캡처 스레드에서 호출된다.
	void SetFrameCaptureCallback(FrameCallback funcCallback, void* userData);

	// 접근/장치 상실 시 Faulted로 전환하고 통지한다. 자동 복구하지 않는다.
	void SetCaptureEventCallback(CaptureEventCallback funcCallback, void* userData);

	// 프레임 사용 후 ReleaseLatestFrameHandle로 반납한다.
	CapturedFrameHandle GetLatestFrameHandle();
	void ReleaseLatestFrameHandle(CapturedFrameHandle& handle);

	// 통계 / 진단
	CaptureStats GetStats() const;

	// 초기화 시 지정한 목표 캡처 FPS.
	uint64_t GetTargetFps() const;

	// 상태 / 설정 조회
	bool IsInitialized() const { return ::ReadAcquire(&m_initialized) != FALSE; }
	CaptureState GetCaptureState() const;
	bool IsFaulted() const { return GetCaptureState() == CaptureState::Faulted; }

	bool IsImmediateContextGateEnabled() const;

	// 현재 장치 어댑터의 모니터 수. 초기화 전에는 0을 반환한다.
	uint32_t GetOutputCount() const;

	// 해상도 변경은 Shutdown 후 Initialize로 적용한다.
	uint32_t GetOutputWidth();
	uint32_t GetOutputHeight();

	ID3D11Device1* GetD3DDevice();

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

	bool m_ownsD3D11Engine = false;

	// lifecycle 호출은 호스트 한 스레드에서 직렬화한다.
	// StopThread 이후에는 Shutdown/Initialize를 거쳐야 다시 시작할 수 있다.
	bool m_started = false;
	CaptureFramePoolState* m_poolState = nullptr;

	// D3D / DXGI 리소스
	D3D11RenderEngine* m_D3D11Engine = nullptr;

	IDXGIOutput1* m_dxgiOutput = nullptr;
	IDXGIOutputDuplication* m_deskDupl = nullptr;

	DXGI_OUTDUPL_DESC m_duplDesc = {};
	DXGI_OUTPUT_DESC m_outputDesc = {};

	static constexpr size_t POOL_COUNT = 4;
	CapturedFrameSlot m_framePool[POOL_COUNT];

	uint32_t m_frameWidth = 0;
	uint32_t m_frameHeight = 0;

	// FPS 설정, 통계, 상태를 서로 다른 캐시 라인에 둔다.
	alignas(64) volatile LONG64 m_captureFPS = 0;

	// 통계 카운터
	alignas(64) volatile LONG64 m_capturedFrameCount = 0;

	volatile LONG64 m_skippedFrameCount = 0;

	volatile LONG64 m_droppedFrameCount = 0;

	volatile LONG64 m_timeoutCount = 0;

	volatile LONG64 m_accessLostCount = 0;

	volatile LONG64 m_invalidReleaseCount = 0;

	// 상태 / 마지막 오류
	alignas(64) volatile LONG m_captureState = static_cast<LONG>(CaptureState::Idle);
	volatile LONG m_lastError = S_OK;

	// 캡처 스레드 전용 상태
	ID3D11Texture2D* m_capturedTexture = nullptr;
	bool m_frameAcquired = false;

	// 캡처 스레드 / 콜백
	D3D11DuplicateThread* m_duplicateThread = nullptr;

	FrameCallback m_frameCallback = nullptr;
	void* m_userData = nullptr;

	CaptureEventCallback m_eventCallback = nullptr;
	void* m_eventUserData = nullptr;
};

#pragma warning(pop)
