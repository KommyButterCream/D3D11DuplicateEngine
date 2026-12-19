#include "pch.h"
#include "D3D11DuplicateEngine_Impl.h"
#include "CaptureFramePool.h"

#include "../../../Module/D3D11Engine/Core/D3D11RenderEngine.h"

#include <wrl/client.h>

#include <chrono> // for std::chrono::steady_clock, std::chrono::milliseconds
#include <stop_token> // for std::stop_token
#include <memory> // for std::make_unique
#include <cstdint> // for std::int32_t, std::uint32_t, std::uint64_t

namespace
{
	constexpr UINT kAcquireTimeout_ms = 8;
	constexpr DWORD kCopyTimeout_ms = 100;

	HRESULT GetDeviceAdapter(D3D11RenderEngine* engine, IDXGIAdapter** adapter)
	{
		if (!adapter)
		{
			return E_POINTER;
		}

		*adapter = nullptr;

		if (!engine || !engine->GetD3DDevice())
		{
			return E_POINTER;
		}

		Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;

		const HRESULT hr = engine->GetD3DDevice()->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()));

		if (FAILED(hr))
		{
			return hr;
		}

		// 어댑터 참조는 호출자에게 전달하고 임시 DXGI 장치 참조는 자동 반납한다.
		return dxgiDevice->GetAdapter(adapter);
	}
}

D3D11DuplicateEngine_Impl::D3D11DuplicateEngine_Impl()
    : m_capturePool(std::make_unique<CaptureFramePool>())
    , m_duplicateThread(*this)
{
	// 캡처 프레임과 소비자 사용권을 관리할 풀을 준비한다.
}

D3D11DuplicateEngine_Impl::~D3D11DuplicateEngine_Impl()
{
	// 캡처를 종료하고 사용권 반납을 기다린 뒤 보유 리소스를 정리한다.
	Shutdown();
}

bool D3D11DuplicateEngine_Impl::Initialize(D3D11RenderEngine& captureEngine, const CaptureConfig& config)
{
	// 캡처 설정을 검증하고 지정 출력의 DXGI 복제와 프레임 풀을 초기화한다.
	if (IsInitialized())
	{
		return false;
	}

	if (config.targetFps == 0 || config.targetFps > 240)
	{
		RecordError(E_INVALIDARG);

		return false;
	}

	if (!captureEngine.IsDeviceAvailable() || !captureEngine.GetD3DDevice() || !captureEngine.GetD3DDeviceContext())
	{
		RecordError(E_INVALIDARG);

		return false;
	}

	// 장치 생성과 gate 설정은 호스트가 완료한 상태로 전달한다.
	m_D3D11Engine = &captureEngine;

	m_captureFPS.store(config.targetFps);

	const HRESULT hr = InitializeDuplication(config.outputIndex);
	if (FAILED(hr))
	{
		RecordError(hr);
		Shutdown();

		return false;
	}

	if (!CreateFrameResources())
	{
		Shutdown();

		return false;
	}

	if (!m_capturePool->Begin())
	{
		RecordError(DXGI_ERROR_INVALID_CALL);
		Shutdown();

		return false;
	}

	m_startConsumed = false;

	RecordError(S_OK);
	SetCaptureState(CaptureState::Idle);
	m_initialized.store(true);

	return true;
}

void D3D11DuplicateEngine_Impl::Shutdown()
{
	// 신규 획득을 막은 뒤 생산자를 join하고 기존 소비자의 반납을 기다린다.
	m_capturePool->Close();
	StopThread();
	m_capturePool->Drain();

	// duplication 해제 전에 획득한 프레임을 반환한다.
	ReleaseDxgiFrame();

	DestroyFrameResources();

	m_capturedTexture.Reset();
	m_deskDupl.Reset();
	m_dxgiOutput.Reset();

	m_frameAcquired = false;

	m_duplDesc = {};
	m_outputDesc = {};

	// 외부 엔진은 삭제하지 않고 연결만 해제한다.
	m_D3D11Engine = nullptr;

	m_initialized.store(false);
	SetCaptureState(CaptureState::Idle);
}

// 콜백 등록 전에 프레임이 발행되지 않도록 Start 시 스레드를 생성한다.
bool D3D11DuplicateEngine_Impl::StartThread()
{
	// 초기화된 엔진의 캡처 스레드를 생성하고 실행 상태로 전환한다.
	if (!IsInitialized() || m_startConsumed || GetCaptureState() != CaptureState::Idle ||
	    m_duplicateThread.IsJoinable())
	{
		return false;
	}

	m_startConsumed = true;

	RecordError(S_OK);

	// 시작 직후 워커가 기록한 Faulted를 덮어쓰지 않도록 먼저 설정한다.
	SetCaptureState(CaptureState::Running);

	if (!m_duplicateThread.Start())
	{
		m_startConsumed = false;
		SetCaptureState(CaptureState::Idle);
		RecordError(E_FAIL);

		return false;
	}

	// 스레드 생성 성공을 뜻한다. 시작 직후 오류는 상태와 콜백으로 전달한다.
	return true;
}

void D3D11DuplicateEngine_Impl::StopThread()
{
	// 풀의 신규 작업을 차단하고 캡처 스레드가 종료될 때까지 기다린다.
	m_capturePool->Close();
	m_startConsumed = true;

	m_duplicateThread.Stop();

	if (GetCaptureState() != CaptureState::Faulted)
	{
		SetCaptureState(CaptureState::Idle);
	}
}

std::uint32_t D3D11DuplicateEngine_Impl::GetFramePoolCount() const noexcept
{
	// 공유 프레임 풀의 슬롯 개수를 반환한다.
	return static_cast<std::uint32_t>(CaptureFramePool::SlotCount);
}

HANDLE D3D11DuplicateEngine_Impl::GetFramePoolSharedHandle(std::uint32_t slot) const noexcept
{
	// 초기화 상태와 슬롯 범위를 확인한 뒤 공유 텍스처 핸들을 반환한다.
	if (!IsInitialized() || slot >= CaptureFramePool::SlotCount)
	{
		return nullptr;
	}

	return m_capturePool->GetSharedHandle(slot);
}

void D3D11DuplicateEngine_Impl::SetFrameCaptureCallback(FrameCallback funcCallback, void* userData) noexcept
{
	// 캡처 스레드 생성 전에 프레임 발행 알림 콜백과 사용자 데이터를 등록한다.
	if (m_duplicateThread.IsJoinable())
	{
		RecordError(DXGI_ERROR_INVALID_CALL);

		return;
	}

	m_userData = userData;
	m_frameCallback = funcCallback;
}

void D3D11DuplicateEngine_Impl::SetCaptureEventCallback(CaptureEventCallback funcCallback, void* userData) noexcept
{
	// 캡처 스레드 생성 전에 상태 이벤트 콜백과 사용자 데이터를 등록한다.
	if (m_duplicateThread.IsJoinable())
	{
		RecordError(DXGI_ERROR_INVALID_CALL);

		return;
	}

	m_eventUserData = userData;
	m_eventCallback = funcCallback;
}

FrameLease D3D11DuplicateEngine_Impl::AcquirePublishedFrame()
{
	// 풀에 발행된 최신 프레임의 소비자 사용권을 획득한다.
	return m_capturePool->AcquireLatestLease();
}

HRESULT D3D11DuplicateEngine_Impl::GetLastCaptureError() const noexcept
{
	// 마지막으로 기록된 캡처 오류 코드를 반환한다.
	return m_lastError.load();
}

std::uint64_t D3D11DuplicateEngine_Impl::GetTargetFps() const noexcept
{
	// 설정된 목표 캡처 프레임률을 반환한다.
	return m_captureFPS.load();
}

CaptureState D3D11DuplicateEngine_Impl::GetCaptureState() const noexcept
{
	// 현재 캡처 상태를 원자적으로 조회한다.
	return m_captureState.load();
}

bool D3D11DuplicateEngine_Impl::IsImmediateContextGateEnabled() const
{
	// 연결된 D3D 엔진의 immediate context 접근 동기화 활성 여부를 확인한다.
	return m_D3D11Engine && m_D3D11Engine->IsImmediateContextGateEnabled();
}

std::uint32_t D3D11DuplicateEngine_Impl::GetOutputCount() const
{
	// 캡처 장치의 어댑터에 연결된 출력 개수를 조회한다.
	Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;

	if (FAILED(GetDeviceAdapter(m_D3D11Engine, adapter.GetAddressOf())))
	{
		return 0;
	}

	std::uint32_t count = 0;

	for (;;)
	{
		Microsoft::WRL::ComPtr<IDXGIOutput> output;

		const HRESULT hr = adapter->EnumOutputs(count, output.GetAddressOf());

		if (hr != S_OK)
		{
			break;
		}

		++count;
	}

	return count;
}

bool D3D11DuplicateEngine_Impl::GetOutputDescription(DXGI_OUTPUT_DESC& description) const noexcept
{
	// 다시 열거하면 같은 인덱스가 다른 모니터를 가리킬 수 있어 초기화 당시 정보를 반환한다.
	description = {};
	if (!IsInitialized())
	{
		return false;
	}

	description = m_outputDesc;

	return true;
}

std::uint32_t D3D11DuplicateEngine_Impl::GetOutputWidth() const noexcept
{
	// 초기화된 복제 출력의 가로 해상도를 반환한다.
	if (!m_D3D11Engine)
	{
		return 0;
	}

	if (!IsInitialized())
	{
		return 0;
	}

	return m_duplDesc.ModeDesc.Width;
}

std::uint32_t D3D11DuplicateEngine_Impl::GetOutputHeight() const noexcept
{
	// 초기화된 복제 출력의 세로 해상도를 반환한다.
	if (!m_D3D11Engine)
	{
		return 0;
	}

	if (!IsInitialized())
	{
		return 0;
	}

	return m_duplDesc.ModeDesc.Height;
}

ID3D11Device1* D3D11DuplicateEngine_Impl::GetD3DDevice() const
{
	// 연결된 캡처 엔진의 D3D 장치 포인터를 소유권 이전 없이 반환한다.
	if (!m_D3D11Engine)
	{
		return nullptr;
	}

	return m_D3D11Engine->GetD3DDevice();
}

// 재시도를 위해 실패 경로에서도 획득한 리소스를 해제해야 한다.
HRESULT D3D11DuplicateEngine_Impl::InitializeDuplication(std::uint32_t outputIndex)
{
	// 지정한 출력의 DXGI 데스크톱 복제 객체를 생성하고 출력 정보를 저장한다.
	if (!m_D3D11Engine)
	{
		return E_FAIL;
	}

	// 장치를 만든 어댑터의 output을 사용한다.
	Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;

	HRESULT hr = GetDeviceAdapter(m_D3D11Engine, adapter.GetAddressOf());

	if (FAILED(hr))
	{
		return hr;
	}

	Microsoft::WRL::ComPtr<IDXGIOutput> output;

	hr = adapter->EnumOutputs(outputIndex, output.GetAddressOf());

	if (FAILED(hr) || !output)
	{
		return FAILED(hr) ? hr : E_FAIL;
	}

	hr = output->GetDesc(&m_outputDesc);

	if (FAILED(hr))
	{
		return hr;
	}

	hr = output->QueryInterface(IID_PPV_ARGS(m_dxgiOutput.ReleaseAndGetAddressOf()));

	if (FAILED(hr))
	{
		return hr;
	}

	hr = m_dxgiOutput->DuplicateOutput(m_D3D11Engine->GetD3DDevice(), m_deskDupl.ReleaseAndGetAddressOf());

	if (FAILED(hr))
	{
		m_dxgiOutput.Reset();

		return hr;
	}

	m_deskDupl->GetDesc(&m_duplDesc);

	return S_OK;
}

bool D3D11DuplicateEngine_Impl::CreateFrameResources()
{
	// GPU 복사에 필요한 인터페이스와 완료 이벤트, 공유 프레임 풀을 준비한다.
	if (!m_D3D11Engine || !m_D3D11Engine->GetD3DDevice() || !m_D3D11Engine->GetD3DDeviceContext())
	{
		RecordError(E_POINTER);

		return false;
	}

	ID3D11DeviceContext* context = m_D3D11Engine->GetD3DDeviceContext();

	// 기존 Immediate Context에서 Flush1을 지원하는 인터페이스를 확보한다.
	HRESULT hr = context->QueryInterface(IID_PPV_ARGS(m_copyContext.ReleaseAndGetAddressOf()));

	if (FAILED(hr))
	{
		RecordError(hr);

		return false;
	}

	// GPU 복사 완료 신호를 한 번 소비하면 자동으로 초기화한다.
	HANDLE eventHandle = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);

	if (!eventHandle)
	{
		const DWORD error = ::GetLastError();

		RecordError(error != ERROR_SUCCESS ? HRESULT_FROM_WIN32(error) : E_FAIL);

		return false;
	}

	m_copyCompletedEvent.Attach(eventHandle);

	hr = m_capturePool->CreateResources(
	    *m_D3D11Engine->GetD3DDevice(),
	    m_duplDesc.ModeDesc.Width,
	    m_duplDesc.ModeDesc.Height);

	if (FAILED(hr))
	{
		RecordError(hr);

		return false;
	}

	return true;
}

void D3D11DuplicateEngine_Impl::DestroyFrameResources()
{
	// 캡처 스레드 종료 후 공유 프레임 풀과 GPU 복사 리소스를 해제한다.
	const HRESULT hr = m_capturePool->DestroyResources();

	m_copyContext.Reset();
	m_copyCompletedEvent.Close();

	if (FAILED(hr))
	{
		RecordError(hr);
	}
}

void D3D11DuplicateEngine_Impl::ProcessCaptureFrame(const std::stop_token& stopToken)
{
	// 화면 변경을 공유 풀에 발행하고 DXGI 프레임을 반납한 뒤 콜백을 호출한다.
	if (stopToken.stop_requested() || GetCaptureState() != CaptureState::Running)
	{
		return;
	}

	CaptureFrameResult captureFrame = {};

	// 데스크톱 프레임 획득
	if (!AcquireNextDxgiFrame(kAcquireTimeout_ms, captureFrame))
	{
		return;
	}

	if (!captureFrame.texture)
	{
		// EnterFaulted에서 획득한 DXGI 프레임도 반납한다.
		EnterFaulted(E_POINTER);

		return;
	}

	// 변경 없는 프레임은 발행하지 않지만 DXGI 획득 프레임은 반납한다.
	if (!captureFrame.desktopUpdated)
	{
		const HRESULT hr = ReleaseDxgiFrame();

		if (FAILED(hr))
		{
			EnterFaulted(hr);
		}

		return;
	}

	// 캡처 프레임을 예약한 슬롯에 복사한다.
	const HRESULT publishResult = CopyCaptureTextureToPool(captureFrame.texture, stopToken);

	// 반납 실패 시에도 COM 참조를 정리하고 콜백 대신 오류를 통지한다.
	const HRESULT releaseResult = ReleaseDxgiFrame();

	// 복사와 반납이 모두 실패하면 먼저 발생한 복사 오류를 보존한다.
	if (FAILED(publishResult))
	{
		EnterFaulted(publishResult);

		return;
	}

	if (FAILED(releaseResult))
	{
		EnterFaulted(releaseResult);

		return;
	}

	if (publishResult == S_OK && m_frameCallback)
	{
		m_frameCallback(m_userData);
	}
}

bool D3D11DuplicateEngine_Impl::AcquireNextDxgiFrame(UINT timeout_ms, CaptureFrameResult& outResult)
{
	// 제한 시간 동안 다음 DXGI 프레임을 획득하고 텍스처와 화면 갱신 여부를 반환한다.
	if (!IsInitialized())
	{
		return false;
	}

	outResult = {};

	Microsoft::WRL::ComPtr<IDXGIResource> desktopResource;
	DXGI_OUTDUPL_FRAME_INFO frameInfo = {};

	HRESULT hr = m_deskDupl->AcquireNextFrame(timeout_ms, &frameInfo, desktopResource.GetAddressOf());
	if (hr == DXGI_ERROR_WAIT_TIMEOUT)
	{
		// 화면 변경이 없는 타임아웃은 오류로 처리하지 않는다.
		return false;
	}

	if (FAILED(hr))
	{
		EnterFaulted(hr);

		return false;
	}

	m_frameAcquired = true;
	if (!desktopResource)
	{
		EnterFaulted(E_POINTER);

		return false;
	}

	hr = desktopResource->QueryInterface(IID_PPV_ARGS(m_capturedTexture.ReleaseAndGetAddressOf()));

	if (FAILED(hr) || !m_capturedTexture)
	{
		EnterFaulted(FAILED(hr) ? hr : E_POINTER);

		return false;
	}

	// LastPresentTime이 0이면 데스크톱 이미지가 갱신되지 않았다.
	outResult.desktopUpdated = (frameInfo.LastPresentTime.QuadPart != 0);
	outResult.texture = m_capturedTexture.Get();

	return true;
}

HRESULT D3D11DuplicateEngine_Impl::ReleaseDxgiFrame()
{
	// 획득한 DXGI 프레임을 반납하고 캡처 텍스처 참조를 해제한다.
	HRESULT result = S_OK;

	if (m_deskDupl && m_frameAcquired)
	{
		// 다른 스레드의 immediate context 작업과 표면 반환 순서를 맞춘다.
		D3D11ImmediateContextGuard contextGuard(m_D3D11Engine ? m_D3D11Engine->GetImmediateContextGate() : nullptr);

		result = m_deskDupl->ReleaseFrame();
		m_frameAcquired = false;

		if (FAILED(result))
		{
			RecordError(result);
		}
	}

	m_capturedTexture.Reset();

	return result;
}

HRESULT D3D11DuplicateEngine_Impl::CopyCaptureTextureToPool(
    ID3D11Texture2D* capturedTexture,
    const std::stop_token& stopToken)
{
	// GPU 복사 완료가 확인된 슬롯만 소비자에게 공개한다.
	using Clock = std::chrono::steady_clock;

	if (!capturedTexture || !m_D3D11Engine || !m_copyContext)
	{
		return E_POINTER;
	}

	if (!m_copyCompletedEvent.IsValid())
	{
		return E_HANDLE;
	}

	if (stopToken.stop_requested())
	{
		return S_FALSE;
	}

	const std::int32_t slotId = m_capturePool->Reserve();
	if (slotId < 0)
	{
		return S_FALSE;
	}

	// 다른 장치의 사용이 끝날 때까지 기다리는 동안에는 ContextGate를 잡지 않는다.
	// 슬롯 획득
	const auto deadline = Clock::now() + std::chrono::milliseconds(FRAME_POOL_MUTEX_TIMEOUT_MS);
	for (;;)
	{
		if (stopToken.stop_requested())
		{
			m_capturePool->CancelReservation(slotId);

			return S_FALSE;
		}

		const HRESULT hr = m_capturePool->LockSlotTexture(slotId, 1);
		if (hr == S_OK)
		{
			break;
		}

		if (hr != WAIT_TIMEOUT)
		{
			// 소유권이 불확실한 슬롯은 다시 사용하지 않는다.
			if (hr == WAIT_ABANDONED)
			{
				return HRESULT_FROM_WIN32(WAIT_ABANDONED);
			}

			return FAILED(hr) ? hr : E_FAIL;
		}

		if (Clock::now() >= deadline)
		{
			m_capturePool->CancelReservation(slotId);

			return S_FALSE;
		}
	}

	{
		D3D11ImmediateContextGuard guard(m_D3D11Engine->GetImmediateContextGate());

		// 슬롯에 복사 명령을 기록한 뒤 완료 통지를 요청한다.
		const HRESULT submitResult = m_capturePool->SubmitCopy(*m_copyContext.Get(), slotId, *capturedTexture);

		if (SUCCEEDED(submitResult))
		{
			// 한 번에 하나의 복사만 제출하므로 완료 이벤트 하나를 재사용한다.
			m_copyContext->Flush1(D3D11_CONTEXT_TYPE_ALL, m_copyCompletedEvent.Get());
		}

		// 명령 기록 실패 시에도 획득한 Keyed Mutex를 반납한다.
		const HRESULT releaseResult = m_capturePool->UnlockSlotTexture(slotId);
		if (FAILED(submitResult) || FAILED(releaseResult))
		{
			return FAILED(submitResult) ? submitResult : releaseResult;
		}
	}

	// ContextGate 밖에서 기다린다. 제출 후 중단된 슬롯은 현재 풀에서 재사용하지 않는다.
	const HRESULT waitResult = WaitForFrameSlotCopy();
	if (waitResult != S_OK)
	{
		return waitResult;
	}

	if (stopToken.stop_requested())
	{
		return S_FALSE;
	}

	return m_capturePool->Publish(slotId) ? S_OK : S_FALSE;
}

HRESULT D3D11DuplicateEngine_Impl::WaitForFrameSlotCopy() const noexcept
{
	// GPU 복사 완료 또는 캡처 종료 요청이 발생할 때까지 기다린다.
	const HANDLE events[] = {m_duplicateThread.GetStopEvent(), m_copyCompletedEvent.Get()};

	if (!events[0] || !events[1])
	{
		return E_HANDLE;
	}

	const DWORD waitResult = ::WaitForMultipleObjects(2, events, FALSE, kCopyTimeout_ms);

	// 종료 요청과 복사 완료가 동시에 발생하면 종료를 우선한다.
	if (waitResult == WAIT_OBJECT_0)
	{
		return S_FALSE;
	}

	if (waitResult == WAIT_OBJECT_0 + 1)
	{
		// Flush1은 HRESULT를 반환하지 않으므로 장치 상태도 확인한다.
		return m_D3D11Engine->GetD3DDevice()->GetDeviceRemovedReason();
	}

	if (waitResult == WAIT_TIMEOUT)
	{
		const HRESULT hr = m_D3D11Engine->GetD3DDevice()->GetDeviceRemovedReason();

		return FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
	}

	if (waitResult == WAIT_FAILED)
	{
		const DWORD error = ::GetLastError();

		return error != ERROR_SUCCESS ? HRESULT_FROM_WIN32(error) : E_FAIL;
	}

	return E_FAIL;
}

void D3D11DuplicateEngine_Impl::SetCaptureState(CaptureState state) noexcept
{
	// 현재 캡처 상태를 원자적으로 갱신한다.
	m_captureState.store(state);
}

void D3D11DuplicateEngine_Impl::NotifyEvent(CaptureEventCode code, HRESULT hr)
{
	// 등록된 이벤트 콜백에 캡처 이벤트와 결과 코드를 전달한다.
	const CaptureEventCallback callback = m_eventCallback;
	void* const userData = m_eventUserData;

	if (callback)
	{
		callback(code, hr, userData);
	}
}

void D3D11DuplicateEngine_Impl::RecordError(HRESULT hr) noexcept
{
	// 마지막 캡처 오류 코드를 원자적으로 갱신한다.
	m_lastError.store(hr);
}

void D3D11DuplicateEngine_Impl::EnterFaulted(HRESULT hr)
{
	// 획득 프레임을 반납하고 풀을 닫은 뒤 오류 상태로 전환하여 알린다.
	ReleaseDxgiFrame();
	m_capturePool->Close();

	// 정리 중 발생한 오류보다 Faulted 전환을 일으킨 최초 오류를 보존한다.
	RecordError(hr);

	SetCaptureState(CaptureState::Faulted);
	// 복제 세션 손실은 프레임 획득과 반납 중 어느 쪽에서도 발생할 수 있다.
	CaptureEventCode code = CaptureEventCode::Faulted;
	if (hr == DXGI_ERROR_ACCESS_LOST)
	{
		code = CaptureEventCode::AccessLost;
	}
	else if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
	{
		code = CaptureEventCode::DeviceRemoved;
	}

	NotifyEvent(code, hr);
}
