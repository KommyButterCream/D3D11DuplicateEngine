#include "pch.h"
#include "D3D11DuplicateEngine.h"
#include "D3D11DuplicateEngine_Impl.h"

#include <memory> // for std::make_unique
#include <cstdint> // for std::uint32_t, std::uint64_t

D3D11DuplicateEngine::D3D11DuplicateEngine()
    : m_impl(std::make_unique<D3D11DuplicateEngine_Impl>())
{
}

D3D11DuplicateEngine::~D3D11DuplicateEngine() = default;

bool D3D11DuplicateEngine::Initialize(D3D11RenderEngine& captureEngine, const CaptureConfig& config)
{
    return m_impl->Initialize(captureEngine, config);
}

void D3D11DuplicateEngine::Shutdown()
{
    m_impl->Shutdown();
}

bool D3D11DuplicateEngine::StartThread()
{
    return m_impl->StartThread();
}

void D3D11DuplicateEngine::StopThread()
{
    m_impl->StopThread();
}

std::uint32_t D3D11DuplicateEngine::GetFramePoolCount() const noexcept
{
    return m_impl->GetFramePoolCount();
}

HANDLE D3D11DuplicateEngine::GetFramePoolSharedHandle(std::uint32_t slot) const noexcept
{
    return m_impl->GetFramePoolSharedHandle(slot);
}

void D3D11DuplicateEngine::SetFrameCaptureCallback(FrameCallback funcCallback, void* userData) noexcept
{
    m_impl->SetFrameCaptureCallback(funcCallback, userData);
}

void D3D11DuplicateEngine::SetCaptureEventCallback(CaptureEventCallback funcCallback, void* userData) noexcept
{
    m_impl->SetCaptureEventCallback(funcCallback, userData);
}

FrameLease D3D11DuplicateEngine::AcquireLatestFrame()
{
    return m_impl->AcquirePublishedFrame();
}

HRESULT D3D11DuplicateEngine::GetLastCaptureError() const noexcept
{
    return m_impl->GetLastCaptureError();
}

std::uint64_t D3D11DuplicateEngine::GetTargetFps() const noexcept
{
    return m_impl->GetTargetFps();
}

bool D3D11DuplicateEngine::IsInitialized() const noexcept
{
    return m_impl->IsInitialized();
}

CaptureState D3D11DuplicateEngine::GetCaptureState() const noexcept
{
    return m_impl->GetCaptureState();
}

bool D3D11DuplicateEngine::IsFaulted() const noexcept
{
    return m_impl->IsFaulted();
}

bool D3D11DuplicateEngine::IsImmediateContextGateEnabled() const
{
    return m_impl->IsImmediateContextGateEnabled();
}

std::uint32_t D3D11DuplicateEngine::GetOutputCount() const
{
    return m_impl->GetOutputCount();
}

bool D3D11DuplicateEngine::GetOutputDescription(DXGI_OUTPUT_DESC& description) const noexcept
{
    return m_impl->GetOutputDescription(description);
}

std::uint32_t D3D11DuplicateEngine::GetOutputWidth() const noexcept
{
    return m_impl->GetOutputWidth();
}

std::uint32_t D3D11DuplicateEngine::GetOutputHeight() const noexcept
{
    return m_impl->GetOutputHeight();
}

ID3D11Device1* D3D11DuplicateEngine::GetD3DDevice() const
{
    return m_impl->GetD3DDevice();
}
