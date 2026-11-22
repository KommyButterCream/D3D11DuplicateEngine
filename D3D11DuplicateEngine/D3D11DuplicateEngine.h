#pragma once

#ifdef BUILD_D3D11_DUPLICATE_ENGINE
#define D3D11_DUPLICATE_ENGINE_API __declspec(dllexport)
#else
#define D3D11_DUPLICATE_ENGINE_API __declspec(dllimport)
#endif

#include <stdint.h>
#include "CommonTypes.h"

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
	D3D11DuplicateEngine() = default;
	~D3D11DuplicateEngine();

	// 초기화 전 설정: Initialize 이후에는 false를 반환한다.
	// 외부 엔진의 게이트 설정은 명시적으로 변경하지 않으면 그대로 따른다.
	bool SetImmediateContextGateEnabled(bool enabled);

	// GPU 복사 완료 대기. 기본값 true이며, 끄면 복사 중인 텍스처를 읽을 수 있다.
	bool SetWaitForFrameCopyCompletion(bool enabled);

	// 다른 디바이스와 풀을 공유한다. 기본값 false, Initialize 전에 설정한다.
	// 소비자는 슬롯별 핸들을 OpenSharedResource1으로 열고, 접근 시
	// IDXGIKeyedMutex를 사용해야 한다(키 0, CommonTypes.h 참고).
	bool SetFramePoolSharable(bool enabled);

	// 초기화 / 종료
	bool Initialize(D3D11RenderEngine* D3D11Engine = nullptr, uint32_t outputIndex = 0);
	void Shutdown();

	// 프레임 풀 공유 핸들
	uint32_t GetFramePoolCount() const;
	HANDLE GetFramePoolSharedHandle(uint32_t slot) const;

	// 캡처 스레드 제어
	bool StartThread();
	void StopThread();

	// 프레임 발행 직후 캡처 스레드에서 호출된다.
	void SetFrameCaptureCallback(FrameCallback funcCallback, void* userData);

	// 접근 상실, 재연결, 디바이스 및 해상도 변경을 통지한다.
	void SetCaptureEventCallback(CaptureEventCallback funcCallback, void* userData);

	// 프레임 사용 후 ReleaseLatestFrameHandle로 반납한다.
	CapturedFrameHandle GetLatestFrameHandle();
	void ReleaseLatestFrameHandle(CapturedFrameHandle& handle);

	// 통계 / 진단
	CaptureStats GetStats() const;
	void ResetStats();

#if defined(_DEBUG)
	// 다음 캡처 반복에서 접근 상실을 재현하는 테스트용 훅.
	void DebugSimulateAccessLoss();
#endif

	// 런타임 설정: 화면 내용이 같으면 복사와 발행을 생략한다(기본값 true).
	// 포인터만 바뀐 프레임도 받아야 하면 false로 설정한다.
	void SetSkipUnchangedFrames(bool enabled);
	bool IsSkipUnchangedFramesEnabled() const;

	// 목표 캡처 FPS. 0은 무제한.
	void SetTargetFps(uint64_t fps);
	uint64_t GetTargetFps() const;

	// 상태 / 설정 조회
	bool IsInitialized() const { return m_initialized; }
	CaptureState GetCaptureState() const;
	bool IsFaulted() const { return GetCaptureState() == CaptureState::Faulted; }
	uint64_t GetDroppedFrameCount();

	bool IsImmediateContextGateEnabled() const;
	bool IsWaitForFrameCopyCompletionEnabled() const { return m_waitForFrameCopyCompletion; }
	bool IsFramePoolSharable() const { return m_framePoolSharable; }

	// 모니터 수. Initialize 전에도 조회할 수 있다.
	uint32_t GetOutputCount() const;

	// ModeChanged 통지를 받으면 해상도를 다시 조회해야 한다.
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
	void ReleaseFrame();

	// 커서 변경분을 누적한다.
	bool UpdateMouseInfo(DXGI_OUTDUPL_FRAME_INFO& frameInfo);
	bool UpdateDirtyMoveInfo(DXGI_OUTDUPL_FRAME_INFO& frameInfo, CaptureFrameResult& outResult);

	// 사용 가능한 슬롯이 없으면 프레임을 버린다.
	void CopyCaptureTextureToPool(ID3D11Texture2D* capturedTexture, const DXGI_OUTDUPL_FRAME_INFO& frameInfo, const PTR_INFO& mouseInfo);
	bool WaitForFrameSlotCopy(CapturedFrameSlot& frameSlot);

	LONG64 GetLatestFrameID();
	LONG GetLatestFrameSlotID();

	// 상태 / 이벤트 / 장애 복구
	void SetCaptureState(CaptureState state);
	void NotifyEvent(CaptureEventCode code, HRESULT hr);
	void RecordError(HRESULT hr);

	bool IsDeviceLost() const;
	void EnterReconnecting(HRESULT hr);
	void EnterFaulted(CaptureEventCode code, HRESULT hr);
	void BackoffReconnectDelay();
	// 자체 생성한 엔진만 복구한다. 외부 엔진의 디바이스 상실은 Faulted로 처리한다.
	bool RecreateLostDevice();
	void RecoverDuplication();

	// 정지 요청으로 대기가 중단되면 false. 캡처 스레드 전용.
	bool SleepUnlessStopping(uint32_t milliseconds);

private:
	// 초기화 시 설정
	bool m_initialized = false;

	// 커서 및 dirty/move 메타데이터 수집은 현재 설정 API를 제공하지 않는다.
	bool m_useMouseInfo = false;
	bool m_useMoveDiryInfo = false;

	bool m_ownsD3D11Engine = false;

	bool m_immediateContextGateEnabled = false;
	bool m_immediateContextGateSettingExplicit = false;

	bool m_waitForFrameCopyCompletion = true;

	bool m_framePoolSharable = false;

	uint32_t m_outputIndex = 0;

	// D3D / DXGI 리소스
	D3D11RenderEngine* m_D3D11Engine = nullptr;

	IDXGIOutput1* m_dxgiOutput = nullptr;
	IDXGIOutputDuplication* m_deskDupl = nullptr;

	DXGI_OUTDUPL_DESC m_duplDesc = {};
	DXGI_OUTPUT_DESC m_outputDesc = {};

	// 슬롯 순환에 비트 마스크를 사용하므로 개수는 2의 거듭제곱이어야 한다.
	static constexpr size_t POOL_COUNT = 4;
	static_assert((POOL_COUNT & (POOL_COUNT - 1)) == 0, "Pool count must be power of two");
	CapturedFrameSlot m_framePool[POOL_COUNT];

	uint32_t m_frameWidth = 0;
	uint32_t m_frameHeight = 0;

	// 런타임 설정과 발행 정보, 통계, 상태를 서로 다른 캐시 라인에 둔다.
	alignas(64) volatile LONG64 m_captureFPS = 0;
	volatile LONG m_skipUnchangedFrames = TRUE;

	// 캡처 스레드가 발행하고 소비자가 읽는다. 미발행 슬롯은 -1.
	alignas(64) volatile LONG64 m_latestFrameId = 0;
	volatile LONG m_latestFrameSlotId = -1;

	// 통계 카운터
	alignas(64) volatile LONG64 m_capturedFrameCount = 0;

	volatile LONG64 m_skippedFrameCount = 0;

	volatile LONG64 m_droppedFrameCount = 0;

	volatile LONG64 m_timeoutCount = 0;

	volatile LONG64 m_accessLostCount = 0;

	volatile LONG64 m_reconnectCount = 0;

	volatile LONG64 m_deviceRecreateCount = 0;

	volatile LONG64 m_invalidReleaseCount = 0;

	// 상태 / 마지막 오류
	alignas(64) volatile LONG m_captureState = static_cast<LONG>(CaptureState::Idle);
	volatile LONG m_lastError = S_OK;

	// 캡처 스레드 전용 상태
	ID3D11Texture2D* m_capturedTexture = nullptr;
	bool m_frameAcquired = false;

	BYTE* m_metaDataBuffer = nullptr;
	UINT m_metaDataSize = 0;

	PTR_INFO m_mouseInfo = {};

	uint32_t m_reconnectAttempt = 0;
	uint32_t m_reconnectDelay_ms = 0;
	bool m_deviceRemovedNotified = false;

	// 캡처 스레드 / 콜백
	D3D11DuplicateThread* m_duplicateThread = nullptr;

	FrameCallback m_frameCallback = nullptr;
	void* m_userData = nullptr;

	CaptureEventCallback m_eventCallback = nullptr;
	void* m_eventUserData = nullptr;
};

#pragma warning(pop)
