#pragma once

#include "D3D11DuplicateEngine.h"
#include "DuplicateThread.h"

#include <d3d11_3.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include <atomic> // for std::atomic
#include <cstdint> // for std::uint32_t, std::uint64_t
#include <memory> // for std::unique_ptr
#include <stop_token> // for std::stop_token

class CaptureFramePool;
class ID3D11ImmediateContextGate;

class D3D11DuplicateEngine_Impl
{
public:
	D3D11DuplicateEngine_Impl();
	~D3D11DuplicateEngine_Impl();
	D3D11DuplicateEngine_Impl(const D3D11DuplicateEngine_Impl&) = delete;
	D3D11DuplicateEngine_Impl& operator=(const D3D11DuplicateEngine_Impl&) = delete;

	bool Initialize(ID3D11Device* device, const CaptureConfig& config, ID3D11ImmediateContextGate* contextGate);
	void Shutdown();

	bool StartThread();
	void StopThread();

	std::uint32_t GetFramePoolCount() const noexcept;
	HANDLE GetFramePoolSharedHandle(std::uint32_t slot) const noexcept;

	void SetFrameCaptureCallback(FrameCallback funcCallback, void* userData) noexcept;

	void SetCaptureEventCallback(CaptureEventCallback funcCallback, void* userData) noexcept;

	[[nodiscard]] FrameLease AcquirePublishedFrame();

	HRESULT GetLastCaptureError() const noexcept;

	std::uint64_t GetTargetFps() const noexcept;

	bool IsInitialized() const noexcept
	{
		return m_initialized.load();
	}

	CaptureState GetCaptureState() const noexcept;

	bool IsFaulted() const noexcept
	{
		return GetCaptureState() == CaptureState::Faulted;
	}

	bool IsImmediateContextGateEnabled() const;

	std::uint32_t GetOutputCount() const;
	bool GetOutputDescription(DXGI_OUTPUT_DESC& description) const noexcept;

	std::uint32_t GetOutputWidth() const noexcept;
	std::uint32_t GetOutputHeight() const noexcept;

	ID3D11Device1* GetD3DDevice() const;

private:
	friend class DuplicateThread;

	// DXGI에서 빌린 캡처 결과다. 텍스처는 엔진의 ReleaseDxgiFrame까지 유효하다.
	struct CaptureFrameResult
	{
		ID3D11Texture2D* m_texture = nullptr;
		bool m_desktopUpdated = false;
	};

	// 초기화 / 리소스 관리
	HRESULT InitializeDuplication(ID3D11Device& device, std::uint32_t outputIndex);

	bool CreateFrameResources();
	void DestroyFrameResources();

	// 캡처 루프: 캡처 스레드 전용.
	void ProcessCaptureFrame(const std::stop_token& stopToken);

	bool AcquireNextDxgiFrame(UINT timeout_ms, CaptureFrameResult& outResult);
	HRESULT ReleaseDxgiFrame();

	// GPU 복사가 완료된 슬롯만 발행한다. S_OK: 발행, S_FALSE: 미발행, 실패 HRESULT: 오류.
	HRESULT CopyCaptureTextureToPool(ID3D11Texture2D* capturedTexture, const std::stop_token& stopToken);

	// S_OK는 복사 완료, S_FALSE는 종료 요청, 실패 HRESULT는 대기 또는 장치 오류다.
	HRESULT WaitForFrameSlotCopy() const noexcept;

	// 상태 / 이벤트 / 오류 기록
	void SetCaptureState(CaptureState state) noexcept;
	void NotifyEvent(CaptureEventCode code, HRESULT hr);
	void RecordError(HRESULT hr) noexcept;

	void EnterFaulted(HRESULT hr);

private:
	// 초기화 시 설정
	std::atomic<bool> m_initialized{ false };

	// lifecycle 및 콜백 등록 호출은 호스트 한 스레드에서 직렬화한다.
	// StopThread 이후에는 Shutdown/Initialize를 거쳐야 다시 시작할 수 있다.
	// 현재 초기화 회차에서 시작했거나 정지하여 재시작할 수 없는지 표시한다.
	bool m_startConsumed = false;
	std::unique_ptr<CaptureFramePool> m_capturePool;

	// D3D / DXGI 리소스
	Microsoft::WRL::ComPtr<ID3D11Device1> m_device;
	Microsoft::WRL::ComPtr<IDXGIAdapter> m_adapter;

	// 게이트는 호스트 소유다. 캡처 스레드가 종료되고 프레임을 반납한 뒤 연결을 끊는다.
	ID3D11ImmediateContextGate* m_contextGate = nullptr;

	// GPU 작업 제출 및 완료 통지에 사용하는 Immediate Context 확장 인터페이스
	Microsoft::WRL::ComPtr<ID3D11DeviceContext3> m_copyContext;

	using EventHandle = Microsoft::WRL::Wrappers::HandleT<Microsoft::WRL::Wrappers::HandleTraits::HANDLENullTraits>;

	// 하나의 GPU 복사 작업이 완료될 때까지 기다리는 자동 리셋 이벤트
	EventHandle m_copyCompletedEvent;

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
	DuplicateThread m_duplicateThread;

	FrameCallback m_frameCallback = nullptr;
	void* m_userData = nullptr;

	CaptureEventCallback m_eventCallback = nullptr;
	void* m_eventUserData = nullptr;
};
