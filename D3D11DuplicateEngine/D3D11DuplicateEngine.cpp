#include "pch.h"
#include "D3D11DuplicateEngine.h"
#include "D3D11DuplicateThread.h"

#include "../../../Module/D3D11Engine/Core/D3D11RenderEngine.h"
#include "../../../Module/Core/DirectX/DxSafeRelease.h"

using namespace Core::DirectX;

namespace
{
	constexpr UINT kAcquireTimeout_ms = 500;

	constexpr uint32_t kReconnectMinDelay_ms = 50;
	constexpr uint32_t kReconnectMaxDelay_ms = 500;

	// 재연결 통지는 시도 횟수 기준으로 제한한다.
	constexpr uint32_t kReconnectNotifyInterval = 20;

	constexpr uint32_t kFaultedIdleDelay_ms = 50;
}

D3D11DuplicateEngine::~D3D11DuplicateEngine()
{
	Shutdown();
}

bool D3D11DuplicateEngine::SetImmediateContextGateEnabled(bool enabled)
{
	if (IsInitialized())
		return false;

	m_immediateContextGateEnabled = enabled;
	m_immediateContextGateSettingExplicit = true;
	return true;
}

bool D3D11DuplicateEngine::SetWaitForFrameCopyCompletion(bool enabled)
{
	if (IsInitialized())
		return false;

	m_waitForFrameCopyCompletion = enabled;
	return true;
}

bool D3D11DuplicateEngine::SetFramePoolSharable(bool enabled)
{
	if (m_initialized)
		return false;

	m_framePoolSharable = enabled;
	return true;
}

bool D3D11DuplicateEngine::Initialize(D3D11RenderEngine* D3D11Engine, uint32_t outputIndex)
{
	if (IsInitialized())
	{
		Shutdown();
	}

	if (D3D11Engine)
	{
		m_D3D11Engine = D3D11Engine;
		m_ownsD3D11Engine = false;

		if (m_immediateContextGateSettingExplicit &&
			m_D3D11Engine->IsImmediateContextGateEnabled() != m_immediateContextGateEnabled)
		{
			// 외부 엔진의 게이트 설정은 초기화 전에 맞춰야 한다.
			if (!m_D3D11Engine->SetImmediateContextGateEnabled(m_immediateContextGateEnabled))
			{
				m_D3D11Engine = nullptr;
				return false;
			}
		}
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
			return false;
		m_ownsD3D11Engine = true;

		if (!m_D3D11Engine->SetImmediateContextGateEnabled(m_immediateContextGateEnabled))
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

	// 재연결에서도 사용할 모니터 인덱스를 먼저 저장한다.
	m_outputIndex = outputIndex;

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

	m_initialized = true;
	SetCaptureState(CaptureState::Running);

	return true;
}

void D3D11DuplicateEngine::Shutdown()
{
	StopThread();

	// duplication 해제 전에 획득한 프레임을 반환한다.
	ReleaseFrame();

	DestroyFrameResources();

	SafeRelease(m_dxgiOutput);
	SafeRelease(m_deskDupl);
	SafeRelease(m_capturedTexture);

	m_frameAcquired = false;

	m_reconnectAttempt = 0;
	m_reconnectDelay_ms = kReconnectMinDelay_ms;
	m_deviceRemovedNotified = false;
	m_duplDesc = {};
	m_outputDesc = {};

	if (m_mouseInfo.shapeBuffer)
	{
		delete[] m_mouseInfo.shapeBuffer;
		m_mouseInfo.shapeBuffer = nullptr;
	}

	if (m_metaDataBuffer)
	{
		delete[] m_metaDataBuffer;
		m_metaDataBuffer = nullptr;
	}
	m_metaDataSize = 0;

	m_mouseInfo.bufferSize = 0;
	m_mouseInfo.visible = false;
	m_mouseInfo.whoUpdatedPositionLast = 0;

	::ZeroMemory(&m_mouseInfo.shapeInfo, sizeof(m_mouseInfo.shapeInfo));
	::ZeroMemory(&m_mouseInfo.position, sizeof(m_mouseInfo.position));
	::ZeroMemory(&m_mouseInfo.lastTimeStamp, sizeof(m_mouseInfo.lastTimeStamp));

	if (m_ownsD3D11Engine && m_D3D11Engine)
	{
		delete m_D3D11Engine;
	}
	m_D3D11Engine = nullptr;
	m_ownsD3D11Engine = false;

	m_initialized = false;
	SetCaptureState(CaptureState::Idle);
}

// 재시도를 위해 실패 경로에서도 획득한 리소스를 해제해야 한다.
HRESULT D3D11DuplicateEngine::InitializeDuplication(uint32_t outputIndex)
{
	if (!m_D3D11Engine)
		return E_FAIL;

	IDXGIFactory2* factory = m_D3D11Engine->GetDXGIFactory();
	if (!factory)
		return E_FAIL;

	IDXGIAdapter1* adapter = nullptr;
	if (FAILED(factory->EnumAdapters1(0, &adapter)) || !adapter)
		return E_FAIL;

	IDXGIOutput* output = nullptr;
	HRESULT hr = adapter->EnumOutputs(outputIndex, &output);
	SafeRelease(adapter);
	if (FAILED(hr) || !output)
		return FAILED(hr) ? hr : E_FAIL;

	output->GetDesc(&m_outputDesc);

	hr = output->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&m_dxgiOutput));
	SafeRelease(output);
	if (FAILED(hr))
		return hr;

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
		return false;

	m_frameWidth = m_duplDesc.ModeDesc.Width;
	m_frameHeight = m_duplDesc.ModeDesc.Height;

	return InitializeCaptureFramePool();
}

void D3D11DuplicateEngine::DestroyFrameResources()
{
	DestroyCaptureFramePool();

	m_frameWidth = 0;
	m_frameHeight = 0;
}

bool D3D11DuplicateEngine::InitializeCaptureFramePool()
{
	::InterlockedExchange64(&m_latestFrameId, 0);
	::InterlockedExchange(&m_latestFrameSlotId, -1);
	::InterlockedExchange64(&m_droppedFrameCount, 0);

	for (size_t i = 0; i < POOL_COUNT; i++)
	{
		CapturedFrameSlot& frameSlot = m_framePool[i];

		::InterlockedExchange64(&frameSlot.frameId, 0);
		frameSlot.frameInfo = {};
		frameSlot.mouseInfo = {};
		::InterlockedExchange(&frameSlot.status, FrameStatus::EMPTY);
		::InterlockedExchange(&frameSlot.referenceCount, 0);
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
		desc.MiscFlags = m_framePoolSharable
			? (D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE)
			: 0;

		HRESULT hr = m_D3D11Engine->GetD3DDevice()->CreateTexture2D(&desc, nullptr, &frameSlot.texture);
		if (FAILED(hr))
			return false;

		if (m_framePoolSharable)
		{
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
		}

		// 소비자가 GPU 복사 완료를 확인할 EVENT 쿼리.
		if (m_waitForFrameCopyCompletion)
		{
			D3D11_QUERY_DESC queryDesc = {};
			queryDesc.Query = D3D11_QUERY_EVENT;
			hr = m_D3D11Engine->GetD3DDevice()->CreateQuery(&queryDesc, &frameSlot.copyDoneQuery);
			if (FAILED(hr))
				return false;
		}
	}

	return true;
}

void D3D11DuplicateEngine::DestroyCaptureFramePool()
{
	::InterlockedExchange64(&m_latestFrameId, 0);
	::InterlockedExchange(&m_latestFrameSlotId, -1);
	::InterlockedExchange64(&m_droppedFrameCount, 0);

	for (size_t i = 0; i < POOL_COUNT; i++)
	{
		CapturedFrameSlot& frameSlot = m_framePool[i];

		::InterlockedExchange(&frameSlot.status, FrameStatus::EMPTY);
		::InterlockedExchange(&frameSlot.referenceCount, 0);
		::InterlockedExchange64(&frameSlot.frameId, 0);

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
	if (!m_framePoolSharable || slot >= POOL_COUNT)
		return nullptr;

	return m_framePool[slot].sharedHandle;
}

// 콜백 등록 전에 프레임이 발행되지 않도록 Start 시 스레드를 생성한다.
bool D3D11DuplicateEngine::StartThread()
{
	if (!IsInitialized())
		return false;

	if (m_duplicateThread && m_duplicateThread->IsRunning())
		return false;

	if (!m_duplicateThread)
	{
		m_duplicateThread = new D3D11DuplicateThread(this);
		if (!m_duplicateThread)
			return false;
	}

	return m_duplicateThread->Start();
}

void D3D11DuplicateEngine::StopThread()
{
	if (!m_duplicateThread)
		return;

	m_duplicateThread->Stop();
	delete m_duplicateThread;
	m_duplicateThread = nullptr;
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
	switch (GetCaptureState())
	{
	case CaptureState::Running:
		break;

	case CaptureState::Reconnecting:
		RecoverDuplication();
		return;

	case CaptureState::Faulted:
		// Faulted 상태는 호출자의 Shutdown/Initialize로 복구한다.
		SleepUnlessStopping(kFaultedIdleDelay_ms);
		return;

	default:
		SleepUnlessStopping(1);
		return;
	}

#if defined(_DEBUG)
	if (::InterlockedExchange(&m_debugForceAccessLoss, FALSE) != FALSE)
	{
		EnterReconnecting(DXGI_ERROR_ACCESS_LOST);
		return;
	}
#endif

	CaptureFrameResult captureFrame = {};

	if (!AcquireFrame(kAcquireTimeout_ms, captureFrame))
	{
		return;
	}

	if (!captureFrame.texture)
		return;

	if (!captureFrame.desktopUpdated && IsSkipUnchangedFramesEnabled())
	{
		ReleaseFrame();
		return;
	}

	CopyCaptureTextureToPool(captureFrame.texture, captureFrame.frameInfo, captureFrame.mouseInfo);

	::InterlockedIncrement64(&m_capturedFrameCount);

	// 콜백에서 시작할 GPU 작업과 겹치지 않도록 duplication 프레임을 먼저 반환한다.
	ReleaseFrame();

	if (m_frameCallback)
	{
		m_frameCallback(m_userData);
	}
}

bool D3D11DuplicateEngine::AcquireFrame(UINT timeout_ms, CaptureFrameResult& outResult)
{
	if (!IsInitialized())
		return false;

	outResult.texture = nullptr;
	outResult.frameInfo = {};
	outResult.metaData = nullptr;
	outResult.dirtyCount = 0;
	outResult.moveCount = 0;
	outResult.mouseInfo = m_mouseInfo;

	IDXGIResource* desktopResource = nullptr;
	DXGI_OUTDUPL_FRAME_INFO frameInfo = {};

	HRESULT hr = m_deskDupl->AcquireNextFrame(timeout_ms, &frameInfo, &desktopResource);
	if (hr == DXGI_ERROR_WAIT_TIMEOUT)
	{
		// 화면 변경이 없는 타임아웃은 오류로 처리하지 않는다.
		::InterlockedIncrement64(&m_timeoutCount);
		return true;
	}

	if (FAILED(hr))
	{
		RecordError(hr);

		EnterReconnecting(hr);
		return false;
	}

	m_frameAcquired = true;

	SafeRelease(m_capturedTexture);
	hr = desktopResource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&m_capturedTexture));
	SafeRelease(desktopResource);
	if (FAILED(hr) || !m_capturedTexture)
	{
		ReleaseFrame();
		return false;
	}

	if (m_useMouseInfo)
	{
		if (!UpdateMouseInfo(frameInfo))
		{
			ReleaseFrame();
			return false;
		}
	}

	if (m_useMoveDiryInfo)
	{
		if (!UpdateDirtyMoveInfo(frameInfo, outResult))
		{
			ReleaseFrame();
			return false;
		}
	}

	// LastPresentTime이 0이면 데스크톱 이미지가 갱신되지 않았다.
	outResult.desktopUpdated = (frameInfo.LastPresentTime.QuadPart != 0);

	const bool skipThisFrame = !outResult.desktopUpdated && IsSkipUnchangedFramesEnabled();
	if (skipThisFrame)
	{
		::InterlockedIncrement64(&m_skippedFrameCount);

		outResult.texture = m_capturedTexture;
		outResult.frameInfo = frameInfo;
		if (m_useMouseInfo)
			outResult.mouseInfo = m_mouseInfo;

		return true;
	}

	outResult.texture = m_capturedTexture;
	outResult.frameInfo = frameInfo;
	if (m_useMouseInfo)
	{
		outResult.mouseInfo = m_mouseInfo;
	}

	return true;
}

void D3D11DuplicateEngine::ReleaseFrame()
{
	if (m_deskDupl && m_frameAcquired)
	{
		// 다른 스레드의 immediate context 작업과 표면 반환 순서를 맞춘다.
		D3D11ImmediateContextGuard contextGuard(
			m_D3D11Engine ? m_D3D11Engine->GetImmediateContextGate() : nullptr);
		HRESULT hr = m_deskDupl->ReleaseFrame();
		m_frameAcquired = false;

		if (FAILED(hr))
			return;
	}

	SafeRelease(m_capturedTexture);
}

// 커서 정보는 변경분만 전달되므로 이전 상태에 누적한다.
bool D3D11DuplicateEngine::UpdateMouseInfo(DXGI_OUTDUPL_FRAME_INFO& frameInfo)
{
	if (!m_useMouseInfo)
		return true;

	if (frameInfo.LastMouseUpdateTime.QuadPart == 0)
		return true;

	bool UpdatePosition = true;

	// 다른 모니터가 갱신한 커서의 표시 상태를 덮어쓰지 않는다.
	if (!frameInfo.PointerPosition.Visible && (m_mouseInfo.whoUpdatedPositionLast != m_outputIndex))
	{
		UpdatePosition = false;
	}

	// 여러 모니터에서 보이는 커서는 최신 위치 보고를 우선한다.
	if (frameInfo.PointerPosition.Visible && m_mouseInfo.visible && (m_mouseInfo.whoUpdatedPositionLast != m_outputIndex) && (m_mouseInfo.lastTimeStamp.QuadPart > frameInfo.LastMouseUpdateTime.QuadPart))
	{
		UpdatePosition = false;
	}

	if (UpdatePosition)
	{
		m_mouseInfo.position.x = frameInfo.PointerPosition.Position.x + m_outputDesc.DesktopCoordinates.left;
		m_mouseInfo.position.y = frameInfo.PointerPosition.Position.y + m_outputDesc.DesktopCoordinates.top;
		m_mouseInfo.whoUpdatedPositionLast = m_outputIndex;
		m_mouseInfo.lastTimeStamp = frameInfo.LastMouseUpdateTime;
		m_mouseInfo.visible = frameInfo.PointerPosition.Visible != 0;
	}

	if (frameInfo.PointerShapeBufferSize == 0)
	{
		return true;
	}

	if (frameInfo.PointerShapeBufferSize > m_mouseInfo.bufferSize)
	{
		if (m_mouseInfo.shapeBuffer)
		{
			delete[] m_mouseInfo.shapeBuffer;
			m_mouseInfo.shapeBuffer = nullptr;
		}
		m_mouseInfo.shapeBuffer = new BYTE[frameInfo.PointerShapeBufferSize];
		if (!m_mouseInfo.shapeBuffer)
		{
			m_mouseInfo.bufferSize = 0;
			return false;
		}

		m_mouseInfo.bufferSize = frameInfo.PointerShapeBufferSize;
	}

	UINT BufferSizeRequired;
	HRESULT hr = m_deskDupl->GetFramePointerShape(frameInfo.PointerShapeBufferSize, reinterpret_cast<VOID*>(m_mouseInfo.shapeBuffer), &BufferSizeRequired, &(m_mouseInfo.shapeInfo));
	if (FAILED(hr))
	{
		delete[] m_mouseInfo.shapeBuffer;
		m_mouseInfo.shapeBuffer = nullptr;
		m_mouseInfo.bufferSize = 0;
		return false;
	}

	return true;
}

bool D3D11DuplicateEngine::UpdateDirtyMoveInfo(DXGI_OUTDUPL_FRAME_INFO& frameInfo, CaptureFrameResult& outResult)
{
	if (!m_useMoveDiryInfo)
		return true;

	HRESULT hr = S_OK;

	outResult.metaData = nullptr;
	outResult.dirtyCount = 0;
	outResult.moveCount = 0;

	if (frameInfo.TotalMetadataBufferSize)
	{
		if (frameInfo.TotalMetadataBufferSize > m_metaDataSize)
		{
			if (m_metaDataBuffer)
			{
				delete[] m_metaDataBuffer;
				m_metaDataBuffer = nullptr;
			}
			m_metaDataBuffer = new BYTE[frameInfo.TotalMetadataBufferSize];
			if (!m_metaDataBuffer)
			{
				m_metaDataSize = 0;
				outResult.moveCount = 0;
				outResult.dirtyCount = 0;
				return false;
			}
			m_metaDataSize = frameInfo.TotalMetadataBufferSize;
		}

		UINT BufSize = frameInfo.TotalMetadataBufferSize;

		// 메타데이터 버퍼는 move 목록 뒤에 dirty 목록을 배치한다.
		hr = m_deskDupl->GetFrameMoveRects(BufSize, reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(m_metaDataBuffer), &BufSize);
		if (FAILED(hr))
		{
			outResult.moveCount = 0;
			outResult.dirtyCount = 0;
			return false;
		}
		outResult.moveCount = BufSize / sizeof(DXGI_OUTDUPL_MOVE_RECT);

		BYTE* DirtyRects = m_metaDataBuffer + BufSize;
		BufSize = frameInfo.TotalMetadataBufferSize - BufSize;

		hr = m_deskDupl->GetFrameDirtyRects(BufSize, reinterpret_cast<RECT*>(DirtyRects), &BufSize);
		if (FAILED(hr))
		{
			outResult.moveCount = 0;
			outResult.dirtyCount = 0;
			return false;
		}
		outResult.dirtyCount = BufSize / sizeof(RECT);

		outResult.metaData = m_metaDataBuffer;
	}

	return true;
}

void D3D11DuplicateEngine::CopyCaptureTextureToPool(ID3D11Texture2D* capturedTexture, const DXGI_OUTDUPL_FRAME_INFO& frameInfo, const PTR_INFO& mouseInfo)
{
	if (!capturedTexture)
		return;

	const LONG64 nextFrameId = GetLatestFrameID() + 1;
	const LONG latestSlotId = GetLatestFrameSlotID();
	const LONG startSlotId = latestSlotId >= 0 ? ((latestSlotId + 1) & (POOL_COUNT - 1)) : 0;

	for (size_t offset = 0; offset < POOL_COUNT; ++offset)
	{
		const LONG slotId = (startSlotId + static_cast<LONG>(offset)) & (POOL_COUNT - 1);
		CapturedFrameSlot& frameSlot = m_framePool[slotId];

		if (!frameSlot.texture)
			continue;

		const LONG referenceCount = ::ReadAcquire(&frameSlot.referenceCount);
		if (referenceCount != 0)
			continue;

		const LONG previousStatus = ::ReadAcquire(&frameSlot.status);
		if (previousStatus == FrameStatus::BUSY)
			continue;

		if (::InterlockedCompareExchange(&frameSlot.status, FrameStatus::BUSY, previousStatus) != previousStatus)
			continue;

		if (::ReadAcquire(&frameSlot.referenceCount) != 0)
		{
			::InterlockedExchange(&frameSlot.status, previousStatus);
			continue;
		}

		{
			D3D11ImmediateContextGuard contextGuard(m_D3D11Engine->GetImmediateContextGate());
			ID3D11DeviceContext* context = m_D3D11Engine->GetD3DDeviceContext();
			if (!context)
			{
				::InterlockedExchange(&frameSlot.status, previousStatus);
				return;
			}

			if (frameSlot.keyedMutex)
			{
				const HRESULT acquireResult = frameSlot.keyedMutex->AcquireSync(
					FRAME_POOL_MUTEX_KEY, FRAME_POOL_MUTEX_TIMEOUT_MS);
				if (acquireResult != S_OK)
				{
					::InterlockedExchange(&frameSlot.status, previousStatus);

					continue;
				}
			}

			context->CopyResource(frameSlot.texture, capturedTexture);
			if (frameSlot.copyDoneQuery)
			{
				context->End(frameSlot.copyDoneQuery);
			}
			else
			{
				// 완료 쿼리가 없으면 프레임 반환 전에 Flush로 복사 명령을 제출한다.
				context->Flush();
			}

			if (frameSlot.keyedMutex)
			{
				frameSlot.keyedMutex->ReleaseSync(FRAME_POOL_MUTEX_KEY);
			}
		}

		// 슬롯을 frameId → READY 순으로 완성한 뒤 최신 슬롯과 프레임 ID를 발행한다.
		frameSlot.frameInfo = frameInfo;
		frameSlot.mouseInfo = mouseInfo;

		::InterlockedExchange64(&frameSlot.frameId, nextFrameId);
		::InterlockedExchange(&frameSlot.status, FrameStatus::READY);
		::InterlockedExchange(&m_latestFrameSlotId, slotId);
		::InterlockedExchange64(&m_latestFrameId, nextFrameId);

		return;
	}

	::InterlockedIncrement64(&m_droppedFrameCount);
}

bool D3D11DuplicateEngine::WaitForFrameSlotCopy(CapturedFrameSlot& frameSlot)
{
	if (!frameSlot.copyDoneQuery)
		return true;

	ID3D11DeviceContext* context = m_D3D11Engine ? m_D3D11Engine->GetD3DDeviceContext() : nullptr;
	if (!context)
		return false;

	for (;;)
	{
		HRESULT hr = S_FALSE;
		{
			D3D11ImmediateContextGuard contextGuard(m_D3D11Engine->GetImmediateContextGate());
			hr = context->GetData(frameSlot.copyDoneQuery, nullptr, 0, 0);
		}
		if (hr == S_OK)
			return true;

		if (hr != S_FALSE)
			return false;

		::Sleep(0);
	}
}

CapturedFrameHandle D3D11DuplicateEngine::GetLatestFrameHandle()
{
	CapturedFrameHandle handle = {};

	if (!IsInitialized())
		return handle;

	for (size_t attempt = 0; attempt < POOL_COUNT; ++attempt)
	{
		const LONG64 latestFrameId = GetLatestFrameID();
		const LONG slotId = GetLatestFrameSlotID();

		if (latestFrameId <= 0 || slotId < 0 || slotId >= static_cast<LONG>(POOL_COUNT))
			return handle;

		CapturedFrameSlot& frameSlot = m_framePool[slotId];
		const LONG status = ::ReadAcquire(&frameSlot.status);
		const LONG64 slotFrameId = ::ReadAcquire64(&frameSlot.frameId);

		if (status != FrameStatus::READY || slotFrameId != latestFrameId || !frameSlot.texture)
			continue;

		::InterlockedIncrement(&frameSlot.referenceCount);

		const LONG statusAfter = ::ReadAcquire(&frameSlot.status);
		const LONG64 slotFrameIdAfter = ::ReadAcquire64(&frameSlot.frameId);
		const LONG64 latestFrameIdAfter = GetLatestFrameID();
		const LONG latestSlotIdAfter = GetLatestFrameSlotID();

		if (statusAfter == FrameStatus::READY &&
			slotFrameIdAfter == latestFrameId &&
			latestFrameIdAfter == latestFrameId &&
			latestSlotIdAfter == slotId)
		{
			if (!WaitForFrameSlotCopy(frameSlot))
			{
				::InterlockedDecrement(&frameSlot.referenceCount);
				return handle;
			}

			frameSlot.texture->AddRef();
			handle.texture = frameSlot.texture;
			handle.slotId = slotId;
			handle.frameId = static_cast<uint64_t>(latestFrameId);
			return handle;
		}

		::InterlockedDecrement(&frameSlot.referenceCount);
	}

	return handle;
}

void D3D11DuplicateEngine::ReleaseLatestFrameHandle(CapturedFrameHandle& handle)
{
	ID3D11Texture2D* texture = handle.texture;
	const LONG slotId = handle.slotId;

	handle.texture = nullptr;
	handle.slotId = -1;
	handle.frameId = 0ULL;

	if (!texture)
		return;

	texture->Release();

	if (slotId < 0 || slotId >= static_cast<LONG>(POOL_COUNT))
	{
		// 슬롯을 특정할 수 없으면 참조 카운트를 변경하지 않는다.
		::InterlockedIncrement64(&m_invalidReleaseCount);
		return;
	}

	CapturedFrameSlot& frameSlot = m_framePool[slotId];

	if (::InterlockedDecrement(&frameSlot.referenceCount) < 0)
	{
		// 이중 반납으로 음수가 된 참조 카운트를 복구한다.
		::InterlockedExchange(&frameSlot.referenceCount, 0);
		::InterlockedIncrement64(&m_invalidReleaseCount);
	}
}

LONG64 D3D11DuplicateEngine::GetLatestFrameID()
{
	return ::ReadAcquire64(&m_latestFrameId);
}

LONG D3D11DuplicateEngine::GetLatestFrameSlotID()
{
	return ::ReadAcquire(&m_latestFrameSlotId);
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

bool D3D11DuplicateEngine::IsDeviceLost() const
{
	if (!m_D3D11Engine)
		return true;

	ID3D11Device1* device = m_D3D11Engine->GetD3DDevice();
	if (!device)
		return true;

	return FAILED(device->GetDeviceRemovedReason());
}

void D3D11DuplicateEngine::EnterReconnecting(HRESULT hr)
{
	RecordError(hr);

	// 재연결 전에 획득한 프레임을 반환한다.
	ReleaseFrame();

	if (GetCaptureState() == CaptureState::Reconnecting)
		return;

	::InterlockedIncrement64(&m_accessLostCount);

	m_reconnectAttempt = 0;
	m_reconnectDelay_ms = kReconnectMinDelay_ms;

	SetCaptureState(CaptureState::Reconnecting);
	NotifyEvent(CaptureEventCode::AccessLost, hr);
}

void D3D11DuplicateEngine::EnterFaulted(CaptureEventCode code, HRESULT hr)
{
	RecordError(hr);
	ReleaseFrame();

	SetCaptureState(CaptureState::Faulted);
	NotifyEvent(code, hr);
}

void D3D11DuplicateEngine::BackoffReconnectDelay()
{
	// 백오프 대기도 정지 이벤트가 오면 즉시 중단한다.
	SleepUnlessStopping(m_reconnectDelay_ms);

	m_reconnectDelay_ms = (m_reconnectDelay_ms * 2 < kReconnectMaxDelay_ms)
		? m_reconnectDelay_ms * 2
		: kReconnectMaxDelay_ms;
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

bool D3D11DuplicateEngine::RecreateLostDevice()
{
	HRESULT reason = DXGI_ERROR_DEVICE_REMOVED;
	if (m_D3D11Engine)
	{
		ID3D11Device1* device = m_D3D11Engine->GetD3DDevice();
		if (device)
			reason = device->GetDeviceRemovedReason();
	}

	if (!m_deviceRemovedNotified)
	{
		m_deviceRemovedNotified = true;
		NotifyEvent(CaptureEventCode::DeviceRemoved, reason);
	}

	if (!m_ownsD3D11Engine || !m_D3D11Engine)
	{
		// 외부 엔진의 디바이스 재생성은 소유자에게 맡긴다.
		EnterFaulted(CaptureEventCode::DeviceRemoved, reason);
		return false;
	}

	DestroyFrameResources();
	SafeRelease(m_deskDupl);
	SafeRelease(m_dxgiOutput);

	m_D3D11Engine->DiscardDevice();
	if (!m_D3D11Engine->RecreateDevice())
		return false;

	::InterlockedIncrement64(&m_deviceRecreateCount);
	m_deviceRemovedNotified = false;

	// 디바이스 재생성 후 소비자는 텍스처와 공유 핸들을 다시 얻어야 한다.
	NotifyEvent(CaptureEventCode::DeviceRecreated, S_OK);
	return true;
}

// 캡처 반복당 한 번만 재연결을 시도해 정지 요청에 응답한다.
void D3D11DuplicateEngine::RecoverDuplication()
{
	++m_reconnectAttempt;

	ReleaseFrame();
	SafeRelease(m_deskDupl);
	SafeRelease(m_dxgiOutput);

	if (IsDeviceLost())
	{
		if (!RecreateLostDevice())
		{
			if (GetCaptureState() != CaptureState::Faulted)
				BackoffReconnectDelay();
			return;
		}
	}

	const HRESULT hr = InitializeDuplication(m_outputIndex);
	if (FAILED(hr))
	{
		RecordError(hr);

		// 보안 데스크톱 등으로 재연결이 지연될 때 통지 빈도를 제한한다.
		if ((m_reconnectAttempt % kReconnectNotifyInterval) == 0)
			NotifyEvent(CaptureEventCode::Reconnecting, hr);

		BackoffReconnectDelay();
		return;
	}

	if (m_duplDesc.ModeDesc.Width != m_frameWidth ||
		m_duplDesc.ModeDesc.Height != m_frameHeight)
	{
		if (!CreateFrameResources())
		{
			EnterFaulted(CaptureEventCode::Faulted, E_FAIL);
			return;
		}

		NotifyEvent(CaptureEventCode::ModeChanged, S_OK);
	}

	m_reconnectAttempt = 0;
	m_reconnectDelay_ms = kReconnectMinDelay_ms;
	::InterlockedIncrement64(&m_reconnectCount);

	SetCaptureState(CaptureState::Running);
	NotifyEvent(CaptureEventCode::Reconnected, S_OK);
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
	stats.reconnectCount = read64(m_reconnectCount);
	stats.deviceRecreateCount = read64(m_deviceRecreateCount);
	stats.invalidReleaseCount = read64(m_invalidReleaseCount);
	stats.lastError = static_cast<HRESULT>(::ReadAcquire(&m_lastError));

	return stats;
}

// 캡처 중 초기화하면 동시에 증가한 통계 일부가 유실될 수 있다.
void D3D11DuplicateEngine::ResetStats()
{
	::InterlockedExchange64(&m_capturedFrameCount, 0);
	::InterlockedExchange64(&m_skippedFrameCount, 0);
	::InterlockedExchange64(&m_droppedFrameCount, 0);
	::InterlockedExchange64(&m_timeoutCount, 0);
	::InterlockedExchange64(&m_accessLostCount, 0);
	::InterlockedExchange64(&m_reconnectCount, 0);
	::InterlockedExchange64(&m_deviceRecreateCount, 0);
	::InterlockedExchange64(&m_invalidReleaseCount, 0);
	::InterlockedExchange(&m_lastError, S_OK);
}

#if defined(_DEBUG)
void D3D11DuplicateEngine::DebugSimulateAccessLoss()
{
	// duplication 접근은 캡처 스레드에서 수행해 경쟁을 피한다.
	::InterlockedExchange(&m_debugForceAccessLoss, TRUE);
}
#endif

void D3D11DuplicateEngine::SetSkipUnchangedFrames(bool enabled)
{
	::InterlockedExchange(&m_skipUnchangedFrames, enabled ? TRUE : FALSE);
}

bool D3D11DuplicateEngine::IsSkipUnchangedFramesEnabled() const
{
	return ::ReadAcquire(&m_skipUnchangedFrames) != FALSE;
}

void D3D11DuplicateEngine::SetTargetFps(uint64_t fps)
{
	::WriteRelease64(&m_captureFPS, static_cast<LONG64>(fps));
}

uint64_t D3D11DuplicateEngine::GetTargetFps() const
{
	return static_cast<uint64_t>(::ReadAcquire64(&m_captureFPS));
}

CaptureState D3D11DuplicateEngine::GetCaptureState() const
{
	return static_cast<CaptureState>(::ReadAcquire(&m_captureState));
}

uint64_t D3D11DuplicateEngine::GetDroppedFrameCount()
{
	return static_cast<uint64_t>(::ReadAcquire64(&m_droppedFrameCount));
}

bool D3D11DuplicateEngine::IsImmediateContextGateEnabled() const
{
	return m_D3D11Engine
		? m_D3D11Engine->IsImmediateContextGateEnabled()
		: m_immediateContextGateEnabled;
}

uint32_t D3D11DuplicateEngine::GetOutputCount() const
{
	if (!m_D3D11Engine)
		return 0;

	IDXGIFactory2* factory = m_D3D11Engine->GetDXGIFactory();
	IDXGIAdapter1* adapter = nullptr;
	uint32_t count = 0;

	if (SUCCEEDED(factory->EnumAdapters1(0, &adapter)))
	{
		IDXGIOutput* output = nullptr;
		while (adapter->EnumOutputs(count, &output) != DXGI_ERROR_NOT_FOUND)
		{
			count++;
			SafeRelease(output);
		}
		SafeRelease(adapter);
	}

	return count;
}

uint32_t D3D11DuplicateEngine::GetOutputWidth()
{
	if (!m_D3D11Engine)
		return 0;

	if (!IsInitialized())
		return 0;

	return m_duplDesc.ModeDesc.Width;
}

uint32_t D3D11DuplicateEngine::GetOutputHeight()
{
	if (!m_D3D11Engine)
		return 0;

	if (!IsInitialized())
		return 0;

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
