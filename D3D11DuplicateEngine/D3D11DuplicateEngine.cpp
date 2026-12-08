#include "pch.h"
#include "D3D11DuplicateEngine.h"
#include "D3D11DuplicateThread.h"
#include "CaptureFramePoolState.h"

#include "../../../Module/D3D11Engine/Core/D3D11RenderEngine.h"
#include "../../../Module/Core/DirectX/DxSafeRelease.h"

using namespace Core::DirectX;

namespace
{
	constexpr UINT kAcquireTimeout_ms = 500;
	constexpr ULONGLONG kCopyTimeout_ms = 100;

	HRESULT GetDeviceAdapter(D3D11RenderEngine* engine, IDXGIAdapter** adapter)
	{
		*adapter = nullptr;

		if (!engine || !engine->GetD3DDevice())
		{
			return E_POINTER;
		}
		
		IDXGIDevice* dxgiDevice = nullptr;
		HRESULT hr = engine->GetD3DDevice()->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice));
		
		if (FAILED(hr))
		{
			return hr;
		}

		hr = dxgiDevice->GetAdapter(adapter);
		
		dxgiDevice->Release();
		
		return hr;
	}
}

D3D11DuplicateEngine::D3D11DuplicateEngine()
	: m_poolState(new CaptureFramePoolState())
{
	static_assert(POOL_COUNT == CaptureFramePoolState::SlotCount);
}

D3D11DuplicateEngine::~D3D11DuplicateEngine()
{
	Shutdown();
	delete m_poolState;
}

bool D3D11DuplicateEngine::Initialize(D3D11RenderEngine* D3D11Engine, uint32_t outputIndex, uint64_t targetFps)
{
	// 사용 중인 풀을 암묵적으로 파괴하지 않는다.
	if (IsInitialized())
	{
		return false;
	}

	// 초기 스트리밍의 지원 범위는 1~240 FPS로 제한한다.
	if (targetFps == 0 || targetFps > 240)
	{
		return false;
	}

	::WriteRelease64(&m_captureFPS, static_cast<LONG64>(targetFps));

	if (D3D11Engine)
	{
		// 외부 장치의 gate 정책과 수명은 호스트가 관리한다.
		m_D3D11Engine = D3D11Engine;
		m_ownsD3D11Engine = false;
	}
	else
	{
		RenderEngineConfig renderEngineConfig = {};
		renderEngineConfig.initD2D = false;
		renderEngineConfig.initD3D = true;
#if defined(_DEBUG)
		renderEngineConfig.initDebugLayer = true;
#endif
		renderEngineConfig.initFontManager = false;

		m_D3D11Engine = new D3D11RenderEngine();
		if (!m_D3D11Engine)
		{
			return false;
		}

		m_ownsD3D11Engine = true;

		// 내부 생성 장치는 gate를 활성화한 뒤 초기화한다.
		if (!m_D3D11Engine->SetImmediateContextGateEnabled(true))
		{
			Shutdown();
			return false;
		}

		if (!m_D3D11Engine->Initialize(renderEngineConfig))
		{
			Shutdown();
			return false;
		}

		if (!m_D3D11Engine || !m_D3D11Engine->IsDeviceAvailable())
		{
			Shutdown();
			return false;
		}
	}

	const HRESULT hr = InitializeDuplication(outputIndex);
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

	if (!m_poolState->Begin())
	{
		Shutdown();
		return false;
	}

	m_started = false;
	::InterlockedExchange64(&m_capturedFrameCount, 0);
	::InterlockedExchange64(&m_skippedFrameCount, 0);
	::InterlockedExchange64(&m_droppedFrameCount, 0);
	::InterlockedExchange64(&m_timeoutCount, 0);
	::InterlockedExchange64(&m_accessLostCount, 0);
	::InterlockedExchange64(&m_invalidReleaseCount, 0);
	RecordError(S_OK);
	::InterlockedExchange(&m_initialized, TRUE);
	SetCaptureState(CaptureState::Running);

	return true;
}

void D3D11DuplicateEngine::Shutdown()
{
	// 신규 획득을 막은 뒤 생산자를 join하고 기존 소비자의 반납을 기다린다.
	m_poolState->Close();
	StopThread();
	m_poolState->Drain();

	// duplication 해제 전에 획득한 프레임을 반환한다.
	ReleaseFrame();

	DestroyFrameResources();

	SafeRelease(m_dxgiOutput);
	SafeRelease(m_deskDupl);
	SafeRelease(m_capturedTexture);

	m_frameAcquired = false;

	m_duplDesc = {};
	m_outputDesc = {};

	if (m_ownsD3D11Engine && m_D3D11Engine)
	{
		delete m_D3D11Engine;
	}
	m_D3D11Engine = nullptr;
	m_ownsD3D11Engine = false;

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

	// 장치를 만든 어댑터의 output을 사용한다. 어댑터 0으로 고정하지 않는다.
	IDXGIAdapter* adapter = nullptr;
	HRESULT hr = GetDeviceAdapter(m_D3D11Engine, &adapter);
	if (FAILED(hr))
	{
		return hr;
	}

	IDXGIOutput* output = nullptr;
	hr = adapter->EnumOutputs(outputIndex, &output);
	SafeRelease(adapter);
	if (FAILED(hr) || !output)
	{
		return FAILED(hr) ? hr : E_FAIL;
	}

	hr = output->GetDesc(&m_outputDesc);
	if (FAILED(hr))
	{
		SafeRelease(output);
		return hr;
	}

	hr = output->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&m_dxgiOutput));
	SafeRelease(output);
	if (FAILED(hr))
	{
		return hr;
	}

	hr = m_dxgiOutput->DuplicateOutput(m_D3D11Engine->GetD3DDevice(), &m_deskDupl);
	if (FAILED(hr))
	{
		SafeRelease(m_dxgiOutput);
		return hr;
	}

	m_deskDupl->GetDesc(&m_duplDesc);

	return S_OK;
}

bool D3D11DuplicateEngine::CreateFrameResources()
{
	DestroyFrameResources();

	if (!m_D3D11Engine || m_duplDesc.ModeDesc.Width == 0 || m_duplDesc.ModeDesc.Height == 0)
	{
		return false;
	}

	m_frameWidth = m_duplDesc.ModeDesc.Width;
	m_frameHeight = m_duplDesc.ModeDesc.Height;

	if (!InitializeCaptureFramePool())
	{
		// 생성 도중 실패한 슬롯까지 정리한다.
		DestroyFrameResources();
		return false;
	}

	return true;
}

void D3D11DuplicateEngine::DestroyFrameResources()
{
	DestroyCaptureFramePool();

	m_frameWidth = 0;
	m_frameHeight = 0;
}

bool D3D11DuplicateEngine::InitializeCaptureFramePool()
{
	for (size_t i = 0; i < POOL_COUNT; i++)
	{
		CapturedFrameSlot& frameSlot = m_framePool[i];

		frameSlot.frameInfo = {};
		SafeRelease(frameSlot.keyedMutex);
		SafeRelease(frameSlot.texture);
		SafeRelease(frameSlot.copyDoneQuery);
		if (frameSlot.sharedHandle)
		{
			::CloseHandle(frameSlot.sharedHandle);
			frameSlot.sharedHandle = nullptr;
		}

		D3D11_TEXTURE2D_DESC desc = {};
		desc.Width = m_duplDesc.ModeDesc.Width;
		desc.Height = m_duplDesc.ModeDesc.Height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		// 별도 device와 공유하고 GPU 접근을 직렬화한다.
		desc.MiscFlags =
			D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
			D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

		HRESULT hr = m_D3D11Engine->GetD3DDevice()->CreateTexture2D(&desc, nullptr, &frameSlot.texture);
		if (FAILED(hr))
		{
			RecordError(hr);
			return false;
		}

		IDXGIResource1* dxgiResource = nullptr;
		hr = frameSlot.texture->QueryInterface(__uuidof(IDXGIResource1), reinterpret_cast<void**>(&dxgiResource));
		if (FAILED(hr) || !dxgiResource)
		{
			RecordError(hr);
			return false;
		}

		hr = dxgiResource->CreateSharedHandle(
			nullptr,
			DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
			nullptr,
			&frameSlot.sharedHandle);

		SafeRelease(dxgiResource);

		if (FAILED(hr) || !frameSlot.sharedHandle)
		{
			RecordError(hr);
			return false;
		}

		hr = frameSlot.texture->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&frameSlot.keyedMutex));
		if (FAILED(hr) || !frameSlot.keyedMutex)
		{
			RecordError(hr);
			return false;
		}

		// 생산자가 발행 전에 GPU 복사 완료를 확인한다.
		{
			D3D11_QUERY_DESC queryDesc = {};
			queryDesc.Query = D3D11_QUERY_EVENT;
			hr = m_D3D11Engine->GetD3DDevice()->CreateQuery(&queryDesc, &frameSlot.copyDoneQuery);
			if (FAILED(hr))
			{
				RecordError(hr);
				return false;
			}
		}
	}

	return true;
}

void D3D11DuplicateEngine::DestroyCaptureFramePool()
{
	for (size_t i = 0; i < POOL_COUNT; i++)
	{
		CapturedFrameSlot& frameSlot = m_framePool[i];

		SafeRelease(frameSlot.keyedMutex);
		SafeRelease(frameSlot.texture);
		SafeRelease(frameSlot.copyDoneQuery);

		// NT 공유 핸들은 생성한 쪽에서 닫는다.
		if (frameSlot.sharedHandle)
		{
			::CloseHandle(frameSlot.sharedHandle);
			frameSlot.sharedHandle = nullptr;
		}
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

	return m_framePool[slot].sharedHandle;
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
	m_poolState->Close();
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
		::InterlockedIncrement64(&m_skippedFrameCount);

		const HRESULT hr = ReleaseFrame();

		if (FAILED(hr))
		{
			EnterFaulted(CaptureEventCode::Faulted, hr);
		}

		return;
	}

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
		::InterlockedIncrement64(&m_capturedFrameCount);
		if (m_frameCallback)
		{
			m_frameCallback(m_userData);
		}
		break;

	case FramePublishResult::Cancelled:
		break;

	case FramePublishResult::Dropped:
		::InterlockedIncrement64(&m_droppedFrameCount);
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

	IDXGIResource* desktopResource = nullptr;
	DXGI_OUTDUPL_FRAME_INFO frameInfo = {};

	HRESULT hr = m_deskDupl->AcquireNextFrame(timeout_ms, &frameInfo, &desktopResource);
	if (hr == DXGI_ERROR_WAIT_TIMEOUT)
	{
		// 화면 변경이 없는 타임아웃은 오류로 처리하지 않는다.
		::InterlockedIncrement64(&m_timeoutCount);

		return false;
	}

	if (FAILED(hr))
	{
		RecordError(hr);

		const CaptureEventCode code = hr == DXGI_ERROR_ACCESS_LOST
			? CaptureEventCode::AccessLost
			: ((hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
				? CaptureEventCode::DeviceRemoved : CaptureEventCode::Faulted);
		if (code == CaptureEventCode::AccessLost)
			::InterlockedIncrement64(&m_accessLostCount);
		EnterFaulted(code, hr);

		return false;
	}

	m_frameAcquired = true;
	if (!desktopResource)
	{
		EnterFaulted(CaptureEventCode::Faulted, E_POINTER);

		return false;
	}

	SafeRelease(m_capturedTexture);
	hr = desktopResource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&m_capturedTexture));
	SafeRelease(desktopResource);

	if (FAILED(hr) || !m_capturedTexture)
	{
		EnterFaulted(CaptureEventCode::Faulted, FAILED(hr) ? hr : E_POINTER);

		return false;
	}

	// LastPresentTime이 0이면 데스크톱 이미지가 갱신되지 않았다.
	outResult.desktopUpdated = (frameInfo.LastPresentTime.QuadPart != 0);
	outResult.texture = m_capturedTexture;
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

	SafeRelease(m_capturedTexture);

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

	const int slotId = m_poolState->Reserve();
	if (slotId < 0)
	{
		return FramePublishResult::Dropped;
	}

	CapturedFrameSlot& frameSlot = m_framePool[slotId];
	ID3D11DeviceContext* context = m_D3D11Engine->GetD3DDeviceContext();
	if (!context || !frameSlot.texture || !frameSlot.keyedMutex || !frameSlot.copyDoneQuery)
	{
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
			m_poolState->CancelReservation(slotId);
			return FramePublishResult::Cancelled;
		}

		const HRESULT hr = frameSlot.keyedMutex->AcquireSync(FRAME_POOL_MUTEX_KEY, 1);
		if (hr == S_OK)
			break;

		if (hr != WAIT_TIMEOUT)
		{
			error = hr == WAIT_ABANDONED
				? HRESULT_FROM_WIN32(WAIT_ABANDONED) : (FAILED(hr) ? hr : E_FAIL);

			return FramePublishResult::Failed;
		}

		if (::GetTickCount64() - acquireStarted >= FRAME_POOL_MUTEX_TIMEOUT_MS)
		{
			m_poolState->CancelReservation(slotId);

			return FramePublishResult::Dropped;
		}
	}

	{
		D3D11ImmediateContextGuard guard(m_D3D11Engine->GetImmediateContextGate());
		context->CopyResource(frameSlot.texture, capturedTexture);
		context->End(frameSlot.copyDoneQuery);
		// GetData에서는 제출하지 않고 완료 여부만 확인한다.
		context->Flush();
		error = frameSlot.keyedMutex->ReleaseSync(FRAME_POOL_MUTEX_KEY);
	}

	if (FAILED(error))
	{
		return FramePublishResult::Failed;
	}

	// 제출 후 중단/오류가 난 슬롯은 BUSY로 남긴다. 새 generation에서만 재생성한다.
	const FrameCopyWaitResult waitResult = WaitForFrameSlotCopy(frameSlot, error);
	if (waitResult == FrameCopyWaitResult::Cancelled)
	{
		return FramePublishResult::Cancelled;
	}
	if (waitResult != FrameCopyWaitResult::Completed)
	{
		return FramePublishResult::Failed;
	}

	frameSlot.frameInfo = frameInfo;

	return m_poolState->Publish(slotId) ? FramePublishResult::Published : FramePublishResult::Cancelled;
}

D3D11DuplicateEngine::FrameCopyWaitResult D3D11DuplicateEngine::WaitForFrameSlotCopy(
	CapturedFrameSlot& frameSlot, HRESULT& error)
{
	ID3D11DeviceContext* context = m_D3D11Engine->GetD3DDeviceContext();
	const ULONGLONG started = ::GetTickCount64();

	for (;;)
	{
		if (!SleepUnlessStopping(0))
		{
			return FrameCopyWaitResult::Cancelled;
		}

		HRESULT hr;
		{
			D3D11ImmediateContextGuard guard(m_D3D11Engine->GetImmediateContextGate());
			hr = context->GetData(frameSlot.copyDoneQuery, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
		}

		if (hr == S_OK)
		{
			return FrameCopyWaitResult::Completed;
		}

		if (hr != S_FALSE)
		{
			error = FAILED(hr) ? hr : E_FAIL;
			return FrameCopyWaitResult::Failed;
		}

		if (::GetTickCount64() - started >= kCopyTimeout_ms)
		{
			error = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
			return FrameCopyWaitResult::TimedOut;
		}

		if (!SleepUnlessStopping(1))
		{
			return FrameCopyWaitResult::Cancelled;
		}
	}
}

CapturedFrameHandle D3D11DuplicateEngine::GetLatestFrameHandle()
{
	const CaptureFramePoolState::Lease lease = m_poolState->Acquire();
	if (lease.leaseId == 0)
	{
		return {};
	}

	// lease가 먼저 잡혀 있으므로 Shutdown은 AddRef 중에도 풀을 파괴할 수 없다.
	ID3D11Texture2D* texture = m_framePool[lease.slotId].texture;
	texture->AddRef();

	return { texture, lease.slotId, lease.frameId, lease.generation, lease.leaseId };
}

void D3D11DuplicateEngine::ReleaseLatestFrameHandle(CapturedFrameHandle& handle)
{
	if (!handle.texture && handle.leaseId == 0)
	{
		return;
	}

	const CaptureFramePoolState::Lease lease = { handle.slotId, handle.frameId, handle.generation, handle.leaseId };
	const bool released = m_poolState->Release(lease, [this, &handle](int slotId)
		{
			if (handle.texture != m_framePool[slotId].texture)
			{
				return false;
			}
			handle.texture->Release();
			return true;
		});

	if (!released)
	{
		// 복제 핸들/다른 generation의 반납은 COM 객체와 현재 슬롯을 건드리지 않는다.
		::InterlockedIncrement64(&m_invalidReleaseCount);
	}

	handle = {};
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
	m_poolState->Close();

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

CaptureStats D3D11DuplicateEngine::GetStats() const
{
	const auto read64 = [](const volatile LONG64& value) -> uint64_t
	{
		return static_cast<uint64_t>(::ReadAcquire64(&value));
	};

	CaptureStats stats = {};
	stats.capturedFrames = read64(m_capturedFrameCount);
	stats.skippedFrames = read64(m_skippedFrameCount);
	stats.droppedFrames = read64(m_droppedFrameCount);
	stats.timeoutCount = read64(m_timeoutCount);
	stats.accessLostCount = read64(m_accessLostCount);
	stats.invalidReleaseCount = read64(m_invalidReleaseCount);
	stats.lastError = static_cast<HRESULT>(::ReadAcquire(&m_lastError));

	return stats;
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
	IDXGIAdapter* adapter = nullptr;
	if (FAILED(GetDeviceAdapter(m_D3D11Engine, &adapter)))
	{
		return 0;
	}

	uint32_t count = 0;
	IDXGIOutput* output = nullptr;
	while (adapter->EnumOutputs(count, &output) == S_OK)
	{
		++count;
		SafeRelease(output);
	}

	SafeRelease(output);
	SafeRelease(adapter);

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
