#include "pch.h"
#include "D3D11DuplicateThread.h"
#include "D3D11DuplicateEngine_Impl.h"

#include <cstdint> // for std::uint32_t, std::uint64_t

#include "../../../Module/Core/Concurrency/WaitableTimer.h"

D3D11DuplicateThread::D3D11DuplicateThread(D3D11DuplicateEngine_Impl* duplicateEngine)
	: Core::Concurrency::ThreadBase(L"D3D11CaptureThread")
	, m_duplicateEngine(duplicateEngine)
{
}

void D3D11DuplicateThread::Run()
{
    using WaitableTimer = Core::Concurrency::WaitableTimer;

    if (!m_duplicateEngine)
    {
        return;
    }

    // 실행 중에는 변경되지 않으므로 시작할 때 한 번만 읽는다.
    const std::uint64_t fps = m_duplicateEngine->GetTargetFps();
    if (fps == 0 || fps > 240)
    {
        m_duplicateEngine->EnterFaulted(CaptureEventCode::Faulted, E_INVALIDARG);
        return;
    }

    WaitableTimer timer;
    if (!timer.IsValid())
    {
        m_duplicateEngine->EnterFaulted(CaptureEventCode::Faulted, E_FAIL);
        return;
    }

    // 밀리초 단위로 올림하여 요청보다 짧은 주기가 되지 않게 한다.
    const std::uint32_t periodMs = static_cast<std::uint32_t>((1000ULL + fps - 1) / fps);

    // 타이머로 캡처 시도를 제한한다. 실제 발행 주기는 화면 갱신과 처리 시간에 따라 달라진다.
    if (!timer.SignalEvery(0.0, periodMs))
    {
        m_duplicateEngine->EnterFaulted(CaptureEventCode::Faulted, E_FAIL);
        return;
    }

    while (!IsStopRequested())
    {
        const WaitableTimer::WaitResult waitResult = timer.Wait(GetStopEvent());

        if (waitResult == WaitableTimer::WaitResult::Stopped)
        {
            break;
        }

        if (waitResult != WaitableTimer::WaitResult::Signaled)
        {
            m_duplicateEngine->EnterFaulted(CaptureEventCode::Faulted, E_FAIL);

            break;
        }

        // 프레임 획득 및 처리
        m_duplicateEngine->ProcessCaptureFrame();

        if (m_duplicateEngine->IsFaulted())
        {
            break;
        }
    }
}
