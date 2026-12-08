#pragma once

#include <wrl/client.h>


#include <memory> // for std::unique_ptr
#include <atomic> // for std::atomic
#include <cstdint> // for std::int32_t, std::uint32_t, std::uint64_t

#include "CommonTypes.h"
#include "FrameLease.h"

class CaptureFramePool;
class D3D11RenderEngine;
class D3D11DuplicateThread;

using FrameCallback = void(*)(void* userData);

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

	// 초기화 후 Idle에서 시작한다. 반환값은 스레드 생성 성공 여부다.
	// StopThread 이후에는 Shutdown/Initialize가 필요하다. 콜백에서 정지하지 않는다.
	D3D11_DUPLICATE_ENGINE_API bool StartThread();
	D3D11_DUPLICATE_ENGINE_API void StopThread();

	// 풀은 항상 NT 공유 텍스처로 생성된다.
	// 소비자는 OpenSharedResource1과 keyed mutex 키 0을 사용한다.
	D3D11_DUPLICATE_ENGINE_API std::uint32_t GetFramePoolCount() const;
	D3D11_DUPLICATE_ENGINE_API HANDLE GetFramePoolSharedHandle(std::uint32_t slot) const;

	// GPU 복사가 완료된 프레임을 발행한 뒤 캡처 스레드에서 호출한다.
	// 알림 자체는 프레임 사용권을 전달하지 않는다. 필요하면 별도로 획득한다.
	// 콜백은 짧게 처리하고, 예외를 밖으로 전달하지 않는다.
	// userData는 캡처 스레드 종료까지 유효해야 한다.
	// 두 콜백 등록 함수는 수명 호출과 같은 호스트 스레드에서 호출한다.
	// 스레드 객체가 있으면 등록 변경을 거부하고 DXGI_ERROR_INVALID_CALL을 기록한다.
	D3D11_DUPLICATE_ENGINE_API void SetFrameCaptureCallback(FrameCallback funcCallback, void* userData);

	// 접근/장치 상실 시 Faulted로 전환하고 통지한다. 자동 복구하지 않는다.
	D3D11_DUPLICATE_ENGINE_API void SetCaptureEventCallback(CaptureEventCallback funcCallback, void* userData);

	// 최신 프레임의 사용권을 반환한다. 획득 실패 시 빈 객체를 반환한다.
	// 이 스레드가 보유한 사용권은 Shutdown 호출 전에 반납해야 한다.
	[[nodiscard]] D3D11_DUPLICATE_ENGINE_API FrameLease AcquireLatestFrame();

	// 초기화 또는 실행 중 기록된 마지막 오류를 조회한다.
	D3D11_DUPLICATE_ENGINE_API HRESULT GetLastCaptureError() const;

	// 초기화 시 지정한 목표 캡처 FPS.
	D3D11_DUPLICATE_ENGINE_API std::uint64_t GetTargetFps() const;

	// 상태 / 설정 조회
	bool IsInitialized() const { return m_initialized.load(); }
	D3D11_DUPLICATE_ENGINE_API CaptureState GetCaptureState() const;
	bool IsFaulted() const { return GetCaptureState() == CaptureState::Faulted; }

	D3D11_DUPLICATE_ENGINE_API bool IsImmediateContextGateEnabled() const;

	// 현재 장치 어댑터의 모니터 수. 초기화 전에는 0을 반환한다.
	D3D11_DUPLICATE_ENGINE_API std::uint32_t GetOutputCount() const;

	// 해상도 변경은 Shutdown 후 Initialize로 적용한다.
	D3D11_DUPLICATE_ENGINE_API std::uint32_t GetOutputWidth();
	D3D11_DUPLICATE_ENGINE_API std::uint32_t GetOutputHeight();

	D3D11_DUPLICATE_ENGINE_API ID3D11Device1* GetD3DDevice();

private:
	friend class D3D11DuplicateThread;

	// DXGI에서 빌린 캡처 결과다. 텍스처는 엔진의 ReleaseFrame까지 유효하다.
	struct CaptureFrameResult
	{
		ID3D11Texture2D* texture = nullptr;
		DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
		bool desktopUpdated = false;
	};

	// 초기화 / 리소스 관리
	HRESULT InitializeDuplication(std::uint32_t outputIndex);

	bool CreateFrameResources();
	void DestroyFrameResources();

	// 캡처 루프: 캡처 스레드 전용.
	void ProcessCaptureFrame();

	bool AcquireFrame(UINT timeout_ms, CaptureFrameResult& outResult);
	HRESULT ReleaseFrame();

	// GPU 복사가 완료된 슬롯만 발행한다. S_OK: 발행, S_FALSE: 미발행, 실패 HRESULT: 오류.
	HRESULT CopyCaptureTextureToPool(
		ID3D11Texture2D* capturedTexture,
		const DXGI_OUTDUPL_FRAME_INFO& frameInfo);

	// S_OK: 복사 완료, S_FALSE: 정지 요청, 실패 HRESULT: GPU 오류 또는 시간 초과.
	HRESULT WaitForFrameSlotCopy(std::int32_t slotId);

	// 상태 / 이벤트 / 오류 기록
	void SetCaptureState(CaptureState state);
	void NotifyEvent(CaptureEventCode code, HRESULT hr);
	void RecordError(HRESULT hr);

	void EnterFaulted(CaptureEventCode code, HRESULT hr);

	// 정지 요청으로 대기가 중단되면 false. 캡처 스레드 전용.
	bool SleepUnlessStopping(std::uint32_t milliseconds);

private:
	// 초기화 시 설정
	std::atomic<bool> m_initialized{ false };

	// lifecycle 및 콜백 등록 호출은 호스트 한 스레드에서 직렬화한다.
	// StopThread 이후에는 Shutdown/Initialize를 거쳐야 다시 시작할 수 있다.
	// 현재 초기화 회차에서 시작했거나 정지하여 재시작할 수 없는지 표시한다.
	bool m_startConsumed = false;
	std::unique_ptr<CaptureFramePool> m_capturePool;

	// D3D / DXGI 리소스
	// 호스트 소유 엔진을 빌려 사용한다. 여기서 삭제하지 않는다.
	D3D11RenderEngine* m_D3D11Engine = nullptr;

	Microsoft::WRL::ComPtr<IDXGIOutput1> m_dxgiOutput;
	Microsoft::WRL::ComPtr<IDXGIOutputDuplication> m_deskDupl;

	DXGI_OUTDUPL_DESC m_duplDesc = {};
	DXGI_OUTPUT_DESC m_outputDesc = {};


	// 초기화 시 설정한 목표 FPS.
	std::atomic<std::uint64_t> m_captureFPS{ 0 };

	// 상태 / 마지막 오류
	std::atomic<CaptureState> m_captureState{ CaptureState::Idle };
	std::atomic<HRESULT> m_lastError{ S_OK };

	// 캡처 스레드 전용 상태
	Microsoft::WRL::ComPtr<ID3D11Texture2D> m_capturedTexture;
	bool m_frameAcquired = false;

	// 캡처 스레드 / 콜백
	std::unique_ptr<D3D11DuplicateThread> m_duplicateThread;

	FrameCallback m_frameCallback = nullptr;
	void* m_userData = nullptr;

	CaptureEventCallback m_eventCallback = nullptr;
	void* m_eventUserData = nullptr;
};
