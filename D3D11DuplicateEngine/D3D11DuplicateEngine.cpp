#include "pch.h"
#include "D3D11DuplicateEngine.h"
#include "D3D11DuplicateThread.h"
#include "CaptureFramePool.h"

#include "../../../Module/D3D11Engine/Core/D3D11RenderEngine.h"

#include <wrl/client.h>
using Microsoft::WRL::ComPtr;

#include <memory> // for std::make_unique

namespace
{
	constexpr UINT kAcquireTimeout_ms = 500;
	constexpr ULONGLONG kCopyTimeout_ms = 100;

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

		ComPtr<IDXGIDevice> dxgiDevice;

		const HRESULT hr = engine->GetD3DDevice()->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()));

		if (FAILED(hr))
		{
			return hr;
		}

		// 어댑터 참조는 호출자에게 전달하고 임시 DXGI 장치 참조는 자동 반납한다.
		return dxgiDevice->GetAdapter(adapter);
	}
}

D3D11DuplicateEngine::D3D11DuplicateEngine()
	: m_capturePool(std::make_unique<CaptureFramePool>())
{
	static_assert(POOL_COUNT == CaptureFramePool::SlotCount);
}

D3D11DuplicateEngine::~D3D11DuplicateEngine()
{
	Shutdown();
}

bool D3D11DuplicateEngine::Initialize(D3D11RenderEngine& captureEngine, const CaptureConfig& config)
{
	if (IsInitialized())
	{
		return false;
	}

	if (config.targetFps == 0 || config.targetFps > 240)
	{
		RecordError(E_INVALIDARG);
		return false;
	}

	if (!captureEngine.IsDeviceAvailable() ||
		!captureEngine.GetD3DDevice() ||
		!captureEngine.GetD3DDeviceContext())
	{
		RecordError(E_INVALIDARG);
		return false;
	}

	// 장치 생성과 gate 설정은 호스트가 완료한 상태로 전달한다.
	m_D3D11Engine = &captureEngine;

	::WriteRelease64(&m_captureFPS, static_cast<LONG64>(config.targetFps));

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
		Shutdown();
		return false;
	}

	m_started = false;

	RecordError(S_OK);
	::InterlockedExchange(&m_initialized, TRUE);
	SetCaptureState(CaptureState::Running);

	return true;
}

void D3D11DuplicateEngine::Shutdown()
{
	// 신규 획득을 막은 뒤 생산자를 join하고 기존 소비자의 반납을 기다린다.
	m_capturePool->Close();
	StopThread();
	m_capturePool->Drain();

	// duplication 해제 전에 획득한 프레임을 반환한다.
	ReleaseFrame();

	DestroyFrameResources();

	m_capturedTexture.Reset();
	m_deskDupl.Reset();
	m_dxgiOutput.Reset();

	m_frameAcquired = false;

	m_duplDesc = {};
	m_outputDesc = {};

	// 외부 엔진은 삭제하지 않고 연결만 해제한다.
	m_D3D11Engine = nullptr;

	::InterlockedExchange(&m_initialized, FALSE);
	SetCaptureState(CaptureState::Idle);
}

// 재시도를 위해 실패 경로에서도 획득한 리소스를 해제해야 한다.
HRESULT D3D11DuplicateEngine::InitializeDuplication(uint32_t outputIndex)
{
	if (!m_D3D11Engine)
	{
		return E_FAIL;
	}

	// 장치를 만든 어댑터의 output을 사용한다.
	ComPtr<IDXGIAdapter> adapter;

	HRESULT hr = GetDeviceAdapter(m_D3D11Engine, adapter.GetAddressOf());

	if (FAILED(hr))
	{
		return hr;
	}

	ComPtr<IDXGIOutput> output;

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

bool D3D11DuplicateEngine::CreateFrameResources()
{
	if (!m_D3D11Engine || !m_D3D11Engine->GetD3DDevice())
	{
		RecordError(E_POINTER);
		return false;
	}

	const HRESULT hr = m_capturePool->CreateResources(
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

void D3D11DuplicateEngine::DestroyFrameResources()
{
	const HRESULT hr = m_capturePool->DestroyResources();

	if (FAILED(hr))
	{
		RecordError(hr);
	}
}

uint32_t D3D11DuplicateEngine::GetFramePoolCount() const
{
	return static_cast<uint32_t>(POOL_COUNT);
}

HANDLE D3D11DuplicateEngine::GetFramePoolSharedHandle(uint32_t slot) const
{
	if (!IsInitialized() || slot >= POOL_COUNT)
	{
		return nullptr;
	}

	return m_capturePool->GetSharedHandle(slot);
}

// 콜백 등록 전에 프레임이 발행되지 않도록 Start 시 스레드를 생성한다.
bool D3D11DuplicateEngine::StartThread()
{
	if (!IsInitialized() || m_started || GetCaptureState() != CaptureState::Running)
	{
		return false;
	}

	if (m_duplicateThread && m_duplicateThread->IsRunning())
	{
		return false;
	}

	if (!m_duplicateThread)
	{
		m_duplicateThread = new D3D11DuplicateThread(this);

		if (!m_duplicateThread)
		{
			return false;
		}
	}

	m_started = m_duplicateThread->Start();

	return m_started;
}

void D3D11DuplicateEngine::StopThread()
{
	m_capturePool->Close();
	m_started = true;

	if (!m_duplicateThread)
	{
		if (GetCaptureState() != CaptureState::Faulted)
		{
			SetCaptureState(CaptureState::Idle);
		}

		return;
	}

	m_duplicateThread->Stop();
	delete m_duplicateThread;
	m_duplicateThread = nullptr;

	if (GetCaptureState() != CaptureState::Faulted)
	{
		SetCaptureState(CaptureState::Idle);
	}
}

void D3D11DuplicateEngine::SetFrameCaptureCallback(FrameCallback funcCallback, void* userData)
{
	m_userData = userData;
	m_frameCallback = funcCallback;
}

void D3D11DuplicateEngine::SetCaptureEventCallback(CaptureEventCallback funcCallback, void* userData)
{
	m_eventUserData = userData;
	m_eventCallback = funcCallback;
}

void D3D11DuplicateEngine::ProcessCaptureFrame()
{
	// 프레임 획득 후 프레임 풀에 텍스처를 복사하고 슬롯 정보를 업데이트 한다.
	if (GetCaptureState() != CaptureState::Running)
	{
		return;
	}

	CaptureFrameResult captureFrame = {};

	// 데스크톱 프레임 획득
	if (!AcquireFrame(kAcquireTimeout_ms, captureFrame))
	{
		return;
	}

	if (!captureFrame.texture)
	{
		// EnterFaulted에서 획득한 DXGI 프레임도 반납한다.
		EnterFaulted(CaptureEventCode::Faulted, E_POINTER);
		return;
	}

	// 변경 없는 프레임은 발행하지 않지만 DXGI 획득 프레임은 반납한다.
	if (!captureFrame.desktopUpdated)
	{
		const HRESULT hr = ReleaseFrame();

		if (FAILED(hr))
		{
			EnterFaulted(CaptureEventCode::Faulted, hr);
		}

		return;
	}

	// 캡쳐 프레임을 슬롯을 하나 할당받아 풀에 저장한다.
	HRESULT publishError = S_OK;
	const FramePublishResult publishResult = CopyCaptureTextureToPool(captureFrame.texture, captureFrame.frameInfo, publishError);

	// 반납 실패 시에도 COM 참조를 정리하고 콜백 대신 오류를 통지한다.
	const HRESULT releaseResult = ReleaseFrame();
	if (FAILED(releaseResult))
	{
		EnterFaulted(CaptureEventCode::Faulted, releaseResult);
		return;
	}

	switch (publishResult)
	{
	case FramePublishResult::Published:
		if (m_frameCallback)
		{
			m_frameCallback(m_userData);
		}
		break;

	case FramePublishResult::Cancelled:
	case FramePublishResult::Dropped:
		break;

	case FramePublishResult::Failed:
		EnterFaulted(CaptureEventCode::Faulted, publishError);
		break;
	}
}

bool D3D11DuplicateEngine::AcquireFrame(UINT timeout_ms, CaptureFrameResult& outResult)
{
	if (!IsInitialized())
	{
		return false;
	}

	outResult.texture = nullptr;
	outResult.frameInfo = {};

	ComPtr<IDXGIResource> desktopResource;
	DXGI_OUTDUPL_FRAME_INFO frameInfo = {};

	HRESULT hr = m_deskDupl->AcquireNextFrame(timeout_ms, &frameInfo, desktopResource.GetAddressOf());
	if (hr == DXGI_ERROR_WAIT_TIMEOUT)
	{
		// 화면 변경이 없는 타임아웃은 오류로 처리하지 않는다.
		return false;
	}

	if (FAILED(hr))
	{
		RecordError(hr);

		const CaptureEventCode code = hr == DXGI_ERROR_ACCESS_LOST
			? CaptureEventCode::AccessLost
			: ((hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
				? CaptureEventCode::DeviceRemoved : CaptureEventCode::Faulted);
		EnterFaulted(code, hr);

		return false;
	}

	m_frameAcquired = true;
	if (!desktopResource)
	{
		EnterFaulted(CaptureEventCode::Faulted, E_POINTER);

		return false;
	}

	hr = desktopResource->QueryInterface(IID_PPV_ARGS(m_capturedTexture.ReleaseAndGetAddressOf()));

	if (FAILED(hr) || !m_capturedTexture)
	{
		EnterFaulted(CaptureEventCode::Faulted, FAILED(hr) ? hr : E_POINTER);

		return false;
	}

	// LastPresentTime이 0이면 데스크톱 이미지가 갱신되지 않았다.
	outResult.desktopUpdated = (frameInfo.LastPresentTime.QuadPart != 0);
	outResult.texture = m_capturedTexture.Get();
	outResult.frameInfo = frameInfo;

	return true;
}

HRESULT D3D11DuplicateEngine::ReleaseFrame()
{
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

D3D11DuplicateEngine::FramePublishResult D3D11DuplicateEngine::CopyCaptureTextureToPool(
	ID3D11Texture2D* capturedTexture,
	const DXGI_OUTDUPL_FRAME_INFO& frameInfo,
	HRESULT& error)
{
	error = S_OK;
	if (!capturedTexture || !m_D3D11Engine)
	{
		error = E_POINTER;
		return FramePublishResult::Failed;
	}

	if (!SleepUnlessStopping(0))
	{
		return FramePublishResult::Cancelled;
	}

	// 풀에서 사용 가능한 슬롯을 하나 예약한다.
	const int slotId = m_capturePool->Reserve();
	if (slotId < 0)
	{
		return FramePublishResult::Dropped;
	}

	ID3D11DeviceContext* context = m_D3D11Engine->GetD3DDeviceContext();
	if (!context)
	{
		// GPU 작업 제출 전이므로 예약을 되돌린다.
		m_capturePool->CancelReservation(slotId);
		error = E_POINTER;
		return FramePublishResult::Failed;
	}

	// 다른 device의 사용 종료를 기다리는 동안 context gate는 잡지 않는다.
	// 각 시도는 짧게 제한하고 전체 대기 시간과 정지 요청도 확인한다.
	const ULONGLONG acquireStarted = ::GetTickCount64();
	for (;;)
	{
		if (!SleepUnlessStopping(0))
		{
			m_capturePool->CancelReservation(slotId);
			return FramePublishResult::Cancelled;
		}

		// 예약 후 해당 슬롯의 Keyed mutex 획득 시도
		const HRESULT hr = m_capturePool->AcquireSlotMutex(slotId, 1);
		if (hr == S_OK)
		{
			// Keyed mutex 획득 성공!
			break;
		}

		if (hr != WAIT_TIMEOUT)
		{
			// Keyed mutex 획득 실패...
			error = hr == WAIT_ABANDONED ? HRESULT_FROM_WIN32(WAIT_ABANDONED) : (FAILED(hr) ? hr : E_FAIL);

			return FramePublishResult::Failed;
		}

		if (::GetTickCount64() - acquireStarted >= FRAME_POOL_MUTEX_TIMEOUT_MS)
		{
			// Keyed mutex 획득을 여러번 시도했으나
			// FRAME_POOL_MUTEX_TIMEOUT_MS 시간이 지나면 예약을 취소한다.
			m_capturePool->CancelReservation(slotId);

			return FramePublishResult::Dropped;
		}
	}

	{
		D3D11ImmediateContextGuard guard(m_D3D11Engine->GetImmediateContextGate());

		// 캡쳐 텍스처를 Slot 소유 텍스처 풀에 복사후 GPU 에 작업을 제출
		const HRESULT submitResult = m_capturePool->SubmitCopy(*context, slotId, *capturedTexture);

		// 복사 잡업 이후 획득한 Keyed mutex 반납
		const HRESULT releaseResult = m_capturePool->ReleaseSlotMutex(slotId);

		error = FAILED(submitResult) ? submitResult : releaseResult;
	}

	if (FAILED(error))
	{
		return FramePublishResult::Failed;
	}

	// 제출 후 중단/오류가 난 슬롯은 BUSY로 남긴다. 새 generation에서만 재생성한다.
	// 복사 완료 여부 조회
	const HRESULT waitResult = WaitForFrameSlotCopy(slotId);
	if (waitResult == S_FALSE)
	{
		return FramePublishResult::Cancelled;
	}

	if (FAILED(waitResult))
	{
		error = waitResult;
		return FramePublishResult::Failed;
	}

	// 복사 완료가 확인되면 해당 슬롯에 새 프레임 정보, 다음 프레임 번호, 상태 등을 업데이트
	return m_capturePool->Publish(slotId, frameInfo) ? FramePublishResult::Published : FramePublishResult::Cancelled;
}

HRESULT D3D11DuplicateEngine::WaitForFrameSlotCopy(int slotId)
{
	// 슬롯에 텍스처 복사가 완료되었는지 확인
	// SubmitCopy 가 성공했다고 GPU 복사가 끝난 것이 아니므로 Query 로 확인한다.
	ID3D11DeviceContext* context = m_D3D11Engine->GetD3DDeviceContext();
	const ULONGLONG started = ::GetTickCount64();

	// kCopyTimeout_ms 시간 동안 텍스처 복사 완료를 반복하여 확인
	for (;;)
	{
		if (!SleepUnlessStopping(0))
		{
			return S_FALSE;
		}

		HRESULT hr;
		{
			D3D11ImmediateContextGuard guard(m_D3D11Engine->GetImmediateContextGate());

			hr = m_capturePool->CheckCopyCompleted(*context, slotId);
		}

		if (hr == S_OK)
		{
			// 복사 완료 확인
			return S_OK;
		}

		// 복사 완료가 확인 되지 않았으므로
		// kCopyTimeout_ms 시간 동안 반복하여 확인한다.
		// GetData의 S_FALSE는 복사 진행 중이므로 계속 기다린다.
		if (hr != S_FALSE)
		{
			return FAILED(hr) ? hr : E_FAIL;
		}

		if (::GetTickCount64() - started >= kCopyTimeout_ms)
		{
			return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
		}

		if (!SleepUnlessStopping(1))
		{
			return S_FALSE;
		}
	}
}

CapturedFrameHandle D3D11DuplicateEngine::GetLatestFrameHandle()
{
	return m_capturePool->AcquireFrame();
}

void D3D11DuplicateEngine::ReleaseLatestFrameHandle(CapturedFrameHandle& handle)
{
	if (!m_capturePool->ReleaseFrame(handle))
	{
		RecordError(E_INVALIDARG);
	}
}

void D3D11DuplicateEngine::SetCaptureState(CaptureState state)
{
	::InterlockedExchange(&m_captureState, static_cast<LONG>(state));
}

void D3D11DuplicateEngine::RecordError(HRESULT hr)
{
	::InterlockedExchange(&m_lastError, static_cast<LONG>(hr));
}

void D3D11DuplicateEngine::NotifyEvent(CaptureEventCode code, HRESULT hr)
{
	const CaptureEventCallback callback = m_eventCallback;
	void* const userData = m_eventUserData;

	if (callback)
	{
		callback(code, hr, userData);
	}
}

void D3D11DuplicateEngine::EnterFaulted(CaptureEventCode code, HRESULT hr)
{
	RecordError(hr);
	ReleaseFrame();
	m_capturePool->Close();

	SetCaptureState(CaptureState::Faulted);
	NotifyEvent(code, hr);
}

bool D3D11DuplicateEngine::SleepUnlessStopping(uint32_t milliseconds)
{
	HANDLE stopEvent = m_duplicateThread ? m_duplicateThread->GetStopEvent() : nullptr;
	if (!stopEvent)
	{
		::Sleep(milliseconds);
		return true;
	}

	return ::WaitForSingleObject(stopEvent, milliseconds) == WAIT_TIMEOUT;
}

HRESULT D3D11DuplicateEngine::GetLastCaptureError() const
{
	return static_cast<HRESULT>(::ReadAcquire(&m_lastError));
}

uint64_t D3D11DuplicateEngine::GetTargetFps() const
{
	return static_cast<uint64_t>(::ReadAcquire64(&m_captureFPS));
}

CaptureState D3D11DuplicateEngine::GetCaptureState() const
{
	return static_cast<CaptureState>(::ReadAcquire(&m_captureState));
}

bool D3D11DuplicateEngine::IsImmediateContextGateEnabled() const
{
	return m_D3D11Engine && m_D3D11Engine->IsImmediateContextGateEnabled();
}

uint32_t D3D11DuplicateEngine::GetOutputCount() const
{
	ComPtr<IDXGIAdapter> adapter;

	if (FAILED(GetDeviceAdapter(m_D3D11Engine, adapter.GetAddressOf())))
	{
		return 0;
	}

	uint32_t count = 0;

	for (;;)
	{
		ComPtr<IDXGIOutput> output;

		const HRESULT hr = adapter->EnumOutputs(count, output.GetAddressOf());

		if (hr != S_OK)
		{
			break;
		}

		++count;
	}

	return count;
}

uint32_t D3D11DuplicateEngine::GetOutputWidth()
{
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

uint32_t D3D11DuplicateEngine::GetOutputHeight()
{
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

ID3D11Device1* D3D11DuplicateEngine::GetD3DDevice()
{
	if (!m_D3D11Engine)
	{
		return nullptr;
	}

	return m_D3D11Engine->GetD3DDevice();
}
